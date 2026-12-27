/*
 * fw_nrf5340's camera.h (and the parts of capture.h the shared picture code uses) on the SK-B1, hub #307 B3:
 * the HM0360 on the LP-CAM 8-bit port, one picture at a time, S2 sleep (XSLEEP low, MCLK off) between pictures,
 * XSHUTDOWN reset at init. fw_nrf5340/src/snapshot.c, image.c, ringcmd.c and ring.c run on top of this unchanged.
 *
 * Clocks: MCLK = 160 MHz / 7 = 22.86 MHz (the highest in the HM0360's 24 MHz spec, hub #300 R2 / README "PCLK
 * limits"); VGA Sensor_Core = MCLK (PCLK 22.86 MHz, line 688 clocks = 30.1 us); QVGA Sensor_Core = MCLK / 2
 * (11.43 MHz, line 376 = 32.9 us: sub-2 at core / 1 needs >= ~20 us and >= 420 clocks a line).
 *
 * What the nRF does in hardware (DPPI) is done in software here:
 *   - frame time: our wrapper around the CPI driver's interrupt reads the clock on the VSYNC interrupt
 *     (timesyncLastFvldUs); the STOP interrupt time is kept too, and if no VSYNC came within one readout
 *     before it, the frame start is worked out from STOP - (lines + 2) x line time (logged);
 *   - wake at a time (cameraWakeAt): a kernel timer 2 ms ahead turns MCLK on, a second one ~0.3 ms ahead
 *     busy-waits to the time and sets XSLEEP high;
 *   - sleep: XSLEEP low right after the frame, not on the frame boundary (FVLD is low for only ~3 us between
 *     frames at 22.86 MHz); MCLK stays on for one more frame so the sensor can finish it, then off
 *     (EVENT_CAMERA_ASLEEP). If that costs the next wake a frame, it is one frame of ~25 ms, not 355 ms.
 * Capture: one video buffer; arming enqueues it and starts the CPI (snapshot mode, waits for VSYNC), the driver
 * stops by itself after the frame (no buffer left), which never stops the CPI inside a frame (hub #300 R2).
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/video.h>
#include <zephyr/irq.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/sys_io.h>

#include "nrf_log.h"
#include "event.h"
#include "timers.h"
#include "camera.h"
#include "capture.h"
#include "timesync.h"
#include "cam.h"
#include "board.h"
#ifdef BOARD_EARCLIP
#include "earclip.h"
#endif

#if defined(CAM_MODE_QVGA)
#define CAM_W 320
#define CAM_H 240
#define CAM_CORE_DIV 2
#define CAM_LINE_PCK 376
#define AE_V3_NO_CEILING_US (272u * 376u)  // V3 QVGA: frame length - 4 lines of 376 us = 102 ms
#elif defined(CAM_MODE_VGA)
#define CAM_W 640
#define CAM_H 480
#define CAM_CORE_DIV 1
#define CAM_LINE_PCK 688
#define AE_V3_NO_CEILING_US (512u * 688u)  // V3 VGA: frame length - 4 lines of 688 us = 352 ms
#else
#error "fw_alif: CAM_MODE must be VGA or QVGA"
#endif
#define CAM_MCLK_DIV 7
#define CAM_PCLK_HZ (160000000u / CAM_MCLK_DIV / CAM_CORE_DIV)
#define LINE_NS ((uint32_t)((uint64_t)CAM_LINE_PCK * 1000000000u / CAM_PCLK_HZ))  // VGA 30100, QVGA 32900
#define LINES_FOR_US(us) ((uint32_t)(((uint64_t)(us) * 1000u + LINE_NS / 2) / LINE_NS))
/* Boot ceiling (Xiaomeng 12-17, hub #307 A1): about 8.3 ms like the V3 boot default (INTERFACES C2, hub #184),
 * and the same for the flicker step = 1/120 s (VGA 277 lines, QVGA 253). */
#define AE_BOOT_LINES LINES_FOR_US(8333)
/* "No ceiling" (0xB6 0, or 0 in 0xB6 2): the V3's longest integration in time. With AE on the HM0360 frame here
 * grows with the integration (hub #300 R2: frame = output lines + 36 + integration + 1), so the frame length does
 * not cap it as on the V3. */
