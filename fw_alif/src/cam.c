/*
 * HM0360 on the SK-B1 LP-CAM 8-bit parallel port (hub #300).
 *
 * MCLK: the LP-CAM pixel clock output XVCLK (P2_3, pinctrl_lpcam), started here with the clock
 * driver (ALIF_LPCPI_PXL_CLK, M55HE_CFG HE_CAMERA_PIXCLK); the CPI driver only does that for the
 * serial interface. Sensor tables: fw/sensors/hm0360 (base = OpenMV tuning, which already has
 * OpenMV's 8-bit / continuous-PCLK output settings: 0x309E 0x05, 0x30A1-A4 8 / 32, 0x30A5 0x04),
 * then the mode table (QVGA sub-sample 2 / VGA, our line and frame lengths), then the 8-bit
 * interface below instead of fw/'s hm0360_interface_1bit. No software reset (CLAUDE.md: HM0360
 * locks the bus when read back right after SW_RESET).
 */
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/video.h>
#include <zephyr/dt-bindings/clock/alif_balletto_clocks.h>
#include <zephyr/logging/log.h>

#include "hm0360_types.h"
#include "private_include/hm0360_regs.h"
#include "private_include/hm0360_tables.h"
#include "cam.h"

LOG_MODULE_REGISTER(cam, LOG_LEVEL_INF);

static const struct i2c_dt_spec i2c = I2C_DT_SPEC_GET(DT_NODELABEL(hm0360));
static const struct device *const vdev = DEVICE_DT_GET(DT_NODELABEL(lpcam));
static const struct device *const clk = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_NODELABEL(lpcam)));

#define MAX_W 640
#define MAX_H 480
#define NBUF  CONFIG_VIDEO_BUFFER_POOL_NUM_MAX  // 1 in the picture build (hub #307), 2 with diag.overlay

static struct video_buffer *bufs[NBUF];
static hm0360_regval_t extra[16];
static size_t nextra;
static uint16_t cpiWidth;

int camExtraAdd(uint16_t reg, uint8_t value)
{
	for (size_t i = 0; i < nextra; i++) {
		if (extra[i].addr == reg) {
			extra[i].value = value;
			return 0;
		}
	}
	if (nextra == ARRAY_SIZE(extra)) {
		return -ENOMEM;
	}
	extra[nextra++] = (hm0360_regval_t){reg, value, 0xFF, 0};
	return 0;
}

void camExtraClear(void)
{
	nextra = 0;
}

void camSetCpiWidth(uint16_t width)
{
	cpiWidth = width;
}
static struct video_buffer *last;      // held back from the CPI after a run (T4)
static uint16_t last_w, last_h;
static uint32_t last_ms;

int camRegWrite(uint16_t reg, uint8_t value)
{
	uint8_t b[3] = {reg >> 8, reg & 0xFF, value};
	return i2c_write_dt(&i2c, b, sizeof(b));
}

int camRegRead(uint16_t reg, uint8_t *value)
{
	uint8_t a[2] = {reg >> 8, reg & 0xFF};
	return i2c_write_read_dt(&i2c, a, sizeof(a), value, 1);
}

static int applyTable(const hm0360_regval_t *t, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		uint8_t v = t[i].value;
		if (t[i].mask != 0xFF) {
			uint8_t old;
			int err = camRegRead(t[i].addr, &old);
			if (err) {
				LOG_ERR("read 0x%04x failed (%d)", t[i].addr, err);
				return err;
			}
			v = (old & ~t[i].mask) | (t[i].value & t[i].mask);
		}
		int err = camRegWrite(t[i].addr, v);
		if (err) {
			LOG_ERR("write 0x%04x = 0x%02x failed (%d)", t[i].addr, v, err);
			return err;
		}
		if (t[i].delay_ms) {
			k_msleep(t[i].delay_ms);
		}
	}
	return 0;
}

/* M55HE_CFG HE_CAMERA_PIXCLK: bit 0 enable, [24:16] divider. The B1 clock driver has no divider entry
 * for this clock (set_rate returns -ENOTSUP) and does not say what feeds it, so it is written here and
 * the real MCLK is worked out from the HM0360 frame period (camRun). */
#define HE_CAMERA_PIXCLK 0x43007020u

