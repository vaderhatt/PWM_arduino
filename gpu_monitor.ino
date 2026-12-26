#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <math.h>
#include <avr/wdt.h>

#define LCD_COLS    20
#define LCD_ROWS    4

// Independent watchdog: if loop() stalls, the MCU resets and setup() forces 100% PWM.
// 2 s is long enough for the slowest path (I2C LCD writes) and short enough to stay ahead
// of a hot GPU cooling down without fan control.
const uint8_t WDT_TIMEOUT = WDTO_2S;

// Fan PWM pin: Nano D9 is Timer1 OC1A. 4-wire PC fans expect ~25 kHz PWM.
const int fanPwmPin = 9;
const int fanTachPin = 2;  // INT0 on Nano
// Standard PC-fan tach setting. ~10 ms edges at full PWM agree with ~3000 RPM.
// Confirm absolute mechanical RPM with an independent tachometer if needed.
const unsigned int TACH_PULSES_PER_REV = 2;
const unsigned int FAN_PWM_TOP = 639;  // 16 MHz / (1 * (639 + 1)) = 25 kHz
const unsigned long TACH_TIMEOUT_US = 2000000UL;
const unsigned int FAN_MAX_VALID_RPM = 3500;
const uint32_t TACH_MIN_PULSE_US = 60000000UL / ((uint32_t)FAN_MAX_VALID_RPM * TACH_PULSES_PER_REV);

// Smooth fan control (same asymmetric EMA philosophy as hpz8-cpu-curve):
// - Always-on silent idle floor (never stops fans, eliminating zero-RPM start/stop
//   chatter and loud kick-start bursts on passive Tesla GPUs).
// - Asymmetric EMA on max GPU temp: ~3 s rising, ~16 s falling at 1 Hz telemetry;
//   rising readings >= 78 C bypass EMA lag immediately.
// - 50 Hz fine-grained OCR1A slew ramp in loop(), bypassed immediately at 100% / failsafe.
const int FAN_MIN_PWM          = 31;     // ~12% (~800 RPM on ARCTIC P12 Pro PST, safely above 5% stop)
const float FAN_ALPHA_UP       = 0.28f;  // ~3 s rising time constant at 1 Hz
const float FAN_ALPHA_DOWN     = 0.06f;  // ~16 s falling time constant at 1 Hz
const float FAN_URGENT_TEMP    = 78.0f;  // rising >= 78C bypasses smoothing immediately
const uint32_t FAN_RAMP_STEP_MS = 20UL;  // 50 Hz OCR1A updates
const uint16_t FAN_RAMP_UP_OCR   = 4U;   // ~31%/s max acceleration
const uint16_t FAN_RAMP_DOWN_OCR = 1U;   // ~7.8%/s gentle deceleration
const uint32_t DATA_TIMEOUT_MS = 3000UL;
const uint8_t SERIAL_BYTES_PER_LOOP = 64;

struct FanPoint { float temp; int pwm; };
const FanPoint FAN_CURVE[] = {
  { 55.0f,  31 },  // ~12% (~800 RPM): silent continuous idle floor (never stops)
  { 65.0f,  51 },  // ~20% (~1000 RPM): quiet light-load airflow
  { 70.0f,  77 },  // ~30% (~1250 RPM): still quiet
  { 74.0f, 128 },  // ~50%
  { 77.0f, 185 },  // ~73%
  { 80.0f, 255 },  // 100% exactly at throttling threshold
};
const uint8_t FAN_CURVE_POINTS = sizeof(FAN_CURVE) / sizeof(FAN_CURVE[0]);

// Interpolate the piecewise-linear curve; clamps outside the table.
int curvePwm(float temp) {
  if (temp <= FAN_CURVE[0].temp) return FAN_CURVE[0].pwm;
  for (uint8_t i = 1; i < FAN_CURVE_POINTS; i++) {
    const FanPoint& a = FAN_CURVE[i - 1];
    const FanPoint& b = FAN_CURVE[i];
    if (temp <= b.temp) {
      if (b.temp <= a.temp) return b.pwm;
      float frac = (temp - a.temp) / (b.temp - a.temp);
      return (int)(a.pwm + frac * (b.pwm - a.pwm) + 0.5f);
    }
  }
  return FAN_CURVE[FAN_CURVE_POINTS - 1].pwm;
}