#define AE_MAX_INTG_LIMIT LINES_FOR_US(AE_V3_NO_CEILING_US)
#define AE_FS_POWER_UP 0x011C  // 284 lines, the sensor's power-up flicker step
#define FRAME_MIN_LINES (CAM_H + 36)

#if defined(CAM_TEST_PATTERN_COLOR_BAR)
#define CAM_PATTERN 0x01
#elif defined(CAM_TEST_PATTERN_WALKING_1)
#define CAM_PATTERN 0x21
#else
#define CAM_PATTERN 0x00
#endif

/* XSLEEP / XSHUTDOWN pins: board.h (SK-B1 or ear clip, hub #325) */
#define XSHUTDOWN_LOW_MS 10
#define XSLEEP_SETTLE_US 100     // >= 10 us from XSLEEP high to I2C (datasheet table 6.2)
#define MCLK_LEAD_US 2000        // MCLK on this long before XSLEEP high (as the nRF)
#define WAKE_SPIN_US 300         // the last stretch before a wake time is busy-waited (kernel ticks are 100 us)
#define CANCEL_MARGIN_US 3000    // cameraCancelWakeAt(): nothing has happened yet this far ahead
#define REG_MODE_SELECT 0x0100

static const struct device *const vdev = DEVICE_DT_GET(DT_NODELABEL(lpcam));
static const struct device *const gpioXsleep = DEVICE_DT_GET(XSLEEP_GPIO_NODE);
static const struct device *const gpioXshutdown = DEVICE_DT_GET(XSHUTDOWN_GPIO_NODE);

static bool m_inited;
static uint8_t m_state = CAMERA_STATE_UNCHECKED;
static uint16_t m_model;
static volatile bool m_mclk;  // also set from the wake timer (ISR)
static volatile bool m_xsleep;
static struct video_buffer *m_buf;
static volatile bool m_armed;
static struct video_buffer *m_done;  // the last completed frame
static capture_stats_t m_stats;
static uint64_t m_arm_us;

static void mclk(bool on)
{
	camMclk(on ? CAM_MCLK_DIV : 0);
	m_mclk = on;
}

static void xsleep(bool high)
{
	gpio_pin_set_raw(gpioXsleep, XSLEEP_PIN, high);
	m_xsleep = high;
}

/* ---- frame time: wrapper around the CPI driver's interrupt ---- */

#define CPI_NODE DT_NODELABEL(lpcam)
#define CPI_BASE DT_REG_ADDR(CPI_NODE)
#define CPI_IRQ DT_IRQN(CPI_NODE)
#define CAM_INTR 0x04
#define CAM_INTR_ENA 0x08
#define INTR_VSYNC BIT(16)
#define INTR_STOP BIT(0)

static struct _isr_table_entry m_cpiOrig;
static volatile uint64_t m_vsyncUs, m_stopUs, m_frameUs;
static volatile uint32_t m_vsyncCount;
static volatile bool m_frameFromVsync;

static void cpiIsr(const void *arg)
{
	uint32_t st = sys_read32(CPI_BASE + CAM_INTR) & sys_read32(CPI_BASE + CAM_INTR_ENA);
	uint64_t now = timesyncLocalUs();
	if (st & INTR_VSYNC) {
		m_vsyncUs = now;
		m_vsyncCount++;
	}
	if (st & INTR_STOP) {
		m_stopUs = now;
		// The frame started (CAM_H + 2) lines before its last line; a VSYNC that came no earlier than that
		// (with 2 ms of slack) is this frame's.
		uint64_t readout = ((uint64_t)(CAM_H + 2) * LINE_NS) / 1000u;
		m_frameFromVsync = m_vsyncUs && now - m_vsyncUs <= readout + 2000;
		m_frameUs = m_frameFromVsync ? m_vsyncUs : now - readout;
	}
	m_cpiOrig.isr(m_cpiOrig.arg);
}

static void hookCpiIsr(void)
{
	unsigned int idx = CPI_IRQ - CONFIG_GEN_IRQ_START_VECTOR;
	m_cpiOrig = _sw_isr_table[idx];
	irq_connect_dynamic(CPI_IRQ, DT_IRQ(CPI_NODE, priority), cpiIsr, NULL, 0);
}

