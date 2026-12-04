#ifndef SNAPSHOT_H_
#define SNAPSHOT_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * Take one picture (control command 0xB2, stream builds only). The first request
 * initializes the camera and starts the sensor; from then on:
 *   HM0360: the sensor sleeps between pictures (S2: XSLEEP low, MCLK off). A request wakes
 *           it, the first frame after the wake is captured into slot 0 and sent over BLE,
 *           and the sensor goes back to sleep on the frame boundary (the Monitor wake path).
 *   HM01B0: no S2; MCLK and the sensor stay on, and a request captures the next frame.
 * A bad frame (wrong DMA byte count / overflow) is not sent: the sensor stays awake and the
 * next frame is taken instead (up to SNAPSHOT_MAX_RETAKES times).
 * A request while a picture is still being taken or sent is ignored.
 * Manual exposure (0xB6): the HM0360 stays awake (no S2) and a request takes the next frame,
 * because a wake from S2 meters the scene itself and ignores fixed exposure values (camera.c).
 */

void snapshotRequest(void);    // EVENT_CAMERA_SNAPSHOT
/* 0xB7 (timesync.h): the HM0360 wakes at this local time in hardware (plan E1); asleep sensor
 * only, otherwise (first picture, fixed exposure, still falling asleep) as snapshotRequest. */
void snapshotRequestAt(uint64_t local_us);
void snapshotFrameDone(void);  // EVENT_CAMERA_CAPTURE_DONE: sleep the sensor, send the frame
void snapshotAsleep(void);     // EVENT_CAMERA_ASLEEP: XSLEEP went low on the frame boundary, stop MCLK
bool snapshotActive(void);     // a picture has been requested since boot

/*
 * Timed capture (0xB8 <mode> <period u16 ms>, F5, hub INTERFACES C2, 2026-11-19): mode 1 takes
 * a picture every period (100-60000 ms) on the 32.768 kHz clock, the first one right away, the
 * same way as 0xB2; mode 0 stops. A period that comes while the previous picture is still being
 * taken or sent is skipped (not queued): the next picture has BLE_HEADER_SKIPPED. Timed pictures
 * carry BLE_HEADER_TIMED, so a 0xB2 in between can be told apart.
 * Mode 2 (ring buffer, M2, ringcmd.h): snapshotRingStart(). Modes 1 and 2 exclude each other.
 */
#define SNAPSHOT_CMD_TIMED 0xB8
#define SNAPSHOT_PERIOD_MIN_MS 100
#define SNAPSHOT_PERIOD_MAX_MS 60000
void snapshotTimedCommand(const uint8_t *data, uint8_t len);  // modes 0 and 1
void snapshotTimedTick(void);  // EVENT_CAMERA_TIMED
void snapshotExposureChanged(void);  // after 0xB6: manual -> wake and stay awake, auto -> sleep again

/*
 * Ring buffer (0xB8 2 <period>): a picture at every multiple of the period on the bridge's clock
 * (0xB8 3 <period> <T0>: at T0 + k * period on the board's own clock)
 * (hardware wake, timesync.h), stored in the ring (ringcmdStore), not sent. The first start after
 * boot takes one picture at once to start the sensor (not stored). A capture time that comes while
 * the previous picture is still being taken or stored is skipped (snapshotRingSkips). While the
 * ring runs, 0xB2 takes a picture now (an armed ring picture more than 3 ms away is given up; one
 * already under way is the answer instead), stores it and sends it with R_FRAME.
 * Fixed exposure (sensor awake): the first frame after each capture time.
 */
#define SNAPSHOT_MODE_STOPPED 0
#define SNAPSHOT_MODE_TIMED 1
#define SNAPSHOT_MODE_RING 2        // ring on the bridge's clock (0xB8 2)
#define SNAPSHOT_MODE_RING_LOCAL 3  // ring on the board's own clock (0xB8 3 <period> <T0>, hub #124)
#define SNAPSHOT_CLOCK_LOCAL 0      // as R_TIME's clock byte (INTERFACES C2)
#define SNAPSHOT_CLOCK_BRIDGE 1
#define SNAPSHOT_CLOCK_NONE 0xFF    // no ring started since boot
/* From stopped / timed, or again while running (new period; mode 3: new grid from the first
 * T0 + k * P at least ~50 ms ahead). clock: SNAPSHOT_CLOCK_*; t0_us (mode 3, board clock): 0 = now. */
void snapshotRingStart(uint16_t period_ms, uint8_t clock, uint64_t t0_us);
uint8_t snapshotRingClock(void);    // clock of the last ring start (kept after a stop)
uint32_t snapshotGridChanges(void); // new grids while the ring ran, since its start
void snapshotDisconnected(void);    // BT disconnect: the timed capture stops, the ring goes on
void snapshotRingDue(void);                  // EVENT_CAMERA_RING_DUE
void snapshotStop(void);                     // 0xB8 0: timed capture or ring
uint8_t snapshotMode(void);                  // SNAPSHOT_MODE_*
uint16_t snapshotPeriodMs(void);             // of the running mode (0: stopped)
uint32_t snapshotRingSkips(void);            // since the ring started
/* 0xB1 after 0xB8 0 (sw-mac, INTERFACES C2): stop taking pictures, wake the sensor for the stream.
 * false while a picture or a mode is running. */
bool snapshotHandOver(void);

#endif