int camStart(uint32_t div, uint16_t *model_id)
{
	*model_id = 0;
	if (!device_is_ready(clk) || !device_is_ready(i2c.bus)) {
		LOG_ERR("clock or I2C device not ready");
		return -ENODEV;
	}
	uint32_t aclk = 0, he = 0;
	clock_control_get_rate(clk, (clock_control_subsys_t)ALIF_OSPI_CLK, &aclk);
	clock_control_get_rate(clk, (clock_control_subsys_t)ALIF_CANFD0_160M_CLK, &he);
	uint32_t before = sys_read32(HE_CAMERA_PIXCLK);
	sys_write32(((div & 0x1FF) << 16) | 1u, HE_CAMERA_PIXCLK);
	LOG_INF("XVCLK: HE_CAMERA_PIXCLK 0x%08x -> 0x%08x (divider %u); SYST_ACLK %u Hz, HE clock %u Hz",
		before, sys_read32(HE_CAMERA_PIXCLK), div, aclk, he);
	k_msleep(5);

	int err = 0;
	uint8_t hi = 0, lo = 0;
	for (int i = 0; i < 5; i++) {
		err = camRegRead(HM0360_REG_MODEL_ID_H, &hi);
		if (!err) {
			err = camRegRead(HM0360_REG_MODEL_ID_L, &lo);
		}
		if (!err) {
			break;
		}
		k_msleep(20);
	}
	*model_id = (uint16_t)(hi << 8) | lo;
	LOG_INF("HM0360 model ID 0x%04x (I2C %d)", *model_id, err);
	if (err) {
		return err;
	}
	if (*model_id != 0x0360) {
		return -EIO;
	}
	/* XSHUTDOWN is not wired on this setup, so the sensor powered up without MCLK and was never reset
	 * with MCLK running (fw/camera.c pulses XSHUTDOWN): software reset instead, write only (no read
	 * back: the HM0360 can lock the bus when read right after SW_RESET, CLAUDE.md), 0x00 as Alif's
	 * zephyr hm0360.c does. */
	err = camRegWrite(HM0360_REG_SW_RESET, 0x00);
	k_msleep(50);
	hi = lo = 0;
	int err2 = camRegRead(HM0360_REG_MODEL_ID_H, &hi);
	err2 = err2 ?: camRegRead(HM0360_REG_MODEL_ID_L, &lo);
	LOG_INF("software reset (write %d), model ID after 0x%04x (I2C %d)", err, (hi << 8) | lo, err2);
	return err2 ? err2 : 0;
}

static uint8_t coreDivCode(uint8_t div)
{
	switch (div) {
	case 1: return 0;
	case 2: return 1;
	case 4: return 2;
	default: return 3;  // 8: the only setting verified on the nRF boards (PLL1CFG 0x07)
	}
}

int camConfigure(const cam_run_t *run)
{
	int err = camRegWrite(HM0360_REG_MODE_SELECT, 0x00);  // sleep while the tables go in
	err = err ?: applyTable(hm0360_base_init, hm0360_base_init_count);
	err = err ?: camRegWrite(HM0360_REG_TEST_PATTERN_MODE, run->pattern);
	if (!err) {
		err = run->width == 640 ? applyTable(hm0360_mode_vga, hm0360_mode_vga_count)
					: applyTable(hm0360_mode_qvga, hm0360_mode_qvga_count);
	}
	const hm0360_regval_t iface[] = {
		// PLL1CFG: I2C / 2, PCLKO / 1, Sensor_Core = MCLK / core_div. 8-bit: PCLK = Sensor_Core.
		{HM0360_REG_PLL1_CONFIG, HM0360_PLL1_I2C_DIV2 | HM0360_PLL1_PCLKO_DIV1 | coreDivCode(run->core_div), 0xFF, 0},
		{HM0360_REG_ANA_REGISTER_04, 0x00, HM0360_SERIAL_WIDTH_MASK, 0},  // [7:6] = 00: 8-bit
		{HM0360_REG_ANA_REGISTER_07, run->pclk_invert ? HM0360_PCLKO_POLARITY_MASK : 0, 0xFF, 0},
		{HM0360_REG_COMMAND_UPDATE, HM0360_COMMAND_UPDATE_APPLY, 0xFF, 0},
	};
	err = err ?: applyTable(iface, ARRAY_SIZE(iface));
	if (!err && run->gated) {
		const hm0360_regval_t gated[] = {
			{HM0360_REG_OPFM_CTRL, HM0360_OPFM_PCLKO_GATED, HM0360_OPFM_PCLKO_GATED, 0},
			{HM0360_REG_PCLKO_GATED_EN, HM0360_PCLKO_GATED_BY_LINE, 0xFF, 0},
			{HM0360_REG_PCLKO_LINE_FRONT_H, 0, 0xFF, 0},
			{HM0360_REG_PCLKO_LINE_FRONT_L, 0, 0xFF, 0},
			{HM0360_REG_PCLKO_LINE_END_H, 0, 0xFF, 0},
			{HM0360_REG_PCLKO_LINE_END_L, 0, 0xFF, 0},
			{HM0360_REG_OUTPUT_EN, HM0360_OUTPUT_EN_VSYNC_MODE, 0xFF, 0},
		};
		err = applyTable(gated, ARRAY_SIZE(gated));
	}
	if (!err && nextra) {
		err = applyTable(extra, nextra);
		LOG_INF("%u extra register writes applied", nextra);
	}
	return err ?: camRegWrite(HM0360_REG_COMMAND_UPDATE, HM0360_COMMAND_UPDATE_APPLY);
}