uint64_t cameraFrameStartUs(void)
{
	return m_frameUs;
}

/* ---- capture ---- */

/* Given by arm(): the thread dequeues only frames the picture flow asked for, so the 0xE0 test runs
 * (cam.c camRun, its own dequeue) keep theirs. */
static K_SEM_DEFINE(m_armSem, 0, 1);
#ifndef CAM_WAKE_SKIP
#define CAM_WAKE_SKIP 0  // frames dropped after each arm (build option, -DEXTRA_DEFINES=CAM_WAKE_SKIP=n)
#endif
static volatile uint8_t m_skipLeft;
static uint8_t m_wakeSkip = CAM_WAKE_SKIP;

void cameraSetWakeSkip(uint8_t n)
{
	m_wakeSkip = n;
}
#ifdef CAM_WAKE_TRACE
static uint8_t m_wakeIndex;
#endif

static void captureThread(void *a, void *b, void *c)
{
	for (;;) {
		k_sem_take(&m_armSem, K_FOREVER);
		struct video_buffer *vb = NULL;
		while (video_dequeue(vdev, VIDEO_EP_OUT, &vb, K_FOREVER) || !vb) {
		}
#ifdef CAM_WAKE_TRACE
		/* Diagnostic (hub #307 E2): every frame after a wake, kept or skipped: mean (every 16th byte),
		 * exposure registers as read now, time since arm. */
		{
			uint32_t sum = 0, n = 0;
			for (uint32_t i = 0; i < vb->bytesused; i += 16, n++) {
				sum += vb->buffer[i];
			}
			uint16_t it, dg;
			uint8_t ag;
			camExposure(&it, &ag, &dg);
			NRF_LOG_RAW_INFO("[wake] frame %u: mean %u, bytes %u, %u us after arm, regs intg %u again 0x%02x dgain 0x%03x\n",
					 m_wakeIndex++, n ? sum / n : 0, vb->bytesused,
					 (uint32_t)(timesyncLocalUs() - m_arm_us), it, ag, dg);
		}
#endif
		/* Experiment (hub #308 brightness swings): let the sensor's auto exposure see CAM_WAKE_SKIP frames
		 * after a wake before the one that is kept. */
		if (m_skipLeft) {
			m_skipLeft--;
			vb->bytesused = 0;
			video_enqueue(vdev, VIDEO_EP_OUT, vb);
			video_stream_start(vdev);
			k_sem_give(&m_armSem);
			continue;
		}
		m_armed = false;
		m_done = vb;
		m_stats.frame++;
		m_stats.segments = 1;
		m_stats.segment_bytes[0] = vb->bytesused;
		m_stats.overflow = vb->bytesused > (uint32_t)CAM_W * CAM_H;
		m_stats.ok = vb->bytesused == (uint32_t)CAM_W * CAM_H;
		m_stats.duration_us = (uint32_t)(m_stopUs - m_frameUs);
		m_stats.start_us = (uint32_t)m_frameUs;
		m_stats.arm_to_fvld_us = m_frameUs > m_arm_us ? (uint32_t)(m_frameUs - m_arm_us) : 0;
		eventQueuePush(EVENT_CAMERA_CAPTURE_DONE);
	}
}
// Cooperative: only hands the frame over, and must not wait behind the main thread's JPEG encode.
K_THREAD_DEFINE(m_captureThread, 1024, captureThread, NULL, NULL, NULL, K_PRIO_COOP(2), 0, 0);

const capture_stats_t *capture_stats(void)
{
	return &m_stats;
}

static void arm(void)
{
	if (m_armed || !m_buf) {
		return;
	}
	m_buf->bytesused = 0;
	m_arm_us = timesyncLocalUs();
	m_armed = true;
	m_skipLeft = m_wakeSkip;
#ifdef CAM_WAKE_TRACE
	m_wakeIndex = 0;
#endif
	k_sem_give(&m_armSem);
	video_enqueue(vdev, VIDEO_EP_OUT, m_buf);
	int err = video_stream_start(vdev);  // snapshot mode, waits for VSYNC; stops itself after the frame
	if (err) {
		m_armed = false;
		NRF_LOG_RAW_INFO("%08d [cam] CPI start failed (%d)\n", systemTimeGetMs(), err);
	}
}

