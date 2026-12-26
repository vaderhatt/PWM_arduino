#include "Arduino.h"
#include <cassert>
#include <cmath>
#include <iostream>

// Arduino generates these declarations before compiling an .ino file.
void updateFanRpm();
void updateFanRamp();
void printStatus();
bool processMessage(const char*);
#include "../gpu_monitor.ino"

static void receive(const std::string& frame) {
  Serial.receive(frame);
  while (Serial.available()) loop();
}

static void advanceMs(uint32_t ms) {
  for (uint32_t i = 0; i < ms; i += FAN_RAMP_STEP_MS) {
    clockMs += FAN_RAMP_STEP_MS;
    loop();
  }
}

static void feedSteady(const std::string& frame, int seconds) {
  for (int i = 0; i < seconds; i++) {
    receive(frame);
    advanceMs(1000);
  }
}

static void fullSpeed() {
  assert(currentFanPwm == 255);
  assert(targetFanPwm == 255);
  assert(currentFanOcr == FAN_PWM_TOP);
  assert(targetFanOcr == FAN_PWM_TOP);
  assert(OCR1A == FAN_PWM_TOP);
  assert(!haveValidData);
  assert(!hasSmoothedTemp);
}

int main() {
  setup();
  assert(!lcdReady);
  fullSpeed();
  clockMs = 10000;
  loop();
  fullSpeed();

  // Recovery from boot: target drops to quiet idle floor (never 0) and ramps smoothly down.
  receive("40 0\n");
  assert(haveValidData && targetFanPwm == FAN_MIN_PWM);
  assert(currentFanPwm == 255);  // Has not teleported in 0 ms
  advanceMs(1000);
  assert(currentFanPwm < 255 && currentFanPwm > FAN_MIN_PWM);  // Smoothly gliding down
  // Keep feeding valid frames while settling to idle floor.
  feedSteady("40 0\n", 14);
  receive("40 0\n");
  assert(haveValidData && currentFanPwm == FAN_MIN_PWM && targetFanPwm == FAN_MIN_PWM);

  // STATUS must not disturb duty or refresh the telemetry timeout.
  receive("STATUS\n");
  assert(haveValidData && currentFanPwm == FAN_MIN_PWM);
  clockMs += 2999;
  loop();
  assert(haveValidData && currentFanPwm == FAN_MIN_PWM);
  clockMs++;
  receive("STATUS\n");
  fullSpeed();

  // Always-on idle floor + smooth oscillation across the old 62-65C stop/start band.
  feedSteady("60 20\r\n", 15);
  assert(haveValidData && currentFanPwm >= FAN_MIN_PWM && currentFanPwm < 55);
  int prevPwm = currentFanPwm;
  for (int cycle = 0; cycle < 5; cycle++) {
    receive("62 10\n");
    advanceMs(1000);
    assert(currentFanPwm >= FAN_MIN_PWM);  // Never stops
    assert(std::abs(currentFanPwm - prevPwm) <= 15);
    prevPwm = currentFanPwm;
    receive("66 10\n");
    advanceMs(1000);
    assert(currentFanPwm >= FAN_MIN_PWM && currentFanPwm < 80);  // No 180 kick burst
    assert(std::abs(currentFanPwm - prevPwm) <= 15);
    prevPwm = currentFanPwm;
  }

  // Short 1 s temperature spike (60C -> 74C -> 60C) is strongly damped by rising EMA.
  feedSteady("60 0\n", 40);
  int steady60Target = targetFanPwm;
  receive("74 80\n");
  assert(targetFanPwm > steady60Target && targetFanPwm - steady60Target <= 20);
  advanceMs(1000);
  receive("60 0\n");
  // Falling EMA decays slowly (~16 s time constant), not in one tick.
  assert(smoothedTemp > 62.5f);

  // Sustained load climbs smoothly; 78C+ rising bypasses EMA lag; 80C hits 100% immediately.
  feedSteady("70 20\r\n", 20);
  assert(haveValidData && currentFanPwm > FAN_MIN_PWM && currentFanPwm < 255);
  receive("79 20\n");
  assert(std::fabs(smoothedTemp - 79.0f) < 0.01f);  // Urgent bypass >= 78C
  assert(targetFanPwm < 255 && currentFanPwm < 255);
  receive("80 20\n");
  assert(currentFanPwm == 255 && targetFanPwm == 255 && OCR1A == FAN_PWM_TOP);
  receive("90 20\n");
  assert(currentFanPwm == 255);
  receive("FAULT\n");
  fullSpeed();

  // Invalid frames immediately enter failsafe without refreshing lastMessageMs.
  for (const char* invalid : {"garbage\n", "50\n", "40 0 95\n", "nan 0\n",
       "inf 0\n", "-1 0\n", "151 0\n", "40 -1\n", "40 101\n",
       "40 0junk\n", "40 0 95 nope\n", " \t\n"}) {
    receive("40 0\n");
    auto previousValidTime = lastMessageMs;
    clockMs += 10;
    receive(invalid);
    fullSpeed();
    assert(lastMessageMs == previousValidTime);
  }
  receive("40 0\n");
  receive(std::string("40 0") + std::string(300, ' ') + "95 100\n");
  fullSpeed();
  receive("40 0\n");
  receive(std::string("40 0\0 95 100\n", 13));
  fullSpeed();
  std::string many;
  for (int i = 0; i < 11; i++) many += "40 0 ";
  receive(many + "\n");
  fullSpeed();
  many.clear();
  for (int i = 0; i < 9; i++) many += "40 0 ";
  receive(many + "90 100\n");
  assert(haveValidData && currentFanPwm == 255);

  // After 90C, a single 40C sample must NOT drop PWM immediately (falling EMA holds cooling).
  receive("40 0\n");
  assert(smoothedTemp > 85.0f && currentFanPwm == 255);

  // FAULT during a downward ramp (from failsafe recovery) immediately cancels ramp and snaps to 100%.
  receive("FAULT\n");
  fullSpeed();
  receive("40 0\n");
  advanceMs(500);
  assert(currentFanPwm < 255);
  receive("FAULT\n");
  advanceMs(1000);
  fullSpeed();

  // 32-bit millis() wraparound for both timeout and PWM ramp.
  clockMs = UINT32_MAX - 1000;
  receive("40 0\n");
  advanceMs(2000);  // Crosses UINT32_MAX smoothly while ramping down
  assert(haveValidData && currentFanPwm < 255);
  clockMs += 999U;
  loop();
  assert(haveValidData && currentFanPwm < 255);
  clockMs++;
  loop();
  fullSpeed();

  // Serial flood must not starve timeout detection.
  receive("40 0\n");
  advanceMs(500);
  Serial.receive(std::string(10000, 'x'));
  clockMs += 3000;
  auto pending = Serial.input.size();
  loop();
  fullSpeed();
  assert(Serial.input.size() >= pending - SERIAL_BYTES_PER_LOOP);
  while (Serial.available()) loop();
  receive("\n40 0\n");
  assert(haveValidData && targetFanPwm == FAN_MIN_PWM);

  // LCD timeout disables display without blocking failsafe.
  LiquidCrystal_I2C display(0x27, 20, 4);
  lcd = &display;
  lcdReady = true;
  Wire.timeout = true;
  lcdPrintPadded(0, 0, "test");
  assert(!lcdReady);
  clockMs += 3000;
  loop();
  fullSpeed();

  // Tachometer RPM calibration, noise rejection, stop/restart, and micros() wraparound.
  separateMicros = true;
  for (unsigned int actualRpm : {600, 1000, 1500, 1800, 2000, 2400, 3000}) {
    haveTachPulse = false;
    tachIntervalSumUs = 0;
    tachIntervalCount = 0;
    fanRpm = 0;
    clockUs = 0;
    tachPulse();
    uint32_t period = 60000000UL / (actualRpm * TACH_PULSES_PER_REV);
    for (int i = 0; i < 100; i++) {
      clockUs += period;
      tachPulse();
      clockUs += 1000; // Noise between legitimate edges must not shift the period.
      tachPulse();
      clockUs -= 1000;
    }
    clockMs += 500;
    updateFanRpm();
    assert(fanRpm >= actualRpm - 2 && fanRpm <= actualRpm + 2);
  }
  clockUs += TACH_TIMEOUT_US + 1;
  clockMs += 500;
  updateFanRpm();
  assert(fanRpm == 0);
  tachPulse();
  assert(tachIntervalCount == 0);
  clockUs += 60000000UL / (3000UL * TACH_PULSES_PER_REV);
  tachPulse();
  clockMs += 500;
  updateFanRpm();
  assert(fanRpm == 3000);
  haveTachPulse = false;
  clockUs = UINT32_MAX - 2000;
  tachPulse();
  clockUs += 60000000UL / (3000UL * TACH_PULSES_PER_REV);
  tachPulse();
  clockMs += 500;
  updateFanRpm();
  assert(fanRpm == 3000);

  std::cout << "PASS: startup, smooth ramp, idle floor, EMA spike/cooldown damping, "
               "urgent bypass, silence, recovery, FAULT, malformed/oversized/NUL frames, "
               "GPU limit, hottest GPU, clock wrap, input flood, LCD timeout, STATUS timeout, "
               "RPM 600-3000 with noise, tach stop/restart and micros wrap\n";
}
