/*
 * V3 board on the XM3 battery (hub #145): POWER button (S1: press = on, PMIC; hold 1.5 s = off,
 * firmware), the two PMIC LEDs (power, Bluetooth) and the battery voltage (PMIC AMUX -> SAADC).
 * power.c; only built with BOARD_V3, the DK gets the empty inlines below.
 */
#ifndef POWER_H_
#define POWER_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef BOARD_V3
void powerInit(void);                           // after pmicInit(), from main()
void powerConnected(bool connected);            // BLE connection up / down (Bluetooth LED)
void powerActivity(void);                       // a capture or transfer is going on (LED on; no battery reading)
void powerBattery(uint16_t *mv, uint8_t *pct);  // last idle reading: mV (0 = none yet), % (255 = unknown)
#else
static inline void powerInit(void) {}
static inline void powerConnected(bool connected) {}
static inline void powerActivity(void) {}
static inline void powerBattery(uint16_t *mv, uint8_t *pct) { *mv = 0; *pct = 255; }
#endif

#endif