/* The RAM after the video buffers: the encoders' workspace and the ring without a PSRAM (image.c / ringcmd.c),
 * the DTCM region ring_ram of the overlay. */
#define RING_RAM_NODE DT_NODELABEL(ring_ram)
uint8_t *frame_pool_after(uint32_t slots, uint32_t *size)
{
	ARG_UNUSED(slots);
	*size = DT_REG_SIZE(RING_RAM_NODE);
	return (uint8_t *)DT_REG_ADDR(RING_RAM_NODE);
}

uint8_t *capture_frame(void)
{
	return m_done ? m_done->buffer : NULL;
}

bool capture_mclk_running(void)
{
	return m_mclk;
}

/* ---- sensor ---- */

#ifdef BOARD_EARCLIP
/* hub #325, order version 7: +2V8 at 2.8 V (it starts at 3.3 V, the HM0360's AVDD operating maximum is 3.0 V), then XSLEEP
 * low, then XSHUTDN high, then >= 400 us until XSLEEP high (camera module data sheet p.13, T4). The front board pulls
 * XSLEEP up, so it must be driven low before XSHUTDN rises. false: the sensor stays in reset, the probe finds no camera. */
static bool releaseReset(void)
{
	gpio_pin_configure(gpioXshutdown, XSHUTDOWN_PIN, GPIO_OUTPUT_LOW);
	if (!earclipCameraPowerOk()) {
		NRF_LOG_RAW_INFO("[camera] +2V8 not at 2.8 V: XSHUTDOWN stays low\n");
		return false;
	}
	gpio_pin_configure(gpioXsleep, XSLEEP_PIN, GPIO_OUTPUT_LOW);
	m_xsleep = false;
	k_msleep(XSHUTDOWN_LOW_MS);
	gpio_pin_set_raw(gpioXshutdown, XSHUTDOWN_PIN, 1);
	k_msleep(1);
	xsleep(true);
	k_msleep(1);
	return true;
}

static void hardwareReset(void)
{
	releaseReset();
}
#else
static void hardwareReset(void)
{
	gpio_pin_configure(gpioXsleep, XSLEEP_PIN, GPIO_OUTPUT_HIGH);
	m_xsleep = true;
	gpio_pin_configure(gpioXshutdown, XSHUTDOWN_PIN, GPIO_OUTPUT_LOW);
	k_msleep(XSHUTDOWN_LOW_MS);
	gpio_pin_set_raw(gpioXshutdown, XSHUTDOWN_PIN, 1);
	k_msleep(1);  // >= 200 us from reset release to XSLEEP / I2C (datasheet table 6.2)
}
#endif

static uint16_t readModel(void)
{
	uint8_t hi = 0, lo = 0;
	for (int i = 0; i < 5; i++) {
		if (!camRegRead(0x0000, &hi) && !camRegRead(0x0001, &lo)) {
			return (uint16_t)(hi << 8) | lo;
		}
		k_msleep(20);
	}
	return 0;
}

uint16_t cameraProbe(void)
{
	if (!device_is_ready(gpioXsleep) || !device_is_ready(gpioXshutdown)) {
		NRF_LOG_RAW_INFO("[camera] XSLEEP / XSHUTDOWN GPIO not ready\n");
	}
	mclk(true);
	k_msleep(5);
	hardwareReset();
	uint16_t model = readModel();
	mclk(false);
	gpio_pin_set_raw(gpioXshutdown, XSHUTDOWN_PIN, 0);  // in reset until the first picture (as the V3)
	m_state = model ? CAMERA_STATE_PRESENT : CAMERA_STATE_MISSING;
	NRF_LOG_RAW_INFO("[camera] %s model 0x%04x (XVCLK 160 MHz / %u, %s: XSHUTDOWN %s, XSLEEP P1_3)\n",
			 model ? "found" : "no camera:", model, CAM_MCLK_DIV, BOARD_NAME, XSHUTDOWN_PIN_NAME);
	return model;
}

