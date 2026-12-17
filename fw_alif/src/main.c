/*
 * fw_alif main (hub #300, SK-B1 first tests). Logs go to RTT (J-Link), lines tagged [T3a] / [T3b] / [T2].
 *
 * Boot: hold CAM_ENBUF (P3_2) low (the camera board is wired straight to J6, not through the level
 * shifter), start Bluetooth, then run the camera sequence once:
 *   T3a  XVCLK (MCLK) on, read the HM0360 model ID over I2C1;
 *   T3b  8-bit parallel capture: one QVGA walking-1 run and one VGA picture at boot, the rest over BLE
 *        (0xE0); per run: frames ok, first-frame latency, frame period, OR / AND of the pixels (all 8
 *        data lines toggle), walking-1 errors.
 * Bluetooth commands (control characteristic 1403, as fw_nrf5340 where the code exists there):
 *   0xB1        T2: send frames back to back (the last camera frame, or a 640x480 synthetic frame) until 0xB0
 *   0xB0        stop
 *   0xB2        T4: send the last camera frame once (frame header v2, raw 8-bit)
 *   0xE0 w d p i n [g]  camera run: w 0 QVGA / 1 VGA, core divider d, pattern p (0x00 / 0x01 / 0x21),
 *                    PCLK invert i, n frames, g 1 = gated output timing; result in RTT and a reply (type 0xE0)
 *   0xE2 rh rl v  extra sensor register write after the tables; 0xE3 clears them
 *   0xE4 wh wl    CPI line width (0 = image width)
 *   0xE1 d      restart XVCLK with divider d and read the model ID again
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#include "ble.h"
#include "cam.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* XVCLK input is SYST_ACLK 160 MHz (checked against the HM0360 frame period): 160 / 11 = 14.5 MHz MCLK,
 * Sensor_Core = PCLK = MCLK / 8 = 1.82 MHz. Kept as the boot default; since PR #90 the capture is byte-exact up
 * to 22.86 MHz in spec (÷7, core ÷1) and 40 MHz over spec, see README "PCLK limits" (hub #300 R2). */
#define MCLK_DIV 11

static bool camOk;
static uint16_t frameId;

static void holdEnbufLow(void)
{
	const struct device *g3 = DEVICE_DT_GET(DT_NODELABEL(gpio3));
	int err = device_is_ready(g3) ? gpio_pin_configure(g3, 2, GPIO_OUTPUT_LOW) : -ENODEV;
	LOG_INF("CAM_ENBUF P3_2 held low (%d)", err);
}

static void logRun(const char *tag, const cam_run_t *r, const cam_result_t *s)
{
	LOG_INF("[%s] %s pattern 0x%02x core /%u inv %u: status %d, frames ok %u err %u, first %u ms, "
		"period %u us, bytes %u, OR 0x%02x AND 0x%02x, walking-1 errors %u",
		tag, r->width == 640 ? "VGA" : "QVGA", r->pattern, r->core_div, r->pclk_invert, s->status, s->frames_ok, s->frames_err, s->first_ms, s->period_us, s->bytes,
		s->or_all, s->and_all, s->pattern_errors);
}

static void cameraSequence(void)
{
	uint16_t id;
	int r = camStart(MCLK_DIV, &id);
	camOk = r == 0;
	LOG_INF("[T3a] XVCLK divider %u, model ID 0x%04x: %s", MCLK_DIV, id, camOk ? "OK" : "FAILED");
	if (!camOk) {
		return;
	}
	/* The rest of the T3b matrix runs over BLE (0xE0) so settings can change without rebuilding. */
	static const cam_run_t runs[] = {
		{320, 8, 0x21, 0, 4, 1},
		{640, 8, 0x00, 0, 4, 1},
	};
	for (size_t i = 0; i < ARRAY_SIZE(runs); i++) {
		cam_result_t s;
		camRun(&runs[i], &s);
		logRun("T3b", &runs[i], &s);
	}
}

/* Frame source for bleSendImage: the camera buffer, or a synthetic gradient (T2 without a camera frame). */
typedef struct {
	const uint8_t *pixels;
	uint16_t seed;
} source_t;

