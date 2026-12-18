/*
 * fw_nrf5340's timesync.h on the SK-B1 (hub #307). Local clock = the Cortex-M SysTick 64-bit cycle counter
 * (160 MHz CPU clock), in microseconds. It stops in deep sleep, which this firmware does not use yet. The wake
 * timers are in camera_alif.c.
 *
 * Bridge time (INTERFACES D3, hub #307 E5): the Alif controller (ROM, plain HCI) gives no connection-event
 * anchor times, so plan E's 0xB5 is not taken. Instead the bridge sends 0xBE <anchor> once a second as its
 * first packet of the connection event at that anchor; ble.c stamps its arrival (where R_TIME's receive time
 * is taken). Each one is a sample of local - bridge + L (L: air -> controlWrite(), constant, D3_RX_LATENCY_US).
 * A straight line through the last D3_WINDOW_US of samples, without the late ones (retransmitted: whole
 * connection intervals late), converts between the two clocks; then 0xB8 2, 0xB7 <T>, the frame header's
 * common-clock flag and R_STATUS "synced" work as with plan E. Without the bridge: INTERFACES D2 (0xBB).
 */
#include <math.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/sys_io.h>

#include "nrf_log.h"
#include "timers.h"
#include "timesync.h"
#include "ble.h"

extern uint64_t cameraFrameStartUs(void);  // camera_alif.c

#ifndef D3_RX_LATENCY_US
#define D3_RX_LATENCY_US 0  // L; not measured yet (INTERFACES D3 step 2: 0 for now)
#endif
#define D3_SAMPLES 32
#define D3_WINDOW_US 30000000ull  // fit over the last 30 s of 0xBE (one a second)
#define D3_MIN_SAMPLES 4
#define D3_LATE_US 3000           // more than this above the lowest residual: late (retransmitted), dropped
#define D3_JUMP_US 50000          // samples this far off the fit ...
#define D3_JUMP_IN_ROW 3          // ... this many in a row: the bridge restarted (its clock starts at 0)

static uint8_t m_generation;
static bool m_b5Logged;

typedef struct {
	uint64_t local;  // local time the 0xBE arrived, minus L
	int64_t off;     // that minus the anchor (local - bridge)
} d3_sample_t;

typedef struct {
	bool valid;
	uint64_t ref_local;  // fit: off(local) = off0 + slope * (local - ref_local)
	double off0, slope;
	uint8_t kept, total;
	double sd;
} d3_fit_t;

static struct k_spinlock m_lock;
static d3_sample_t m_samples[D3_SAMPLES];
static uint8_t m_count, m_next;
static d3_fit_t m_fit;
static uint32_t m_anchors;
static uint8_t m_farInRow;

static double fitOff(const d3_fit_t *f, uint64_t local)
{
	return f->off0 + f->slope * (double)(int64_t)(local - f->ref_local);
}

/* Least squares over the samples in the window (pass 1), then again without the late ones (pass 2). */
static bool refit(d3_fit_t *f)
{
	uint64_t newest = m_samples[(m_next + D3_SAMPLES - 1) % D3_SAMPLES].local;
	int64_t ref_off = m_samples[(m_next + D3_SAMPLES - 1) % D3_SAMPLES].off;
	double t[D3_SAMPLES], y[D3_SAMPLES];
	uint8_t n = 0;
	for (uint8_t k = 0; k < m_count; k++) {
		const d3_sample_t *p = &m_samples[(m_next + D3_SAMPLES - 1 - k) % D3_SAMPLES];
		if (newest - p->local > D3_WINDOW_US) {
			break;
		}
		t[n] = (double)(int64_t)(p->local - newest);
		y[n] = (double)(p->off - ref_off);
		n++;
	}
	if (n < D3_MIN_SAMPLES) {
		return false;
	}
	bool keep[D3_SAMPLES];
	for (uint8_t k = 0; k < n; k++) {
		keep[k] = true;
	}
	double a = 0, b = 0;
	for (int pass = 0; pass < 2; pass++) {
		double st = 0, sy = 0, stt = 0, sty = 0;
		uint8_t m = 0;
		for (uint8_t k = 0; k < n; k++) {
			if (keep[k]) {
				st += t[k], sy += y[k], stt += t[k] * t[k], sty += t[k] * y[k], m++;
			}
		}
		double den = m * stt - st * st;
		b = den > 0 ? (m * sty - st * sy) / den : 0;
		a = (sy - b * st) / m;
		double lo = 1e30;
		for (uint8_t k = 0; k < n; k++) {
			lo = MIN(lo, y[k] - (a + b * t[k]));
		}
		uint8_t kept = 0;
		double ss = 0;
		for (uint8_t k = 0; k < n; k++) {
			double r = y[k] - (a + b * t[k]);
			keep[k] = pass == 0 ? r < lo + D3_LATE_US : keep[k];
			if (keep[k]) {
				kept++, ss += r * r;
			}
		}
		f->kept = kept;
		f->sd = kept ? sqrt(ss / kept) : 0;
	}
	if (f->kept < D3_MIN_SAMPLES) {
		return false;
	}
	f->valid = true;
	f->ref_local = newest;
	f->off0 = (double)ref_off + a;
	f->slope = b;
	f->total = n;
	return true;
}

