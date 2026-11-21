// Host-test stub for <avr/wdt.h>: the watchdog and MCUSR are hardware-only, so they are no-ops.
#ifndef AVR_WDT_STUB_H
#define AVR_WDT_STUB_H

#include <stdint.h>

#define WDTO_15MS 0
#define WDTO_30MS 1
#define WDTO_60MS 2
#define WDTO_120MS 3
#define WDTO_250MS 4
#define WDTO_500MS 5
#define WDTO_1S   6
#define WDTO_2S   7
#define WDTO_4S   8
#define WDTO_8S   9

// MCU Status Register: WDRF/BORF/EXTRF/PORF bits. On the host it is a plain byte.
static uint8_t MCUSR = 0;

static inline void wdt_enable(uint8_t) {}
static inline void wdt_disable() {}
static inline void wdt_reset() {}

#endif