static size_t readFrame(void *ctx, uint32_t offset, uint8_t *dst, size_t n)
{
	source_t *s = ctx;
	if (s->pixels) {
		memcpy(dst, s->pixels + offset, n);
	} else {
		for (size_t i = 0; i < n; i++) {
			dst[i] = (uint8_t)(offset + i + s->seed);
		}
	}
	return n;
}

static bool sendOne(bool camera_only)
{
	uint16_t w = 640, h = 480;
	uint32_t ms = k_uptime_get_32();
	source_t src = {.pixels = camLastFrame(&w, &h, &ms), .seed = frameId};
	if (!src.pixels && camera_only) {
		LOG_WRN("no camera frame to send");
		return false;
	}
	ble_frame_header_t hdr = {
		.width = w, .height = h, .format = BLE_FORMAT_RAW, .length = (uint32_t)w * h,
		.capture_us = ms * 1000u, .frame_id = frameId++,
	};
	if (src.pixels) {
		uint16_t it, dg;
		uint8_t ag;
		camExposure(&it, &ag, &dg);
		hdr.integration = it;
		hdr.analog_gain = ag;
		hdr.digital_gain = dg;
	}
	return bleSendImage(&hdr, readFrame, &src);
}

static void stream(void)
{
	uint32_t t0 = k_uptime_get_32(), frames = 0, bytes = 0;
	ble_command_t cmd;
	for (;;) {
		uint32_t t = k_uptime_get_32();
		if (!sendOne(false)) {
			break;
		}
		frames++;
		bytes += 640 * 480;
		uint32_t dt = k_uptime_get_32() - t;
		LOG_INF("[T2] frame %u sent in %u ms (%u KB/s)", frames, dt, dt ? 307200u / dt : 0);
		if (bleNextCommand(&cmd) && (cmd.data[0] == 0xB0 || cmd.data[0] == 0xB2)) {
			break;
		}
	}
	uint32_t el = k_uptime_get_32() - t0;
	LOG_INF("[T2] stream stopped: %u frames, %u bytes in %u ms = %u KB/s", frames, bytes, el,
		el ? bytes / el : 0);
}

int main(void)
{
	LOG_INF("fw_alif (hub #300) on %s", CONFIG_BOARD_TARGET);
	holdEnbufLow();
	bleInit();
	cameraSequence();

	ble_command_t cmd;
	for (;;) {
		if (!bleWaitCommand(&cmd, K_FOREVER)) {
			continue;
		}
		switch (cmd.data[0]) {
		case 0xB1:
			stream();
			break;
		case 0xB2:
			LOG_INF("[T4] picture sent: %d", sendOne(true));
			break;
		case 0xE0:
			if (cmd.len >= 6 && camOk) {
				cam_run_t r = {cmd.data[1] ? 640 : 320, cmd.data[2], cmd.data[3], cmd.data[4], cmd.data[5],
					       cmd.len > 6 ? cmd.data[6] : 0};
				cam_result_t s;
				camRun(&r, &s);
				logRun("E0", &r, &s);
				bleSendReply(0xE0, &s, sizeof(s));
			}
			break;
		case 0xE1:
			if (cmd.len >= 2) {
				uint16_t id;
				int r = camStart(cmd.data[1], &id);
				camOk = r == 0;
				LOG_INF("[E1] XVCLK divider %u, model ID 0x%04x", cmd.data[1], id);
			}
			break;
		case 0xE2:
			if (cmd.len >= 4) {
				uint16_t reg = (cmd.data[1] << 8) | cmd.data[2];
				LOG_INF("[E2] extra write 0x%04x = 0x%02x (%d)", reg, cmd.data[3], camExtraAdd(reg, cmd.data[3]));
			}
			break;
		case 0xE3:
			camExtraClear();
			LOG_INF("[E3] extra writes cleared");
			break;
		case 0xE4:
			if (cmd.len >= 3) {
				camSetCpiWidth((cmd.data[1] << 8) | cmd.data[2]);
				LOG_INF("[E4] CPI line width %u", (cmd.data[1] << 8) | cmd.data[2]);
			}
			break;
		default:
			break;
		}
	}
	return 0;
}