static void aeLimitAfterInit(void);
static void applyPendingExposure(void);

void cameraInit(void)
{
	if (m_inited) {
		return;
	}
	camDvpPassive = true;
	m_buf = camBuffer(0);
	mclk(true);
	k_msleep(5);
	hardwareReset();
	m_model = readModel();
	if (m_model != 0x0360) {
		NRF_LOG_RAW_INFO("[camera] no HM0360 (model 0x%04x): camera not started\n", m_model);
		m_state = CAMERA_STATE_MISSING;
		m_model = 0;
		mclk(false);
		return;
	}
	m_state = CAMERA_STATE_PRESENT;
#ifdef CAM_SW_RESET
	// Build option for a setup without XSHUTDOWN wired (hub #300): software reset, write only.
	camRegWrite(0x0103, 0x00);
	k_msleep(50);
#endif
	const cam_run_t run = {CAM_W, CAM_CORE_DIV, CAM_PATTERN, 0, 1, 1};
	int err = camConfigure(&run);
	struct video_format fmt = {.pixelformat = VIDEO_PIX_FMT_GREY, .width = CAM_W, .height = CAM_H, .pitch = CAM_W};
	err = err ?: video_set_format(vdev, VIDEO_EP_OUT, &fmt);
	if (err || !m_buf) {
		NRF_LOG_RAW_INFO("[camera] init failed (%d, buffer %p)\n", err, (void *)m_buf);
		m_model = 0;
		mclk(false);
		return;
	}
	hookCpiIsr();
	m_inited = true;
	aeLimitAfterInit();
	NRF_LOG_RAW_INFO("[camera] HM0360 %ux%u, PCLK %u Hz, line %u ns, test pattern 0x%02x, AE ceiling %u lines\n",
			 CAM_W, CAM_H, CAM_PCLK_HZ, LINE_NS, CAM_PATTERN, AE_BOOT_LINES);
}

/* hub #307 step 0: are XSLEEP / XSHUTDOWN really wired? (test command 0xE5, before the first picture)
 * XSHUTDOWN low -> the sensor must not answer on I2C; XSLEEP high / low / high -> VSYNC (P0_6, read at the
 * pad through gpio0's input register) must run / stop / run again. Ends asleep with MCLK off, as after a picture. */
#define VSYNC_IN_REG (DT_REG_ADDR(DT_NODELABEL(gpio0)) + 0x50)  // DesignWare GPIO EXT_PORTA
#define VSYNC_IN_BIT BIT(6)

static uint32_t countVsync(uint32_t ms)
{
	uint32_t n = 0, last = sys_read32(VSYNC_IN_REG) & VSYNC_IN_BIT;
	int64_t end = k_uptime_get() + ms;
	while (k_uptime_get() < end) {
		uint32_t v = sys_read32(VSYNC_IN_REG) & VSYNC_IN_BIT;
		n += v && !last;
		last = v;
	}
	return n;
}

void cameraPinCheck(void)
{
	uint8_t v;
	mclk(true);
	k_msleep(5);
	hardwareReset();
	int okHigh = camRegRead(0x0000, &v);
	gpio_pin_set_raw(gpioXshutdown, XSHUTDOWN_PIN, 0);
	k_msleep(XSHUTDOWN_LOW_MS);
	int errLow = camRegRead(0x0000, &v);
	NRF_LOG_RAW_INFO("[pins] XSHUTDOWN high: I2C %d; low: I2C %d -> %s\n", okHigh, errLow,
			 !okHigh && errLow ? "OK (sensor held in reset)" : "NOT OK");
	cameraInit();  // pulses XSHUTDOWN again and loads the tables
	if (!m_inited) {
		NRF_LOG_RAW_INFO("[pins] camera did not start, XSLEEP not checked\n");
		return;
	}
	cameraSensorStream();
	uint32_t a = countVsync(300);
	xsleep(false);
	k_msleep(60);  // let the current frame end
	uint32_t b = countVsync(300);
	xsleep(true);
	uint32_t c = countVsync(300);
	xsleep(false);
	k_msleep(60);
	mclk(false);
	NRF_LOG_RAW_INFO("[pins] VSYNC edges in 300 ms: XSLEEP high %u, low %u, high again %u -> %s\n", a, b, c,
			 a && !b && c ? "OK" : (a ? "NOT OK" : "VSYNC not readable at the pad"));
}

