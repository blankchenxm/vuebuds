/*
 * fw_alif main (hub #307): the V3 picture flow of fw_nrf5340 on the Alif SK-B1. The shared code is compiled
 * straight from fw_nrf5340/src (CMakeLists.txt): BLE service and protocol (ble.c), pictures / timed capture /
 * ring scheduling (snapshot.c), formats and exposure commands (image.c), ring and M2 commands (ring.c,
 * ringcmd.c), encoders (codec*.c). This file is fw_nrf5340/src/main.c's event loop without the Monitor, PSRAM,
 * PMIC and power parts; the camera, clock and wake timers are camera_alif.c / timesync_alif.c.
 *
 * Differences from the V3 (README "V3 flow on the SK-B1"):
 *   - name "mustardA" (prj.conf), 2M PHY asked for once connected (the Mac picks 1M otherwise, hub #300 T2);
 *   - boot format JPEG q85 (no PSRAM: pictures go into the DTCM ring compressed, hub #307 B2);
 *   - no bridge time sync (0xB5 / 0xB7 not taken): 0xBB (INTERFACES D2 way A) only;
 *   - PCLK 22.86 MHz, AE ceiling 8.3 ms = 277 VGA lines (hub #307 A1).
 * Kept from hub #300 for camera test runs, before the first picture only (cam.c):
 *   0xE0 w d p i n [g]  camera run, result in RTT and a reply (type 0xE0)
 *   0xE1 d / 0xE2 rh rl v / 0xE3 / 0xE4 wh wl   XVCLK divider / extra register writes / clear / CPI line width
 *   0xE5        XSLEEP / XSHUTDOWN wiring check (hub #307 step 0), result in RTT
 *   0xE6        controller vendor command probe (hub #307 D2), any time while connected, result in RTT
 *   0xE7 n      frames skipped after each wake (hub #307 E2), any time; boot value CAM_WAKE_SKIP
 *   0xE8 a b [t] ask the central for interval a-b x 1.25 ms (timeout t x 40 ms) now (hub #307 E6)
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>

#include "nrf_log.h"
#include "event.h"
#include "camera.h"
#include "snapshot.h"
#include "ble.h"
#include "image.h"
#include "timesync.h"
#include "ringcmd.h"
#include "timers.h"
#include "cam.h"

extern void cameraReleaseForTest(void);  // camera_alif.c
extern void cameraPinCheck(void);        // camera_alif.c: 0xE5 XSLEEP / XSHUTDOWN check
extern void cameraSetWakeSkip(uint8_t n); // camera_alif.c: 0xE7

static bool streaming;
static bool streamPaused;

#ifndef BOARD_EARCLIP
static void holdEnbufLow(void)
{
	// CAM_ENBUF P3_2: the camera board is wired straight to J6, not through the level shifter (hub #300).
	const struct device *g3 = DEVICE_DT_GET(DT_NODELABEL(gpio3));
	int err = device_is_ready(g3) ? gpio_pin_configure(g3, 2, GPIO_OUTPUT_LOW) : -ENODEV;
	NRF_LOG_RAW_INFO("[mustard] CAM_ENBUF P3_2 held low (%d)\n", err);
}
#endif

/* 2M PHY once connected; not from the connected callback (BT RX thread, CLAUDE.md "桥"). */
static struct bt_conn *phyConn;
static void phyRequest(struct k_work *work)
{
	if (phyConn) {
		int err = bt_conn_le_phy_update(phyConn, BT_CONN_LE_PHY_PARAM_2M);
		NRF_LOG_RAW_INFO("%08d [ble] asked for the 2M PHY (%d)\n", systemTimeGetMs(), err);
	}
}
static K_WORK_DELAYABLE_DEFINE(phyWork, phyRequest);
static void phyConnected(struct bt_conn *conn, uint8_t err)
{
	if (!err) {
		phyConn = conn;
		k_work_schedule(&phyWork, K_MSEC(500));
	}
}
static void phyDisconnected(struct bt_conn *conn, uint8_t reason)
{
	phyConn = NULL;
	k_work_cancel_delayable(&phyWork);
}
BT_CONN_CB_DEFINE(phyCallbacks) = {
	.connected = phyConnected,
	.disconnected = phyDisconnected,
};