// Asymmetric EMA temperature filter matching hpz8-cpu-curve (~3 s up, ~16 s down).
// First valid reading after boot/failsafe and rising urgent readings bypass lag.
float smoothTemp(bool hasPrev, float prev, float rawTemp) {
  if (!hasPrev || (rawTemp >= FAN_URGENT_TEMP && rawTemp > prev)) {
    return rawTemp;
  }
  float alpha = (rawTemp > prev) ? FAN_ALPHA_UP : FAN_ALPHA_DOWN;
  return prev + (rawTemp - prev) * alpha;
}

// Serial protocol: temperature/load pairs, or "FAULT\n" if GPU data is unavailable.
#define MAX_GPUS       10
#define MAX_MSG_LEN   256

LiquidCrystal_I2C* lcd = NULL;
static uint8_t lcdAddr = 0;
static bool lcdReady = false;

// Line buffer; discard an entire oversized frame, never its truncated prefix.
static char rxBuf[MAX_MSG_LEN];
static uint8_t rxIdx = 0;
static bool rxOverflow = false;

// Fan smoothing and failsafe state
static bool hasSmoothedTemp = false;
static float smoothedTemp = 0.0f;
static uint32_t lastMessageMs = 0;
static bool haveValidData = false;
static bool waitingShown = false;
static volatile bool haveTachPulse = false;
static volatile uint32_t lastTachPulseUs = 0;
static volatile uint32_t tachIntervalSumUs = 0;
static volatile unsigned int tachIntervalCount = 0;
static uint32_t lastRpmSampleMs = 0;
static uint32_t lastAvgTachUs = 0;
static unsigned int fanRpm = 0;
static uint16_t currentFanOcr = FAN_PWM_TOP;
static uint16_t targetFanOcr = FAN_PWM_TOP;
static int currentFanPwm = 255;
static int targetFanPwm = 255;
static uint32_t lastRampMs = 0;

void tachPulse() {
  uint32_t now = micros();
  uint32_t interval = now - lastTachPulseUs;
  if (!haveTachPulse || interval > TACH_TIMEOUT_US) {
    lastTachPulseUs = now;
    haveTachPulse = true;
    return;  // The first edge after a stop is not a revolution interval.
  }
  if (interval < TACH_MIN_PULSE_US) return;
  if (tachIntervalCount < 1000) {
    tachIntervalSumUs += interval;
    tachIntervalCount++;
  }
  lastTachPulseUs = now;
}

void setupFanPwm25k() {
  digitalWrite(fanPwmPin, HIGH);
  pinMode(fanPwmPin, OUTPUT);
  TCCR1A = 0;
  TCCR1B = 0;
  TCNT1 = 0;

  // Fast PWM, TOP=ICR1, non-inverting output on OC1A/D9, prescaler=1.
  ICR1 = FAN_PWM_TOP;
  OCR1A = FAN_PWM_TOP;  // Full speed until the first valid GPU sample.
  TCCR1A = _BV(COM1A1) | _BV(WGM11);
  TCCR1B = _BV(WGM13) | _BV(WGM12) | _BV(CS10);
}

uint16_t pwmToOcr(int pwm) {
  if (pwm <= 0) return 0;
  if (pwm >= 255) return FAN_PWM_TOP;
  return (uint16_t)(((uint32_t)pwm * FAN_PWM_TOP + 127UL) / 255UL);
}

int ocrToPwm(uint16_t ocr) {
  if (ocr >= FAN_PWM_TOP) return 255;
  return (int)(((uint32_t)ocr * 255UL + (FAN_PWM_TOP / 2UL)) / FAN_PWM_TOP);
}

void setFanOcr(uint16_t ocr) {
  if (ocr > FAN_PWM_TOP) ocr = FAN_PWM_TOP;
  currentFanOcr = ocr;
  currentFanPwm = ocrToPwm(ocr);
  OCR1A = ocr;
}

void setFanOcrImmediate(uint16_t ocr) {
  setFanOcr(ocr);
  lastRampMs = millis();
}