/* Walking-1 test pattern (0x0601 = 0x21): one step of a walking 1 per pixel along each row, through the
 * base table's gain and tone curve, so the byte values vary a little with AE (seen on the board: period 9,
 * "02 09 10 1d 33 57 80 cd ff", hub #300 T3b). Check: take the period from row 0, then count pixels
 * (from x = period + 1) that differ from the pixel one period earlier. */
static uint8_t patternPeriod;

static void analyse(const uint8_t *p, uint16_t w, uint16_t h, uint8_t pattern, cam_result_t *res)
{
	uint8_t o = 0, a = 0xFF;
	uint32_t bad = 0;
	uint8_t period = 0;
	for (uint8_t q = 2; pattern == 0x21 && q <= 32 && !period; q++) {
		bool same = true;
		for (uint32_t x = q + 1; x < q + 1 + 64 && x < w; x++) {
			same &= p[x] == p[x - q];
		}
		if (same) {
			period = q;
		}
	}
	patternPeriod = period;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *r = p + y * w;
		for (uint32_t x = 0; x < w; x++) {
			o |= r[x];
			a &= r[x];
			if (pattern == 0x21 && (!period || (x > period && r[x] != r[x - period]))) {
				bad++;
			}
		}
	}
	res->or_all = o;
	res->and_all = a;
	res->pattern_errors = bad;
}

#define CPI_BASE 0x43003000u  // lpcam
static void cpiDump(const char *when)
{
	LOG_INF("CPI %s: CTRL 0x%08x INTR 0x%08x ENA 0x%08x CFG 0x%08x FIFO 0x%08x AXIERR 0x%08x FCFG 0x%08x ADDR 0x%08x",
		when, sys_read32(CPI_BASE + 0x00), sys_read32(CPI_BASE + 0x04), sys_read32(CPI_BASE + 0x08),
		sys_read32(CPI_BASE + 0x10), sys_read32(CPI_BASE + 0x14), sys_read32(CPI_BASE + 0x18),
		sys_read32(CPI_BASE + 0x28), sys_read32(CPI_BASE + 0x30));
}

static int cmpU32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

volatile bool camDvpPassive;

void camMclk(uint32_t div)
{
	sys_write32(div ? (((div & 0x1FF) << 16) | 1u) : (sys_read32(HE_CAMERA_PIXCLK) & ~1u), HE_CAMERA_PIXCLK);
}

struct video_buffer *camBuffer(int i)
{
	if (i < 0 || i >= NBUF) {
		return NULL;
	}
	if (!bufs[i]) {
		bufs[i] = video_buffer_alloc(MAX_W * MAX_H + 16384, K_NO_WAIT);  // room for wider CPI lines (0xE4)
		if (!bufs[i]) {
			LOG_ERR("video buffer %d: out of memory", i);
		} else {
			LOG_INF("video buffer %d at %p", i, (void *)bufs[i]->buffer);
		}
	}
	return bufs[i];
}