/* hub #307 D2 probe (test command 0xE6, any time while connected): does the Alif ROM controller answer the
 * audio-sync vendor commands that could give connection event times (co_hci.h HCI_VS_AUSY_*: 0xFC66 connection
 * event count, 0xFC67 event TX time, 0xFC68 last RX time, 0xFC69 clock sample)? Their parameters are not in the
 * SDK headers: each is sent with the connection handle (2 bytes) and with no parameters; status and the
 * returned bytes are logged, 3 rounds 100 ms apart. Runs on the system work queue, not the BT RX thread. */
static void vsProbe(struct k_work *work)
{
	uint16_t h = 0;
	if (!phyConn || bt_hci_get_conn_handle(phyConn, &h)) {
		NRF_LOG_RAW_INFO("[E6] not connected\n");
		return;
	}
	static const uint16_t ops[] = {0xFC66, 0xFC67, 0xFC68, 0xFC69};
	for (int round = 0; round < 3; round++) {
		for (size_t i = 0; i < ARRAY_SIZE(ops); i++) {
			for (int withHandle = 1; withHandle >= 0; withHandle--) {
				struct net_buf *buf = bt_hci_cmd_create(ops[i], withHandle ? 2 : 0);
				if (!buf) {
					continue;
				}
				if (withHandle) {
					net_buf_add_le16(buf, h);
				}
				struct net_buf *rsp = NULL;
				int err = bt_hci_cmd_send_sync(ops[i], buf, &rsp);
				char hex[3 * 20 + 1] = "";
				if (rsp) {
					for (int k = 0; k < MIN(rsp->len, 20); k++) {
						snprintk(hex + 3 * k, 4, "%02x ", rsp->data[k]);
					}
				}
				NRF_LOG_RAW_INFO("%08d [E6] 0x%04x %s: err %d, %u B: %s\n", systemTimeGetMs(), ops[i],
						 withHandle ? "handle" : "no args", err, rsp ? rsp->len : 0, hex);
				if (rsp) {
					net_buf_unref(rsp);
				}
			}
		}
		k_msleep(100);
	}
}
static K_WORK_DEFINE(vsProbeWork, vsProbe);

/* hub #307 E6 (test command 0xE8 min max [timeout], units 1.25 ms / 10 ms): the board asks the central for
 * new connection parameters now, as CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS did 5 s after connecting. */
static struct bt_le_conn_param m_e8Param;
static void e8One(struct bt_conn *conn, void *data)
{
	int err = bt_conn_le_param_update(conn, &m_e8Param);
	NRF_LOG_RAW_INFO("%08d [E8] asked for interval %u-%u x 1.25 ms, timeout %u x 10 ms: %d\n", systemTimeGetMs(),
			 m_e8Param.interval_min, m_e8Param.interval_max, m_e8Param.timeout, err);
}
static void e8Request(struct k_work *w)
{
	bt_conn_foreach(BT_CONN_TYPE_LE, e8One, NULL);
}
static K_WORK_DEFINE(e8Work, e8Request);

/* hub #307 E6: recovery when the Alif ROM controller stops completing notifications and then answers no HCI
 * command (through the nRF5340 bridge, about once in 5 min of ring + fetch; and every time after the central
 * rejected a connection parameter request). First stalled packet on a connection (ble.c, 2 s without a free
 * slot): restart only the controller (bleRestartController(): bt_disable / bt_enable, ES0 powered down and up)
 * from its own thread; ring, clock and time sync stay. Disconnecting does not help (the controller never
 * answers the command). Still that connection 20 s later, or the restart failed: reboot. A fatal error (e.g.
 * the host's "Controller unresponsive" assert) also reboots instead of halting. sys_reboot() is the SE's
 * whole-SoC reset (both types on the Balletto); NVIC_SystemReset() is not used: on the M55-HE it left the core
 * and its debug port dead until an SE reset (12-17). */
static uint32_t m_stallConn;
static uint32_t m_restarts;
static K_SEM_DEFINE(restartSem, 0, 1);

static void stallRebootCheck(struct k_timer *t)
{
	if (m_stallConn && bleConnection() == m_stallConn) {
		sys_reboot(SYS_REBOOT_COLD);
	}
}
static K_TIMER_DEFINE(stallTimer, stallRebootCheck, NULL);

static void restartThread(void *a, void *b, void *c)
{
	for (;;) {
		k_sem_take(&restartSem, K_FOREVER);
		uint32_t t0 = systemTimeGetMs();
		int err = bleRestartController();
		m_restarts++;
		NRF_LOG_RAW_INFO("%08d [main] Bluetooth controller restarted (%d) in %u ms, %u since boot\n",
				 systemTimeGetMs(), err, systemTimeGetMs() - t0, m_restarts);
		if (err) {
			sys_reboot(SYS_REBOOT_COLD);
		}
	}
}
K_THREAD_DEFINE(restartTid, 2048, restartThread, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0, 0);