void applyFanTarget(int pwm) {
  if (pwm < FAN_MIN_PWM) pwm = FAN_MIN_PWM;
  if (pwm > 255) pwm = 255;

  bool wasSteady = (currentFanOcr == targetFanOcr);
  targetFanPwm = pwm;
  targetFanOcr = pwmToOcr(pwm);

  // Full speed (throttling threshold) bypasses slew limiting immediately.
  if (pwm == 255) {
    setFanOcrImmediate(FAN_PWM_TOP);
    return;
  }

  if (wasSteady) {
    lastRampMs = millis();
  }
}

void updateFanRamp() {
  uint32_t now = millis();
  if (currentFanOcr == targetFanOcr) {
    lastRampMs = now;
    return;
  }

  uint32_t elapsed = now - lastRampMs;
  if (elapsed < FAN_RAMP_STEP_MS) return;

  uint32_t ticks = elapsed / FAN_RAMP_STEP_MS;
  lastRampMs += ticks * FAN_RAMP_STEP_MS;
  if (ticks > FAN_PWM_TOP) ticks = FAN_PWM_TOP;

  if (currentFanOcr < targetFanOcr) {
    uint32_t delta = ticks * (uint32_t)FAN_RAMP_UP_OCR;
    uint16_t gap = targetFanOcr - currentFanOcr;
    setFanOcr(delta >= gap ? targetFanOcr : (uint16_t)(currentFanOcr + delta));
  } else {
    uint32_t delta = ticks * (uint32_t)FAN_RAMP_DOWN_OCR;
    uint16_t gap = currentFanOcr - targetFanOcr;
    setFanOcr(delta >= gap ? targetFanOcr : (uint16_t)(currentFanOcr - delta));
  }
}

void enterFailsafe() {
  haveValidData = false;
  hasSmoothedTemp = false;
  smoothedTemp = 0.0f;
  targetFanPwm = 255;
  targetFanOcr = FAN_PWM_TOP;
  setFanOcrImmediate(FAN_PWM_TOP);
}

void checkDataTimeout() {
  if (!haveValidData || (uint32_t)(millis() - lastMessageMs) >= DATA_TIMEOUT_MS) {
    enterFailsafe();
  }
}

bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

uint8_t findLcdAddress() {
  // Common PCF8574 LCD backpacks are usually 0x20-0x27 or 0x3F.
  for (uint8_t addr = 0x20; addr <= 0x27; addr++) {
    if (i2cPresent(addr)) return addr;
  }
  if (i2cPresent(0x3F)) return 0x3F;
  if (i2cPresent(0x3E)) return 0x3E;
  return 0;
}

bool lcdHealthy() {
#if defined(WIRE_HAS_TIMEOUT)
  if (Wire.getWireTimeoutFlag()) {
    lcdReady = false;  // A failed display must not block fan supervision.
    Wire.clearWireTimeoutFlag();
  }
#endif
  return lcdReady;
}

void lcdPrintPadded(uint8_t col, uint8_t row, const char* text) {
  if (!lcdHealthy()) return;
  lcd->setCursor(col, row);
  if (!lcdHealthy()) return;
  uint8_t printed = 0;
  while (*text && printed < LCD_COLS) {
    lcd->print(*text++);
    if (!lcdHealthy()) return;
    printed++;
  }
  while (printed < LCD_COLS) {
    lcd->print(' ');
    if (!lcdHealthy()) return;
    printed++;
  }
}

void setup() {
  // Watchdog hygiene FIRST, before anything slow: a WDT reset leaves WDRF set and the WDT
  // still armed on this core. Not clearing it here reset-loops the MCU before loop() starts.
  MCUSR = 0;
  wdt_disable();

  // Baud rate must match Python script.
  Serial.begin(9600);

  setupFanPwm25k();
  enterFailsafe();
  pinMode(fanTachPin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(fanTachPin), tachPulse, FALLING);

  Wire.begin();
#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(25000UL, true);
#endif
  lcdAddr = findLcdAddress();
  if (lcdAddr != 0) {
    lcd = new LiquidCrystal_I2C(lcdAddr, LCD_COLS, LCD_ROWS);
    lcd->init();
    lcd->backlight();
    lcd->clear();
    lcdReady = true;
    lcdPrintPadded(0, 0, "GPU Monitor OK");
    char line[21];
    snprintf(line, sizeof(line), "LCD I2C: 0x%02X", lcdAddr);
    lcdPrintPadded(0, 1, line);
    lcdPrintPadded(0, 2, "Tach: D2 pullup");
    lcdPrintPadded(0, 3, "Fan 100%: no data");
    waitingShown = true;
  }

  Serial.print("GPU Monitor OK LCD=0x");
  Serial.println(lcdAddr, HEX);

  // Arm the independent watchdog last, after the slow I2C/LCD probing above.
  // A reset here re-enters setup(), which already forced 100% PWM via enterFailsafe().
  wdt_enable(WDT_TIMEOUT);
}