/* BT RX thread (ble.c controlWrite), for each 0xBE. */
static void anchorSample(uint64_t anchor_us, uint64_t rx_us)
{
	uint64_t local = rx_us - D3_RX_LATENCY_US;
	int64_t off = (int64_t)(local - anchor_us);
	k_spinlock_key_t key = k_spin_lock(&m_lock);
	bool far = m_fit.valid && fabs((double)off - fitOff(&m_fit, local)) > D3_JUMP_US;
	bool jump = false;
	if (far && ++m_farInRow < D3_JUMP_IN_ROW) {
		k_spin_unlock(&m_lock, key);
		return;  // one 0xBE held up (retransmissions) is not a bridge restart: dropped
	}
	if (far) {
		jump = true;
		m_count = 0;  // earlier samples are on the old bridge clock
		m_generation++;
	}
	m_farInRow = 0;
	m_samples[m_next] = (d3_sample_t){.local = local, .off = off};
	m_next = (m_next + 1) % D3_SAMPLES;
	m_count = MIN(m_count + 1, D3_SAMPLES);
	d3_fit_t f = m_fit;
	bool fitted = refit(&f);
	if (fitted) {
		m_fit = f;
	} else if (jump) {
		m_fit.valid = false;
	}
	uint32_t n = ++m_anchors;
	k_spin_unlock(&m_lock, key);
	if (jump) {
		NRF_LOG_RAW_INFO("%08d [sync] 0xBE: bridge clock jumped (bridge restarted?): clock generation %u\n",
				 systemTimeGetMs(), m_generation);
	}
	if (fitted && (n <= D3_MIN_SAMPLES || n % 30 == 0)) {
		NRF_LOG_RAW_INFO("%08d [sync] 0xBE %u: %u of %u samples kept, drift %d ppm, residual sd %u us\n",
				 systemTimeGetMs(), n, f.kept, f.total, (int32_t)(f.slope * 1e6), (uint32_t)f.sd);
	}
}

void timesyncBleReady(void)
{
	bleSetAnchorHandler(anchorSample);
}

#ifdef LOCAL_CLOCK_LPRTC
#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/init.h>
/* LPRTC0 counter (CCVR), 32.768 kHz, extended to 64 bits. */
#define LPRTC0_CCVR 0x42000000u
static struct k_spinlock m_rtcLock;
static uint32_t m_rtcLast, m_rtcHigh;

static int lprtcStart(void)
{
	const struct device *rtc = DEVICE_DT_GET(DT_NODELABEL(rtc0));
	int err = device_is_ready(rtc) ? counter_start(rtc) : -ENODEV;
	printk("[sync] LPRTC0 as the local clock: start %d\n", err);
	return 0;
}
SYS_INIT(lprtcStart, APPLICATION, 0);

uint64_t timesyncLocalUs(void)
{
	k_spinlock_key_t key = k_spin_lock(&m_rtcLock);
	uint32_t raw = sys_read32(LPRTC0_CCVR);
	if (raw < m_rtcLast) {
		m_rtcHigh++;
	}
	m_rtcLast = raw;
	uint64_t ticks = ((uint64_t)m_rtcHigh << 32) | raw;
	k_spin_unlock(&m_rtcLock, key);
	return ticks * 15625u / 512u;
}
#else
uint64_t timesyncLocalUs(void)
{
	return k_cyc_to_us_floor64(k_cycle_get_64());
}
#endif

bool timesyncHasReference(void)
{
	return m_fit.valid;  // kept over a disconnect, as on the nRF (the board's clock keeps running)
}

void timesyncDisconnected(void)
{
}

uint8_t timesyncGeneration(void)
{
	return m_generation;
}

void timesyncSetGeneration(uint8_t generation)
{
	m_generation = generation;
}

void timesyncBumpGeneration(void)
{
	m_generation++;
}

bool timesyncBridgeToLocal(uint64_t bridge_us, uint64_t *local_us)
{
	k_spinlock_key_t key = k_spin_lock(&m_lock);
	d3_fit_t f = m_fit;
	k_spin_unlock(&m_lock, key);
	if (!f.valid) {
		return false;
	}
	uint64_t l = bridge_us + (int64_t)fitOff(&f, f.ref_local);
	l = bridge_us + (int64_t)fitOff(&f, l);  // off depends (by the drift) on the local time itself
	*local_us = bridge_us + (int64_t)fitOff(&f, l);
	return true;
}

bool timesyncLocalToBridge(uint64_t local_us, uint64_t *bridge_us)
{
	k_spinlock_key_t key = k_spin_lock(&m_lock);
	d3_fit_t f = m_fit;
	k_spin_unlock(&m_lock, key);
	if (!f.valid) {
		return false;
	}
	*bridge_us = local_us - (int64_t)fitOff(&f, local_us);
	return true;
}

uint64_t timesyncLastFvldUs(void)
{
	return cameraFrameStartUs();
}

bool timesyncCommand(const ble_command_t *cmd, uint64_t *local_us)
{
	const uint8_t *d = cmd->data;
	if (d[0] == TIMESYNC_CMD_SNAPSHOT_AT && cmd->len >= 19) {
		// [0xB7][anchor u64][counter u16][T u64]: plan E's anchor is not used here, T through the 0xBE fit.
		uint64_t t_bridge = sys_get_le64(&d[11]);
		if (!timesyncBridgeToLocal(t_bridge, local_us)) {
			NRF_LOG_RAW_INFO("%08d [sync] 0xB7: no 0xBE fit yet, picture now\n", systemTimeGetMs());
			return false;
		}
		NRF_LOG_RAW_INFO("%08d [sync] picture at bridge %u ms = local %u ms (now %u ms)\n", systemTimeGetMs(),
				 (uint32_t)(t_bridge / 1000), (uint32_t)(*local_us / 1000),
				 (uint32_t)(timesyncLocalUs() / 1000));
		return true;
	}
	if (!m_b5Logged) {
		// The bridge sends 0xB5 (plan E) every 5 s: the Alif board uses 0xBE (INTERFACES D3) instead.
		NRF_LOG_RAW_INFO("%08d [sync] 0x%02x ignored on the Alif board (bridge time from 0xBE)\n",
				 systemTimeGetMs(), d[0]);
		m_b5Logged = true;
	}
	return false;
}