uint8_t cameraState(void)
{
	return m_state;
}

uint16_t cameraModelId(void)
{
	return m_model;
}

const char *cameraModeName(void)
{
	return CAM_W == 640 ? "VGA" : "QVGA";
}

uint32_t cameraSlotCount(void)
{
	return 1;
}

void cameraSensorStream(void)
{
	if (!m_inited) {
		return;
	}
	mclk(true);
	k_busy_wait(XSLEEP_SETTLE_US);
	xsleep(true);
	k_busy_wait(XSLEEP_SETTLE_US);
	camRegWrite(REG_MODE_SELECT, 0x01);
	applyPendingExposure();
}

void cameraStartStream(void)
{
	cameraSensorStream();
	arm();
	NRF_LOG_RAW_INFO("%08d [cam] stream started\n", systemTimeGetMs());
}

void cameraReadyNextFrame(void)
{
	arm();
}

void cameraArmSlot(uint32_t slot, uint8_t skipFrames)
{
	ARG_UNUSED(slot);
	ARG_UNUSED(skipFrames);
	arm();
}

/* Frames taken / bad (wrong byte count), for long runs (hub #307 B4): read over J-Link, no reset needed. */
volatile uint32_t cameraFramesTaken, cameraFramesBad;

bool cameraGetFrame(camera_frame_t *frame)
{
	if (!m_done) {
		return false;
	}
	NRF_LOG_RAW_INFO("%08d [cam] frame %u: %u us, %u B%s, start from %s\n", systemTimeGetMs(), m_stats.frame,
			 m_stats.duration_us, m_stats.segment_bytes[0], m_stats.ok ? "" : ", BAD, dropped",
			 m_frameFromVsync ? "VSYNC" : "STOP - readout");
	frame->pixels = m_done->buffer;
	frame->stride = CAM_W;
	frame->width = CAM_W;
	frame->height = CAM_H;
	cameraFramesTaken++;
	cameraFramesBad += !m_stats.ok;
	return m_stats.ok;
}

bool cameraSlotFrame(uint32_t slot, camera_frame_t *frame)
{
	if (!m_done) {
		return false;
	}
	frame->pixels = m_done->buffer;
	frame->stride = CAM_W;
	frame->width = CAM_W;
	frame->height = CAM_H;
	return true;
}

/* ---- exposure (as fw_nrf5340/src/camera.c) ---- */

#define HM0360_AE_CTRL 0x2000
#define HM0360_AE_CTRL_AUTO 0x1F
#define HM0360_AE_CTRL_MANUAL 0x1E
#define HM0360_MAX_INTG_H 0x2029
#define HM0360_FS_60HZ_H 0x203C
#define COMMAND_UPDATE 0x0104

static volatile enum { CAMERA_AWAKE, CAMERA_FALLING_ASLEEP, CAMERA_ASLEEP } sleepState = CAMERA_AWAKE;
static bool exposureManual, exposurePending;
static camera_exposure_t exposureValues;
static uint16_t aeMaxIntg = AE_BOOT_LINES, aeFs = AE_BOOT_LINES;
static uint16_t aeMaxIntgSet, aeFsSet;

static bool sensorAwake(void)
{
	return m_inited && sleepState == CAMERA_AWAKE && m_mclk;
}

static void writeExposure(void)
{
	if (exposureManual) {
		camRegWrite(HM0360_AE_CTRL, HM0360_AE_CTRL_MANUAL);
		camRegWrite(0x0202, exposureValues.integration >> 8);
		camRegWrite(0x0203, exposureValues.integration & 0xFF);
		camRegWrite(0x0205, exposureValues.analog_gain);
		camRegWrite(0x020E, exposureValues.digital_gain >> 8);
		camRegWrite(0x020F, exposureValues.digital_gain & 0xFF);
	} else {
		camRegWrite(HM0360_AE_CTRL, HM0360_AE_CTRL_AUTO);
	}
	camRegWrite(COMMAND_UPDATE, 0x01);
	exposurePending = false;
}