void loop() {
  wdt_reset();          // prove loop() is still progressing
  checkDataTimeout();
  updateFanRpm();
  updateFanRamp();

  // Bound input work so a continuous stream cannot starve the timeout check.
  uint8_t bytesRead = 0;
  while (Serial.available() && bytesRead < SERIAL_BYTES_PER_LOOP) {
    bytesRead++;
    char c = Serial.read();

    if (c == '\n' || c == '\r') {
      // End of message — process it
      if (!rxOverflow && rxIdx > 0) {
        rxBuf[rxIdx] = '\0';
        if (strcmp(rxBuf, "STATUS") == 0) {
          checkDataTimeout();
          printStatus(); // Diagnostics do not refresh the temperature timeout.
        } else if (processMessage(rxBuf)) {
          lastMessageMs = millis();
          haveValidData = true;
        } else {
          enterFailsafe();
        }
        waitingShown = false;
      }
      rxIdx = 0;
      rxOverflow = false;
    } else if (rxOverflow) {
      continue;
    } else if (c == '\0') {
      rxOverflow = true;  // Do not accept a valid prefix before an embedded NUL.
      enterFailsafe();
      waitingShown = false;
    } else if (rxIdx < MAX_MSG_LEN - 1) {
      rxBuf[rxIdx++] = c;
    } else {
      rxOverflow = true;
      enterFailsafe();
      waitingShown = false;
    }
  }

  checkDataTimeout();
  updateFanRamp();
  if (lcdReady && !waitingShown && !haveValidData) {
    lcdPrintPadded(0, 0, "GPU data missing");
    char line[21];
    snprintf(line, sizeof(line), "LCD I2C: 0x%02X", lcdAddr);
    lcdPrintPadded(0, 1, line);
    snprintf(line, sizeof(line), "Fan 100%%");
    lcdPrintPadded(0, 2, line);
    lcdPrintPadded(0, 3, "Fan 100%: FAILSAFE");
    waitingShown = true;
  }
  wdt_reset();          // the LCD path above can block on I2C; prove we finished it
}

void updateFanRpm() {
  uint32_t now = millis();
  uint32_t elapsed = now - lastRpmSampleMs;
  if (elapsed < 500) return;

  noInterrupts();
  uint32_t intervalSum = tachIntervalSumUs;
  unsigned int intervalCount = tachIntervalCount;
  uint32_t lastPulseUs = lastTachPulseUs;
  bool havePulse = haveTachPulse;
  tachIntervalSumUs = 0;
  tachIntervalCount = 0;
  interrupts();

  lastRpmSampleMs = now;

  if (!havePulse || (uint32_t)(micros() - lastPulseUs) > TACH_TIMEOUT_US) {
    fanRpm = 0;
    lastAvgTachUs = 0;
    return;
  }

  if (intervalCount == 0) {
    return;
  }

  uint32_t avgPulseUs = intervalSum / intervalCount;
  if (avgPulseUs == 0) return;
  lastAvgTachUs = avgPulseUs;

  unsigned long rpm = 60000000UL / (avgPulseUs * TACH_PULSES_PER_REV);
  if (rpm > FAN_MAX_VALID_RPM) {
    return;
  }

  unsigned int measured = (unsigned int)rpm;
  fanRpm = fanRpm == 0 ? measured : (unsigned int)((fanRpm * 3UL + measured) / 4UL);
}