void bleNotifyStalled(uint32_t count)
{
	uint32_t conn = bleConnection();
	if (conn == 0 || conn == m_stallConn) {
		return;  // already recovering this connection
	}
	m_stallConn = conn;
	NRF_LOG_RAW_INFO("%08d [main] notifications stalled on connection %u: restarting the controller (reboot "
			 "in 20 s if that does not end it)\n", systemTimeGetMs(), conn);
	k_timer_start(&stallTimer, K_SECONDS(20), K_NO_WAIT);
	k_sem_give(&restartSem);
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(reason);
	ARG_UNUSED(esf);
	sys_reboot(SYS_REBOOT_COLD);
}

static void logRun(const cam_run_t *r, const cam_result_t *s)
{
	NRF_LOG_RAW_INFO("[E0] %s pattern 0x%02x core /%u inv %u: status %d, frames ok %u err %u, first %u ms, "
			 "period %u us, bytes %u, OR 0x%02x AND 0x%02x, walking-1 errors %u\n",
			 r->width == 640 ? "VGA" : "QVGA", r->pattern, r->core_div, r->pclk_invert, s->status, s->frames_ok,
			 s->frames_err, s->first_ms, s->period_us, s->bytes, s->or_all, s->and_all, s->pattern_errors);
}

/* hub #300 camera test commands; false if cmd is not one of them. */
static bool testCommand(const ble_command_t *cmd)
{
	uint8_t c = cmd->data[0];
	if (c == 0xE6) {
		k_work_submit(&vsProbeWork);
		return true;
	}
	if (c == 0xE8 && cmd->len >= 3) {
		m_e8Param = (struct bt_le_conn_param)BT_LE_CONN_PARAM_INIT(cmd->data[1], cmd->data[2], 0,
									     cmd->len >= 4 ? cmd->data[3] * 4 : 400);
		k_work_submit(&e8Work);
		return true;
	}
	if (c == 0xE7 && cmd->len >= 2) {
		cameraSetWakeSkip(cmd->data[1]);
		NRF_LOG_RAW_INFO("%08d [main] frames skipped after each wake: %u\n", systemTimeGetMs(), cmd->data[1]);
		return true;
	}
	if (c < 0xE0 || c > 0xE5) {
		return false;
	}
	if (snapshotActive() || streaming || cameraModelId() != 0) {
		NRF_LOG_RAW_INFO("%08d [main] 0x%02x: camera test runs only before the first picture\n", systemTimeGetMs(), c);
		return true;
	}
	static bool camOk;
	const uint8_t *d = cmd->data;
	switch (c) {
	case 0xE0:
		if (cmd->len >= 6 && camOk) {
			cam_run_t r = {d[1] ? 640 : 320, d[2], d[3], d[4], d[5], cmd->len > 6 ? d[6] : 0};
			cam_result_t s;
			camRun(&r, &s);
			logRun(&r, &s);
			bleSendReply(0xE0, &s, sizeof(s));
		}
		break;
	case 0xE1:
		if (cmd->len >= 2) {
			uint16_t id;
			cameraReleaseForTest();
			camOk = camStart(d[1], &id) == 0;
			NRF_LOG_RAW_INFO("[E1] XVCLK divider %u, model ID 0x%04x\n", d[1], id);
		}
		break;
	case 0xE5:
		cameraPinCheck();
		break;
	case 0xE2:
		if (cmd->len >= 4) {
			uint16_t reg = (d[1] << 8) | d[2];
			NRF_LOG_RAW_INFO("[E2] extra write 0x%04x = 0x%02x (%d)\n", reg, d[3], camExtraAdd(reg, d[3]));
		}
		break;
	case 0xE3:
		camExtraClear();
		break;
	case 0xE4:
		if (cmd->len >= 3) {
			camSetCpiWidth((d[1] << 8) | d[2]);
		}
		break;
	}
	return true;
}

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
		// INTERFACES C2 (hub #124): no reboot; the ring keeps capturing, the timed capture stops.
		NRF_LOG_RAW_INFO("%08d [main] disconnected: no reboot (0xBC reboots), ring mode %u\n", systemTimeGetMs(),
				 snapshotMode());
		snapshotDisconnected();
		break;

	case EVENT_CAMERA_STREAM_START:
		if (streaming && streamPaused) {
			streamPaused = false;
			NRF_LOG_RAW_INFO("%08d [main] stream resumed\n", systemTimeGetMs());
			eventQueuePush(EVENT_CAMERA_READY_NEXT_FRAME);
			break;
		}
		if (snapshotActive() && !snapshotHandOver()) {
			NRF_LOG_RAW_INFO("%08d [main] taking pictures (0xB2 / 0xB8): stream start ignored\n", systemTimeGetMs());
			break;
		}
		streaming = true;
		cameraInit();
		cameraStartStream();
		break;

	case EVENT_CAMERA_SNAPSHOT:
		if (streaming) {
			NRF_LOG_RAW_INFO("%08d [main] streaming (0xB1): picture request ignored\n", systemTimeGetMs());
			break;
		}
		snapshotRequest();
		break;

	case EVENT_CAMERA_CAPTURE_DONE: {
		if (snapshotActive()) {
			snapshotFrameDone();
			break;
		}
		camera_frame_t frame;
		if (cameraGetFrame(&frame)) {
			imagePrepare(&frame);
			imageSend(&frame);
		}
		if (bleConnection()) {
			eventQueuePush(EVENT_CAMERA_READY_NEXT_FRAME);
		} else {
			streamPaused = true;
			NRF_LOG_RAW_INFO("%08d [main] disconnected: stream paused until the next 0xB1\n", systemTimeGetMs());
		}
		break;
	}

	case EVENT_CAMERA_READY_NEXT_FRAME:
		cameraReadyNextFrame();
		break;

	case EVENT_CAMERA_ASLEEP:
		snapshotAsleep();
		break;

	case EVENT_CAMERA_TIMED:
		snapshotTimedTick();
		break;

	case EVENT_CAMERA_RING_DUE:
		snapshotRingDue();
		break;

	case EVENT_BLE_COMMAND: {
		ble_command_t cmd;
		while (bleNextCommand(&cmd)) {
			if (cmd.data[0] == RINGCMD_REBOOT) {
				NRF_LOG_RAW_INFO("%08d [main] 0xBC: reboot\n", systemTimeGetMs());
				k_msleep(20);
				sys_reboot(SYS_REBOOT_COLD);
			}
			if (cmd.data[0] == TIMESYNC_CMD_REFERENCE || cmd.data[0] == TIMESYNC_CMD_SNAPSHOT_AT) {
				uint64_t at;
				bool timed = timesyncCommand(&cmd, &at);
				if (cmd.data[0] == TIMESYNC_CMD_SNAPSHOT_AT && !streaming) {
					if (timed) {
						snapshotRequestAt(at);
					} else {
						snapshotRequest();
					}
				}
				continue;
			}
			if (cmd.data[0] == SNAPSHOT_CMD_TIMED) {
				if (streaming) {
					NRF_LOG_RAW_INFO("%08d [main] streaming (0xB1): timed capture / ring ignored\n",
							 systemTimeGetMs());
				} else {
					ringcmdCommand(&cmd);
				}
				continue;
			}
			if (cmd.data[0] == RINGCMD_STATUS || cmd.data[0] == RINGCMD_FETCH ||
			    cmd.data[0] == RINGCMD_FETCH_FORMAT) {
				ringcmdCommand(&cmd);
				continue;
			}
			if (testCommand(&cmd)) {
				continue;
			}
			imageCommand(&cmd);
			if (cmd.data[0] == IMAGE_CMD_SET_EXPOSURE) {
				snapshotExposureChanged();
			} else if (cmd.data[0] == IMAGE_CMD_CODEC_BENCH && !streaming) {
				snapshotRequest();
			}
		}
		break;
	}

	default:
		NRF_LOG_RAW_INFO("%08d [main] unhandled event:%d\n", systemTimeGetMs(), event);
		break;
	}
}

int main(void)
{
	NRF_LOG_RAW_INFO("%08d [mustard] booting... (Alif %s, hub #307)\n", systemTimeGetMs(), CONFIG_BOARD_TARGET);
#ifndef BOARD_EARCLIP
	holdEnbufLow();  // SK-B1 only: the ear clip has no level shifter (P3_2 not connected); its pins are set in earclip.c
#endif
	bleInit();
	cameraProbe();
	ringcmdInit();  // the ring in the DTCM (no PSRAM), ready from boot
	NRF_LOG_RAW_INFO("%08d [mustard] booted\n", systemTimeGetMs());
	for (;;) {
		processEvent(eventQueueWait());
	}
	return 0;
}