int camRun(const cam_run_t *run, cam_result_t *res)
{
	memset(res, 0, sizeof(*res));
	uint16_t w = cpiWidth ? cpiWidth : run->width, h = run->width == 640 ? 480 : 240;
	uint32_t size = (uint32_t)w * h;
	if (size > MAX_W * MAX_H + 16384) {
		return res->status = -EINVAL;
	}

	for (int i = 0; i < NBUF; i++) {
		if (!camBuffer(i)) {
			return res->status = -ENOMEM;
		}
	}
	last = NULL;
	struct video_buffer *lastGood = NULL;
	int err = camConfigure(run);
	if (err) {
		return res->status = err;
	}
	struct video_format fmt = {.pixelformat = VIDEO_PIX_FMT_GREY, .width = w, .height = h, .pitch = w};
	err = video_set_format(vdev, VIDEO_EP_OUT, &fmt);
	if (err) {
		LOG_ERR("set_format %ux%u failed (%d)", w, h, err);
		return res->status = err;
	}
	/* hub #300 R2: queue only as many buffers as frames still to come, so no capture is in flight when the last
	 * frame is dequeued: the driver runs out of buffers and stops the CPI between frames. Stopping the CPI
	 * (CAM_CTRL = 0) in the middle of a capture makes it write a frame of repeated pixels into the buffer it
	 * filled before, i.e. over the frame just handed to us; that, not the PCLK, was the "> ~2 MHz is bad" limit. */
	const int nq = MIN(NBUF, (int)run->frames);
	for (int i = 0; i < nq; i++) {
		bufs[i]->bytesused = 0;
		video_enqueue(vdev, VIDEO_EP_OUT, bufs[i]);
	}
	uint32_t t0 = k_uptime_get_32();
	uint32_t prev = 0, nper = 0;
	static uint32_t per[64];
	err = video_stream_start(vdev);
	if (err) {
		LOG_ERR("stream start failed (%d)", err);
		return res->status = err;
	}
	for (int f = 0; f < run->frames; f++) {
		struct video_buffer *vb = NULL;
		err = video_dequeue(vdev, VIDEO_EP_OUT, &vb, K_MSEC(2000));
		uint32_t now = k_cycle_get_32();
		if (err || !vb) {
			LOG_WRN("frame %d: no frame in 2 s (%d)", f, err);
			cpiDump("timeout");
			res->frames_err++;
			break;
		}
		if (f == 0) {
			res->first_ms = k_uptime_get_32() - t0;
		} else if (nper < ARRAY_SIZE(per)) {
			per[nper++] = k_cyc_to_us_floor32(now - prev);
		}
		prev = now;
		res->bytes = vb->bytesused;
		bool good = vb->bytesused == size;
		if (good) {
			res->frames_ok++;
		} else {
			res->frames_err++;
		}
		if (good) {
			lastGood = vb;
		}
		bool final = f == run->frames - 1;
		if (final) {
			last = vb;  // keep it out of the CPI until the next run
			last_w = w;
			last_h = h;
			last_ms = k_uptime_get_32();
		} else if (f + NBUF < run->frames) {
			video_enqueue(vdev, VIDEO_EP_OUT, vb);  // frames f + 1 .. f + NBUF - 1 already have a buffer
			if (NBUF == 1) {
				video_stream_start(vdev);  // one buffer: the driver stopped after the frame (every other frame)
			}
		}
	}
	video_stream_stop(vdev);
	video_flush(vdev, VIDEO_EP_OUT, true);
	struct video_buffer *stale;
	while (video_dequeue(vdev, VIDEO_EP_OUT, &stale, K_NO_WAIT) == 0) {
		// flush(cancel) moved the queued buffers to the output queue: take them back
	}
	if (!last && lastGood) {
		/* a later frame timed out: the CPI was waiting on the other buffer, so the good one is intact */
		last = lastGood;
		last_w = w;
		last_h = h;
		last_ms = k_uptime_get_32();
	}
	if (nper) {
		qsort(per, nper, sizeof(per[0]), cmpU32);
		res->period_us = per[nper / 2];
	}
	if (last) {
		analyse(last->buffer, w, h, run->pattern, res);
		const uint8_t *p = last->buffer;
		LOG_INF("pattern period %u", patternPeriod);
		LOG_INF("row 0: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", p[0],
			p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
		p += w * (h / 2);
		LOG_INF("row %u: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", h / 2,
			p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13], p[14],
			p[15]);
	}
	return res->status = (res->frames_ok ? 0 : -EIO);
}

const uint8_t *camLastFrame(uint16_t *width, uint16_t *height, uint32_t *capture_ms)
{
	if (!last) {
		return NULL;
	}
	*width = last_w;
	*height = last_h;
	*capture_ms = last_ms;
	return last->buffer;
}

void camExposure(uint16_t *integration, uint8_t *again, uint16_t *dgain)
{
	uint8_t h = 0, l = 0, g = 0, dh = 0, dl = 0;
	camRegRead(0x0202, &h);
	camRegRead(0x0203, &l);
	camRegRead(0x0205, &g);
	camRegRead(0x020E, &dh);
	camRegRead(0x020F, &dl);
	*integration = (uint16_t)(h << 8) | l;
	*again = g;
	*dgain = (uint16_t)(dh << 8) | dl;
}