void printStatus() {
  Serial.print("STATUS PWM="); Serial.print(currentFanPwm);
  Serial.print(" TARGET="); Serial.print(targetFanPwm);
  Serial.print(" SMOOTH="); Serial.print(smoothedTemp, 1);
  Serial.print(" RPM="); Serial.print(fanRpm);
  Serial.print(" TACH_US="); Serial.print(lastAvgTachUs);
  Serial.print(" PPR="); Serial.print(TACH_PULSES_PER_REV);
  Serial.print(" VALID="); Serial.println(haveValidData ? 1 : 0);
}

bool parseValue(const char* token, float maximum, float& value) {
  if (token == NULL) return false;
  char* end = NULL;
  value = strtod(token, &end);
  return end != token && *end == '\0' && isfinite(value) && value >= 0 && value <= maximum;
}

bool processMessage(const char* msg) {
  // Skip empty messages
  const char* p = msg;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == '\0' || strcmp(p, "FAULT") == 0) return false;

  // Parse pairs: temp0 load0 temp1 load1 ...
  float temps[MAX_GPUS] = {0};
  float loads[MAX_GPUS] = {0};
  int numGpus = 0;

  char buf[MAX_MSG_LEN];
  strncpy(buf, msg, sizeof(buf));
  buf[sizeof(buf) - 1] = '\0';

  char* token = strtok(buf, " \t");
  while (token != NULL) {
    if (numGpus >= MAX_GPUS) return false;
    float temp;
    float load;
    if (!parseValue(token, 150.0f, temp)) return false;
    token = strtok(NULL, " \t");
    if (!parseValue(token, 100.0f, load)) return false;

    temps[numGpus] = temp;
    loads[numGpus] = load;
    numGpus++;

    token = strtok(NULL, " \t");
  }

  if (numGpus == 0) return false;

  // Find hottest GPU for fan control
  float maxTemp = 0.0f;
  for (int i = 0; i < numGpus; i++) {
    if (temps[i] > maxTemp) {
      maxTemp = temps[i];
    }
  }

  // Smooth the hottest temperature asymmetrically (like hpz8-cpu-curve), then map
  // continuously onto the always-spinning curve table.
  smoothedTemp = smoothTemp(hasSmoothedTemp, smoothedTemp, maxTemp);
  hasSmoothedTemp = true;

  int fanPwm = curvePwm(smoothedTemp);
  if (fanPwm < FAN_MIN_PWM) fanPwm = FAN_MIN_PWM;
  if (fanPwm > 255) fanPwm = 255;

  applyFanTarget(fanPwm);

  // === DISPLAY ===
  // Two GPUs share a 20-column row (10 columns each), so up to six GPUs fit above the fan line.
  // Each cell is exactly 10 chars: "G0 52C  0%" (index, temp, percent with no gap).
  if (lcdReady) {
    char line[21];
    int dataLines = min((numGpus + 1) / 2, LCD_ROWS - 1);
    for (int lineNo = 0; lineNo < dataLines; lineNo++) {
      line[0] = '\0';
      for (int col = 0; col < 2; col++) {
        int idx = lineNo * 2 + col;
        char cell[11];
        if (idx < numGpus) {
          snprintf(cell, sizeof(cell), "G%d %2dC%3d%%", idx, (int)temps[idx], (int)loads[idx]);
        } else {
          snprintf(cell, sizeof(cell), "%10s", "");
        }
        strncat(line, cell, sizeof(line) - strlen(line) - 1);
      }
      lcdPrintPadded(0, lineNo, line);
    }

    for (int lineNo = dataLines; lineNo < LCD_ROWS - 1; lineNo++) {
      lcdPrintPadded(0, lineNo, "");
    }

    int curPct = map(currentFanPwm, 0, 255, 0, 100);
    int tgtPct = map(targetFanPwm, 0, 255, 0, 100);
    // No tachometer wired on this build: show duty only.
    if (curPct != tgtPct) {
      snprintf(line, sizeof(line), "Fan %3d%% -> %3d%%", curPct, tgtPct);
    } else {
      snprintf(line, sizeof(line), "Fan %3d%%", curPct);
    }
    lcdPrintPadded(0, LCD_ROWS - 1, line);
  }
  return true;
}