bool cameraReadExposure(camera_exposure_t *e)
{
	if (!sensorAwake()) {
		return false;
	}
	camExposure(&e->integration, &e->analog_gain, &e->digital_gain);
	return true;
}

void cameraSetExposure(const camera_exposure_t *exposure)
{
	exposureManual = exposure != NULL;
	if (exposure) {
		exposureValues = *exposure;
	}
	exposurePending = true;
	if (sensorAwake()) {
		writeExposure();
	}
	NRF_LOG_RAW_INFO("%08d [cam] exposure %s: integration %u, analog gain 0x%02x, digital gain 0x%04x%s\n",
			 systemTimeGetMs(), exposureManual ? "manual" : "auto", exposureValues.integration,
			 exposureValues.analog_gain, exposureValues.digital_gain,
			 exposurePending ? " (after the next wake)" : "");
}

static void applyPendingExposure(void)
{
	if (exposurePending && sensorAwake()) {
		writeExposure();
	}
}

bool cameraExposureManual(void)
{
	return exposureManual;
}

void cameraReapplyExposure(void)
{
	if (exposureManual && sensorAwake()) {
		writeExposure();
	}
}

static void writeAeLimit(void)
{
	camRegWrite(HM0360_MAX_INTG_H, aeMaxIntg >> 8);
	camRegWrite(HM0360_MAX_INTG_H + 1, aeMaxIntg & 0xFF);
	camRegWrite(HM0360_FS_60HZ_H, aeFs >> 8);
	camRegWrite(HM0360_FS_60HZ_H + 1, aeFs & 0xFF);
	camRegWrite(COMMAND_UPDATE, 0x01);
	aeMaxIntgSet = aeMaxIntg;
	aeFsSet = aeFs;
	NRF_LOG_RAW_INFO("%08d [cam] AE ceiling written: max integration %u lines, flicker step %u lines\n",
			 systemTimeGetMs(), aeMaxIntg, aeFs);
}

void cameraSetAeLimit(uint16_t max_intg, uint16_t flicker_step)
{
	aeMaxIntg = max_intg == 0 ? AE_MAX_INTG_LIMIT : CLAMP(max_intg, 2, AE_MAX_INTG_LIMIT);
	aeFs = flicker_step == 0 ? MIN(AE_FS_POWER_UP, aeMaxIntg) : CLAMP(flicker_step, 1, aeMaxIntg);
	NRF_LOG_RAW_INFO("%08d [cam] AE ceiling: max integration %u lines, flicker step %u lines (asked %u / %u)%s\n",
			 systemTimeGetMs(), aeMaxIntg, aeFs, max_intg, flicker_step,
			 sensorAwake() ? "" : " (after the next picture)");
	cameraApplyAeLimit();
}

void cameraApplyAeLimit(void)
{
	if ((aeMaxIntg != aeMaxIntgSet || aeFs != aeFsSet) && sensorAwake()) {
		writeAeLimit();
	}
}

static void aeLimitAfterInit(void)
{
	writeAeLimit();  // the table wrote its own (VGA 512 lines = 15 ms here); the wanted one from the first picture
}

uint16_t cameraAeCeilingLines(void)
{
	return (m_state == CAMERA_STATE_PRESENT && !exposureManual) ? aeMaxIntg : 0;
}

uint16_t cameraLineUs(void)
{
	// R_STATUS (INTERFACES C2) has whole microseconds: VGA 30 (30.1), QVGA 33 (32.9)
	return m_state == CAMERA_STATE_PRESENT ? (uint16_t)((LINE_NS + 500) / 1000) : 0;
}

/* ---- S2 sleep / wake ---- */

static volatile uint64_t wakeAtUs;
static void mclkOff(struct k_timer *t)
{
	if (sleepState == CAMERA_FALLING_ASLEEP) {
		eventQueuePush(EVENT_CAMERA_ASLEEP);
	}
}
static K_TIMER_DEFINE(sleepTimer, mclkOff, NULL);

static void wakeSpin(struct k_timer *t)
{
	while (timesyncLocalUs() < wakeAtUs) {
	}
	xsleep(true);
}
static K_TIMER_DEFINE(wakeTimer, wakeSpin, NULL);

