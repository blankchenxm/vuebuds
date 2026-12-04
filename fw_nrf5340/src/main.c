/*
 * nRF5340 DK port of fw/main.c: camera + BLE streaming (CAM_APP=STREAM, the default; it
 * also takes single pictures on 0xB2, snapshot.h) or Monitor (CAM_APP=MONITOR). The main thread runs the same event loop as fw/; it sleeps in
 * eventQueueWait() instead of nrf_pwr_mgmt_run(), and sends a frame in one call
 * (imageSend / bleSendImage return once every packet is queued) instead of polling bleService().
 * The VueBuds board's PMU, IMU, buttons, LEDs and CLI are not ported.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#ifdef CPU_128MHZ
#include <nrfx_clock.h>
#endif

#include "nrf_log.h"
#include "event.h"
#include "camera.h"
#include "monitor.h"
#include "snapshot.h"
#include "ble.h"
#include "image.h"
#include "timesync.h"
#include "ringcmd.h"
#include "i2c.h"
#include "psram.h"
#include "timers.h"
#ifdef BOARD_V3
#include "pmic.h"
#ifdef PWR_LEVEL
#include <hal/nrf_gpio.h>
#include <nrf53_cpunet_mgmt.h>
#include "pins.h"
void psramSkip(void);
#endif
#endif

#ifdef CAPTURE_STRESS_US
extern void stressTestStart(void);
#endif

// Stream builds take either a continuous stream (0xB1) or single / timed pictures (0xB2 / 0xB8) per boot.
static bool streaming;
static bool streamPaused;  // disconnected while streaming: no more frames until the next 0xB1

static void processEvent(event_t event)
{
  switch (event) {
    case EVENT_BLE_DATA_STREAM_START:
      NRF_LOG_RAW_INFO("%08d [ble] stream start\n", systemTimeGetMs());
      break;

    case EVENT_BLE_DATA_STREAM_STOP:
      NRF_LOG_RAW_INFO("%08d [ble] data notifications off\n", systemTimeGetMs());
      break;

    case EVENT_BLE_DISCONNECTED:
      // fw/ rebooted here (NVIC_SystemReset). Since hub #124 (INTERFACES C2) the board keeps running:
      // the ring keeps capturing and storing, clock and index stay; the timed capture (0xB8 1)
      // stops; a stream (0xB1) pauses after the frame in progress until the next 0xB1.
      NRF_LOG_RAW_INFO("%08d [main] disconnected: no reboot (0xBC reboots), ring mode %u\n", systemTimeGetMs(),
                       snapshotMode());
#ifndef CAMERA_APP_MONITOR
      snapshotDisconnected();
#endif
      break;

    case EVENT_CAMERA_STREAM_START:
#ifdef CAMERA_APP_MONITOR
      NRF_LOG_RAW_INFO("%08d [main] Monitor build: BLE streaming is disabled\n", systemTimeGetMs());
      break;
#endif
      if (streaming && streamPaused) {
        streamPaused = false;  // paused by a disconnect: carry on
        NRF_LOG_RAW_INFO("%08d [main] stream resumed\n", systemTimeGetMs());
        eventQueuePush(EVENT_CAMERA_READY_NEXT_FRAME);
        break;
      }
      if (snapshotActive() && !snapshotHandOver()) {
        // 0xB1 after 0xB2 / 0xB8 only once those are stopped (0xB8 0) and idle (INTERFACES C2).
        NRF_LOG_RAW_INFO("%08d [main] taking pictures (0xB2 / 0xB8): stream start ignored\n", systemTimeGetMs());
        break;
      }
      streaming = true;
      cameraInit();
      cameraStartStream();
#ifdef CAPTURE_STRESS_US
      stressTestStart();
#endif
      break;

    case EVENT_CAMERA_SNAPSHOT:
#ifdef CAMERA_APP_MONITOR
      NRF_LOG_RAW_INFO("%08d [main] Monitor build: single pictures are disabled\n", systemTimeGetMs());
      break;
#endif
      if (streaming) {
        NRF_LOG_RAW_INFO("%08d [main] streaming (0xB1): picture request ignored\n", systemTimeGetMs());
        break;
      }
      snapshotRequest();
      break;

    case EVENT_CAMERA_CAPTURE_DONE: {
#ifdef CAMERA_APP_MONITOR
      monitorFrameDone();
      break;
#endif
      if (snapshotActive()) {
        snapshotFrameDone();
        break;
      }
      NRF_LOG_RAW_INFO("%08d [cam] EVENT_CAMERA_CAPTURE_DONE\n", systemTimeGetMs());
      camera_frame_t frame;
      if (cameraGetFrame(&frame)) {
        imagePrepare(&frame);
        imageSend(&frame);
      }
      // Sent (or a bad frame, not sent): capture the next one; disconnected: pause until 0xB1.
      if (bleConnection()) {
        eventQueuePush(EVENT_CAMERA_READY_NEXT_FRAME);
      } else {
        streamPaused = true;
        NRF_LOG_RAW_INFO("%08d [main] disconnected: stream paused until the next 0xB1\n", systemTimeGetMs());
      }
      break;
    }

    case EVENT_CAMERA_READY_NEXT_FRAME:
      NRF_LOG_RAW_INFO("%08d [cam] EVENT_CAMERA_READY_NEXT_FRAME\n", systemTimeGetMs());
      cameraReadyNextFrame();
      break;

#ifdef CAMERA_APP_MONITOR
    case EVENT_MONITOR_START:
      monitorStart();
      break;

    case EVENT_MONITOR_WAKE:
      monitorWake();
      break;

    case EVENT_CAMERA_ASLEEP:
      monitorAsleep();
      break;
#else
    case EVENT_CAMERA_ASLEEP:
      snapshotAsleep();
      break;

    case EVENT_CAMERA_TIMED:
      snapshotTimedTick();
      break;

    case EVENT_CAMERA_RING_DUE:
      snapshotRingDue();
      break;
#endif

    case EVENT_BLE_COMMAND: {
      ble_command_t cmd;
      while (bleNextCommand(&cmd)) {
        if (cmd.data[0] == RINGCMD_REBOOT) {
          // 0xBC (INTERFACES C2): back to a clean state on request, now that a disconnect does not.
          NRF_LOG_RAW_INFO("%08d [main] 0xBC: reboot\n", systemTimeGetMs());
          k_msleep(20);  // let the log line out
          sys_reboot(SYS_REBOOT_COLD);
        }
        if (cmd.data[0] == TIMESYNC_CMD_REFERENCE || cmd.data[0] == TIMESYNC_CMD_SNAPSHOT_AT) {
          uint64_t at;
          bool timed = timesyncCommand(&cmd, &at);
          (void)timed;  // Monitor builds take no pictures
#ifndef CAMERA_APP_MONITOR
          if (cmd.data[0] == TIMESYNC_CMD_SNAPSHOT_AT && !streaming) {
            if (timed) {
              snapshotRequestAt(at);
            } else {
              snapshotRequest();  // no time reference yet: now, like 0xB2
            }
          }
#endif
          continue;
        }
#ifndef CAMERA_APP_MONITOR
        if (cmd.data[0] == SNAPSHOT_CMD_TIMED) {
          if (streaming) {
            NRF_LOG_RAW_INFO("%08d [main] streaming (0xB1): timed capture / ring ignored\n", systemTimeGetMs());
          } else {
            ringcmdCommand(&cmd);  // 0xB8 0 / 1 / 2 (snapshot.h, ringcmd.h)
          }
          continue;
        }
        if (cmd.data[0] == RINGCMD_STATUS || cmd.data[0] == RINGCMD_FETCH) {
          ringcmdCommand(&cmd);  // also after a hand-over to the stream: the frames stay
          continue;
        }
#endif
        imageCommand(&cmd);
#ifndef CAMERA_APP_MONITOR
        if (cmd.data[0] == IMAGE_CMD_SET_EXPOSURE) {
          snapshotExposureChanged();
        } else if (cmd.data[0] == IMAGE_CMD_CODEC_BENCH && !streaming) {
          snapshotRequest();  // the bench picture (while streaming: the next streamed frame)
        }
#endif
      }
      break;
    }

    case EVENT_PSRAM_CHECK:
      psramCheckFinish();
#ifndef CAMERA_APP_MONITOR
      ringcmdInit();
#endif
      break;

    default:
      NRF_LOG_RAW_INFO("%08d [main] unhandled event:%d\n", systemTimeGetMs(), event);
      break;
  }
}

static void psramCheckDue(struct k_timer *t)
{
  eventQueuePush(EVENT_PSRAM_CHECK);
}
static K_TIMER_DEFINE(psramCheckTimer, psramCheckDue, NULL);

int main(void)
{
#ifdef BOARD_V3
  // V3 board (hub #83): camera AVDD from 3.3 V (PMIC power-up default) to 2.8 V before anything
  // else; the camera stays in reset (XSHUTDN pull-down) until then.
  bool pmicOk = pmicInit();
#endif
#ifdef CPU_128MHZ
  // Experiment (10-11): the application core runs at 64 MHz by default (HFCLK / 2); 128 MHz as
  // in nrf/samples/bluetooth/nrf_auraconfig, for the JPEG / PNG encoders.
  int divErr = nrfx_clock_divider_set(NRF_CLOCK_DOMAIN_HFCLK, NRF_CLOCK_HFCLK_DIV_1);
  SystemCoreClockUpdate();
  NRF_LOG_RAW_INFO("[mustard] CPU %u MHz (%d)\n", SystemCoreClock / 1000000, divErr);
#endif
#ifdef BOARD_V3
  NRF_LOG_RAW_INFO("%08d [mustard] booting... (nRF5340, V3 board %s, PMIC %s)\n", systemTimeGetMs(), BOARD_SIDE,
                   pmicOk ? "ok" : "NOT OK");
#else
  NRF_LOG_RAW_INFO("%08d [mustard] booting... (nRF5340)\n", systemTimeGetMs());
#endif
  i2cInit();
#ifdef PWR_LEVEL
  // hub #142 (test only, branch test/idle-floor): idle-current floor, one part added at a time.
  //   0: PMIC + camera pins as after cameraProbe() (XSHUTDOWN low, XSLEEP high) + PSRAM CE# high,
  //      nothing else; network core off (PWR_NET_ON: released, ipc_radio idles without BLE)
  //   1: + BLE (network core on), ring in on-chip RAM: no PSRAM, no camera probe
  //   2: + PSRAM boot check, no camera probe
  nrf_gpio_cfg_output(CAM_XSLEEP);
  nrf_gpio_pin_set(CAM_XSLEEP);
  nrf_gpio_cfg_output(CAM_XSHUTDOWN);
  nrf_gpio_pin_clear(CAM_XSHUTDOWN);
  NRF_LOG_RAW_INFO("[pwr] PWR_LEVEL %d\n", PWR_LEVEL);
#if PWR_LEVEL == 0
  psramSkip();
#ifdef PWR_NET_ON
  nrf53_cpunet_enable(true);
#endif
  for (;;) {
    k_sleep(K_FOREVER);
  }
#endif
#endif
#ifdef HW_TEST
  extern void hwTestRun(void);
  hwTestRun();  // hardware check only (src/hw_test.c): no BLE, no camera application
  for (;;) {
    k_sleep(K_FOREVER);
  }
#endif
  // PSRAM boot check (psram.h): write now, read back PSRAM_CHECK_WAIT_MS later without holding
  // up BLE; a picture compressed before then waits for it (image.c).
#if defined(PWR_LEVEL) && PWR_LEVEL == 1
  psramSkip();
#else
  psramCheckStart();
#endif
  if (psramState() == PSRAM_STATE_WAITING) {
    k_timer_start(&psramCheckTimer, K_MSEC(PSRAM_CHECK_WAIT_MS), K_NO_WAIT);
  } else {
    eventQueuePush(EVENT_PSRAM_CHECK);  // failed at once: set up the ring (in RAM) now
  }
  bleInit();
#if defined(BOARD_V3) && !defined(PWR_LEVEL)
  cameraProbe();  // V3 boards start without a camera module (hub #83): say so in the log
#endif
  NRF_LOG_RAW_INFO("%08d [mustard] booted\n", systemTimeGetMs());

#ifdef CAMERA_APP_MONITOR
  eventQueuePush(EVENT_MONITOR_START);
#endif

  for (;;) {
    processEvent(eventQueueWait());
  }
  return 0;
}