static void wakeMclk(struct k_timer *t)
{
	mclk(true);
	uint64_t now = timesyncLocalUs();
	uint64_t spin = wakeAtUs > now + WAKE_SPIN_US ? wakeAtUs - now - WAKE_SPIN_US : 0;
	k_timer_start(&wakeTimer, K_USEC(spin), K_NO_WAIT);
}
static K_TIMER_DEFINE(mclkTimer, wakeMclk, NULL);

void cameraWake(void)
{
	k_timer_stop(&sleepTimer);
	k_timer_stop(&mclkTimer);
	k_timer_stop(&wakeTimer);
	wakeAtUs = 0;
	mclk(true);
	k_busy_wait(XSLEEP_SETTLE_US);
	xsleep(true);
	sleepState = CAMERA_AWAKE;
	if (exposurePending) {
		k_busy_wait(XSLEEP_SETTLE_US);
		writeExposure();
	}
}

bool timesyncWakeAt(uint64_t local_us)
{
	uint64_t now = timesyncLocalUs();
	if (local_us < now + MCLK_LEAD_US + 500 || local_us > now + 400000000ull) {
		return false;
	}
	wakeAtUs = local_us;
	k_timer_start(&mclkTimer, K_USEC(local_us - MCLK_LEAD_US - now), K_NO_WAIT);
	return true;
}

void timesyncCancelWake(void)
{
	k_timer_stop(&mclkTimer);
	k_timer_stop(&wakeTimer);
}

bool cameraWakeAt(uint64_t local_us)
{
	if (sleepState != CAMERA_ASLEEP || !timesyncWakeAt(local_us)) {
		return false;
	}
	sleepState = CAMERA_AWAKE;
	return true;
}

bool cameraCancelWakeAt(void)
{
	if (wakeAtUs == 0 || sleepState != CAMERA_AWAKE || timesyncLocalUs() + CANCEL_MARGIN_US > wakeAtUs) {
		return false;
	}
	timesyncCancelWake();
	if (m_mclk) {
		mclk(false);
	}
	sleepState = CAMERA_ASLEEP;
	wakeAtUs = 0;
	return true;
}

void cameraSleepOnFrameBoundary(void)
{
	sleepState = CAMERA_FALLING_ASLEEP;
	wakeAtUs = 0;
	xsleep(false);
	// MCLK for the rest of this frame: up to a whole frame (min frame + integration + 1 lines, hub #300 R2) + 1 ms.
	uint32_t lines = FRAME_MIN_LINES + MAX(aeMaxIntgSet, exposureManual ? exposureValues.integration : 0) + 5;
	k_timer_start(&sleepTimer, K_USEC((uint64_t)lines * LINE_NS / 1000u + 1000u), K_NO_WAIT);
}

void cameraAsleep(void)
{
	if (sleepState != CAMERA_FALLING_ASLEEP) {
		return;
	}
	k_timer_stop(&sleepTimer);
	mclk(false);
	sleepState = CAMERA_ASLEEP;
}

bool cameraWaitAsleep(uint32_t *waited_us)
{
	uint64_t t0 = timesyncLocalUs();
	while (sleepState == CAMERA_FALLING_ASLEEP && k_timer_remaining_ticks(&sleepTimer) > 0) {
		k_msleep(1);
	}
	*waited_us = (uint32_t)(timesyncLocalUs() - t0);
	cameraAsleep();
	return false;  // never on a detected frame boundary here
}

bool cameraIsAsleep(void)
{
	return sleepState == CAMERA_ASLEEP;
}

/* 0xE0-0xE4 camera test runs (cam.c, main.c) before any picture: XSHUTDOWN released, XSLEEP high. */
void cameraReleaseForTest(void)
{
#ifdef BOARD_EARCLIP
	if (!releaseReset()) {
		return;
	}
#else
	gpio_pin_configure(gpioXsleep, XSLEEP_PIN, GPIO_OUTPUT_HIGH);
	gpio_pin_configure(gpioXshutdown, XSHUTDOWN_PIN, GPIO_OUTPUT_HIGH);
#endif
	camDvpPassive = false;
}
