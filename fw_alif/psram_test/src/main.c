/*
 * PSRAM pin check for the earclip core board (hub #307): APS6404L on OSPI0's C pins, no RXDS.
 *
 * Steps (one boot, results on RTT and in `psramResult` for J-Link):
 *   G1  reset (0x66 0x99) and read ID (0x9F), single line, 10 MHz: KGD must be 0x5D
 *   G2  single-line write / read (0x02 / 0x03), 10 MHz, small blocks, several patterns
 *   G3  quad write / read (0x38 / 0xEB, 6 wait cycles), RXDS off (SPI_CTRLR0.SPI_RXDS_EN = 0):
 *       per clock: sweep the controller's RX sample delay on a 4 KB block, pick the middle of the passing
 *       range, data-line patterns, then the whole 8 MB written and read back (2 passes at 10 MHz,
 *       1 pass at each higher clock)
 *   G4  P2_3 drives the camera clock (LP-CAM XVCLK, 160 MHz / 7 = 22.86 MHz) and G3 runs again
 *
 * CE# low time (tCEM, 8 us): every burst is sized so its clocks fit in BURST_BUDGET_NS (6.5 us) and the
 * whole burst sits in the TX FIFO before the controller starts (TXFTLR.TXFTHR), so CE# never waits on
 * software. Bursts are powers of two and aligned, so none crosses a 1 KB page.
 *
 * Register-level DesignWare SSI (OSPI0 @ 0x83000000) on purpose: Alif's HAL always sets SPI_RXDS_EN.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control.h>
#include <string.h>
#include <cmsis_core.h>

#define OSPI 0x83000000u
#define AES 0x83001000u
#define R_CTRLR0 0x00
#define R_CTRLR1 0x04
#define R_ENR 0x08
#define R_SER 0x10
#define R_BAUDR 0x14
#define R_TXFTLR 0x18
#define R_RXFTLR 0x1c
#define R_TXFLR 0x20
#define R_RXFLR 0x24
#define R_SR 0x28
#define R_IMR 0x2c
#define R_DR 0x60
#define R_RX_SAMPLE_DLY 0xf0
#define R_SPI_CTRLR0 0xf4
#define R_DDR_DRIVE_EDGE 0xf8
#define AES_CTRL 0x00
#define AES_INTR_MASK 0x08
#define AES_BAUD2_DELAY BIT(30)

#define SR_BUSY BIT(0)
#define SR_TFE BIT(2)
#define SR_RFNE BIT(3)

#define CTRLR0_IS_MST BIT(31)
#define CTRLR0_SPI_FRF(x) ((uint32_t)(x) << 22) /* 0 standard, 2 quad */
#define CTRLR0_TMOD(x) ((uint32_t)(x) << 10)    /* 1 TX only, 2 RX only, 3 EEPROM read */
#define CTRLR0_DFS8 7u
#define TMOD_TX 1
#define TMOD_RX 2
#define TMOD_EEPROM 3
/* SPI_CTRLR0 (enhanced modes) */
#define SPI_TRANS_TYPE(x) ((uint32_t)(x) << 0) /* 1: instruction 1 line, address in FRF; 2: both in FRF */
#define SPI_ADDR_L(x) ((uint32_t)(x) << 2)     /* in 4-bit units: 6 = 24 bits */
#define SPI_INST_L(x) ((uint32_t)(x) << 8)     /* 2 = 8 bits */
#define SPI_WAIT(x) ((uint32_t)(x) << 11)
#define SPI_RXDS_EN BIT(18)

#define PSRAM_SIZE (8u * 1024u * 1024u)
#define BURST_BUDGET_NS 6500u
#define TIMEOUT_CYC 1600000u /* 10 ms at 160 MHz */
#define MAX_LOGGED 8
#define CORE_HZ 160000000u /* M55-HE */

#define HE_CAMERA_PIXCLK 0x43007020u /* M55HE_CFG: bit 0 enable, [24:16] divider (fw_alif cam.c) */
#define GPIO2_EXT_PORTA 0x49002050u

#define PINS DT_NODELABEL(psram_pins)
PINCTRL_DT_DEFINE(PINS);
PINCTRL_DT_DEFINE(DT_NODELABEL(cam_mclk_pins));

/* ---- results, readable with J-Link (nm: psramResult) ---- */
struct freqResult {
	uint32_t hz, div, burstR, burstW;
	uint32_t sweepPass;   /* bit i set: delay setting i passed (i = 2 * RSD + SE) */
	uint32_t sweepN;      /* settings tried */
	int32_t chosen;       /* chosen setting, -1 none */
	uint32_t lineErrs;    /* data-line pattern errors */
	uint32_t fullPasses, fullErrs, fullBitMask;
	uint32_t maxReadNs, maxWriteNs; /* longest burst, first FIFO write to not busy (>= CE# low) */
};
struct result {
	uint32_t magic;
	uint32_t ospiHz;
	uint32_t rxShift;
	uint8_t id[8];
	uint32_t g1ok;
	uint32_t g2Errs, g2BitMask;
	struct freqResult g3[5], g4[5];
	uint32_t g4ClockHighs; /* of 1000 reads of P2_3 */
	uint32_t timeouts;
	uint32_t done;
};
struct result psramResult;

static uint32_t m_errs, m_bitMask, m_logged;

static inline void wr(uint32_t off, uint32_t v)
{
	sys_write32(v, OSPI + off);
}
static inline uint32_t rd(uint32_t off)
{
	return sys_read32(OSPI + off);
}

static inline uint32_t cyc(void)
{
	return DWT->CYCCNT;
}

static uint32_t cycToNs(uint32_t c)
{
	return (uint32_t)((uint64_t)c * 1000000000ull / CORE_HZ);
}

static bool waitIdle(void)
{
	uint32_t t0 = cyc();
	while ((rd(R_SR) & (SR_BUSY | SR_TFE)) != SR_TFE) {
		if (cyc() - t0 > TIMEOUT_CYC) {
			psramResult.timeouts++;
			return false;
		}
	}
	return true;
}

/* mode: standard or quad, TMOD, SPI_CTRLR0, frames to receive, FIFO entries before the transfer starts */
static void setMode(uint32_t frf, uint32_t tmod, uint32_t spiCtrl, uint32_t rxFrames, uint32_t startLevel)
{
	wr(R_ENR, 0);
	wr(R_CTRLR0, CTRLR0_IS_MST | CTRLR0_SPI_FRF(frf) | CTRLR0_TMOD(tmod) | CTRLR0_DFS8);
	wr(R_CTRLR1, rxFrames ? rxFrames - 1 : 0);
	wr(R_SPI_CTRLR0, spiCtrl); /* SPI_RXDS_EN stays 0 */
	wr(R_TXFTLR, (startLevel - 1) << 16);
	wr(R_RXFTLR, 0);
	wr(R_ENR, 1);
	wr(R_SER, 1); /* SS0 */
}

static uint8_t rxByte(void)
{
	return (uint8_t)(rd(R_DR) >> psramResult.rxShift);
}

/* Receive n bytes after the TX entries already queued; returns false on timeout. */
static bool rxBytes(uint8_t *buf, uint32_t n)
{
	uint32_t t0 = cyc(), got = 0;
	while (got < n) {
		if (rd(R_SR) & SR_RFNE) {
			buf[got++] = rxByte();
		} else if (cyc() - t0 > TIMEOUT_CYC) {
			psramResult.timeouts++;
			return false;
		}
	}
	return waitIdle();
}

static void setClock(uint32_t div, uint32_t rxDelay)
{
	wr(R_ENR, 0);
	wr(R_BAUDR, div);
	wr(R_RX_SAMPLE_DLY, rxDelay);
	wr(R_DDR_DRIVE_EDGE, 0);
	uint32_t m = sys_read32(AES + AES_INTR_MASK);
	sys_write32(div == 2 ? (m | AES_BAUD2_DELAY) : (m & ~AES_BAUD2_DELAY), AES + AES_INTR_MASK);
	wr(R_ENR, 1);
}

/* ---- single line (standard SPI) ---- */

static void cmd1(uint8_t c)
{
	setMode(0, TMOD_TX, 0, 0, 1);
	wr(R_DR, c);
	waitIdle();
}

/* 0x9F / 0x03: command + 24-bit address in the TX FIFO, then n bytes in (EEPROM read mode) */
static bool readSingle(uint8_t op, uint32_t addr, uint8_t *buf, uint32_t n)
{
	setMode(0, TMOD_EEPROM, 0, n, 4);
	wr(R_DR, op);
	wr(R_DR, (addr >> 16) & 0xff);
	wr(R_DR, (addr >> 8) & 0xff);
	wr(R_DR, addr & 0xff);
	return rxBytes(buf, n);
}

static bool writeSingle(uint32_t addr, const uint8_t *buf, uint32_t n)
{
	setMode(0, TMOD_TX, 0, 0, 4 + n);
	wr(R_DR, 0x02);
	wr(R_DR, (addr >> 16) & 0xff);
	wr(R_DR, (addr >> 8) & 0xff);
	wr(R_DR, addr & 0xff);
	for (uint32_t i = 0; i < n; i++) {
		wr(R_DR, buf[i]);
	}
	return waitIdle();
}

/* ---- quad: 0x38 write (1-4-4), 0xEB read (1-4-4, 6 wait cycles); mode set once per phase ---- */

static void quadWriteMode(uint32_t n)
{
	setMode(2, TMOD_TX, SPI_TRANS_TYPE(1) | SPI_ADDR_L(6) | SPI_INST_L(2) | SPI_WAIT(0), 0, 2 + n);
}

static void quadReadMode(uint32_t n)
{
	setMode(2, TMOD_RX, SPI_TRANS_TYPE(1) | SPI_ADDR_L(6) | SPI_INST_L(2) | SPI_WAIT(6), n, 2);
}

static uint32_t m_maxR, m_maxW;

static bool quadWrite(uint32_t addr, const uint8_t *buf, uint32_t n)
{
	uint32_t t0 = cyc();
	wr(R_DR, 0x38);
	wr(R_DR, addr);
	for (uint32_t i = 0; i < n; i++) {
		wr(R_DR, buf[i]);
	}
	bool ok = waitIdle();
	uint32_t t = cyc() - t0;
	m_maxW = MAX(m_maxW, t);
	return ok;
}

static bool quadRead(uint32_t addr, uint8_t *buf, uint32_t n)
{
	uint32_t t0 = cyc();
	wr(R_DR, 0xEB);
	wr(R_DR, addr);
	bool ok = rxBytes(buf, n);
	uint32_t t = cyc() - t0;
	m_maxR = MAX(m_maxR, t);
	return ok;
}

/* ---- patterns and checking ---- */

static inline uint8_t hashByte(uint32_t addr, uint32_t seed)
{
	uint32_t x = (addr >> 2) ^ seed;
	x *= 0x9E3779B1u;
	x ^= x >> 15;
	x *= 0x85EBCA77u;
	x ^= x >> 13;
	return (uint8_t)(x >> ((addr & 3) * 8));
}

static void check(const char *what, uint32_t addr, const uint8_t *exp, const uint8_t *got, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (exp[i] != got[i]) {
			m_errs++;
			m_bitMask |= exp[i] ^ got[i];
			if (m_logged < MAX_LOGGED) {
				m_logged++;
				printk("  %s: 0x%06x expected %02x got %02x\n", what, addr + i, exp[i], got[i]);
			}
		}
	}
}

static void resetCounts(void)
{
	m_errs = 0;
	m_bitMask = 0;
	m_logged = 0;
}

/* Largest power of two n (4..128) with fixed + perByte * n clocks inside the budget at this clock. */
static uint32_t burstFor(uint32_t hz, uint32_t fixedClk, uint32_t clkPerByte)
{
	uint32_t budget = (uint32_t)((uint64_t)hz * BURST_BUDGET_NS / 1000000000ull);
	uint32_t n = 128;
	while (n > 4 && fixedClk + clkPerByte * n > budget) {
		n >>= 1;
	}
	return n;
}

static uint8_t m_buf[1024], m_exp[1024];

/* write + read back `len` bytes at addr with the given generator, single line */
static void singleBlock(const char *name, uint32_t addr, uint32_t len, uint8_t (*gen)(uint32_t), uint32_t n)
{
	for (uint32_t off = 0; off < len; off += n) {
		for (uint32_t i = 0; i < n; i++) {
			m_exp[i] = gen(addr + off + i);
		}
		writeSingle(addr + off, m_exp, n);
	}
	for (uint32_t off = 0; off < len; off += n) {
		for (uint32_t i = 0; i < n; i++) {
			m_exp[i] = gen(addr + off + i);
		}
		readSingle(0x03, addr + off, m_buf, n);
		check(name, addr + off, m_exp, m_buf, n);
	}
}

static uint32_t m_seed;
static uint8_t genHash(uint32_t a)
{
	return hashByte(a, m_seed);
}
static uint8_t m_fixed[16];
static uint32_t m_fixedN;
static uint8_t genFixed(uint32_t a)
{
	return m_fixed[a % m_fixedN];
}

/* quad: write then read back `len` bytes at addr (burst sizes bw / br) */
static void quadBlock(const char *name, uint32_t addr, uint32_t len, uint8_t (*gen)(uint32_t), uint32_t bw,
		      uint32_t br, bool doWrite)
{
	if (doWrite) {
		quadWriteMode(bw);
		for (uint32_t off = 0; off < len; off += bw) {
			for (uint32_t i = 0; i < bw; i++) {
				m_exp[i] = gen(addr + off + i);
			}
			quadWrite(addr + off, m_exp, bw);
		}
	}
	quadReadMode(br);
	for (uint32_t off = 0; off < len; off += br) {
		for (uint32_t i = 0; i < br; i++) {
			m_exp[i] = gen(addr + off + i);
		}
		quadRead(addr + off, m_buf, br);
		check(name, addr + off, m_exp, m_buf, br);
	}
}

/* whole chip: write everything, then read everything */
static void fullChip(uint32_t seed, uint32_t bw, uint32_t br)
{
	m_seed = seed;
	quadWriteMode(bw);
	for (uint32_t a = 0; a < PSRAM_SIZE; a += bw) {
		for (uint32_t i = 0; i < bw; i++) {
			m_exp[i] = hashByte(a + i, seed);
		}
		quadWrite(a, m_exp, bw);
	}
	quadReadMode(br);
	for (uint32_t a = 0; a < PSRAM_SIZE; a += br) {
		quadRead(a, m_buf, br);
		for (uint32_t i = 0; i < br; i++) {
			m_exp[i] = hashByte(a + i, seed);
		}
		check("full", a, m_exp, m_buf, br);
	}
}

/* ---- steps ---- */

static void g1(void)
{
	printk("\n[G1] reset + read ID, single line, %u Hz\n", psramResult.ospiHz / 16);
	setClock(16, 0);
	/* in case the chip was left in QPI mode: reset enable / reset with the instruction on 4 lines */
	for (int i = 0; i < 2; i++) {
		setMode(2, TMOD_TX, SPI_TRANS_TYPE(2) | SPI_INST_L(2), 0, 1);
		wr(R_DR, i ? 0x99 : 0x66);
		waitIdle();
	}
	k_busy_wait(100);
	cmd1(0x66);
	cmd1(0x99);
	k_busy_wait(200);

	/* raw words first: Alif's HAL notes 8-bit frames arriving in bits 15:8 in some modes */
	setMode(0, TMOD_EEPROM, 0, 8, 4);
	wr(R_DR, 0x9F);
	wr(R_DR, 0);
	wr(R_DR, 0);
	wr(R_DR, 0);
	uint32_t raw[8] = {0}, got = 0, t0 = cyc();
	while (got < 8 && cyc() - t0 < TIMEOUT_CYC) {
		if (rd(R_SR) & SR_RFNE) {
			raw[got++] = rd(R_DR);
		}
	}
	waitIdle();
	printk("  raw DR: %08x %08x %08x %08x %08x %08x %08x %08x (%u words)\n", raw[0], raw[1], raw[2], raw[3],
	       raw[4], raw[5], raw[6], raw[7], got);
	psramResult.rxShift = ((raw[0] & 0xff) == 0x0d || (raw[1] & 0xff) == 0x5d) ? 0 : 8;
	for (int i = 0; i < 8; i++) {
		psramResult.id[i] = (uint8_t)(raw[i] >> psramResult.rxShift);
	}
	psramResult.g1ok = psramResult.id[0] == 0x0d && psramResult.id[1] == 0x5d;
	printk("  ID: MF %02x KGD %02x EID %02x %02x %02x %02x %02x %02x (byte at bit %u) -> %s\n",
	       psramResult.id[0], psramResult.id[1], psramResult.id[2], psramResult.id[3], psramResult.id[4],
	       psramResult.id[5], psramResult.id[6], psramResult.id[7], psramResult.rxShift,
	       psramResult.g1ok ? "PASS (KGD 0x5D)" : "FAIL (expected MF 0x0D, KGD 0x5D)");
}

static void g2(void)
{
	uint32_t hz = psramResult.ospiHz / 16;
	uint32_t n = burstFor(hz, 32, 8);
	printk("\n[G2] single-line write 0x02 / read 0x03, %u Hz, %u B per burst (%u clocks, %u ns)\n", hz, n,
	       32 + 8 * n, (uint32_t)((32 + 8 * n) * 1000000000ull / hz));
	setClock(16, 0);
	resetCounts();
	static const uint8_t fixed[][4] = {{0x00, 0x00, 0x00, 0x00}, {0xff, 0xff, 0xff, 0xff},
					   {0x55, 0xaa, 0x55, 0xaa}, {0x01, 0x02, 0x04, 0x08},
					   {0x10, 0x20, 0x40, 0x80}, {0xfe, 0xfd, 0xfb, 0xf7}};
	static const uint32_t addrs[] = {0x000000, 0x2aa400, 0x7ff000};
	for (unsigned a = 0; a < ARRAY_SIZE(addrs); a++) {
		for (unsigned p = 0; p < ARRAY_SIZE(fixed); p++) {
			memcpy(m_fixed, fixed[p], 4);
			m_fixedN = 4;
			singleBlock("single", addrs[a], 256, genFixed, n);
		}
		m_seed = 0x1234 + a;
		singleBlock("single", addrs[a], 4096, genHash, n);
	}
	psramResult.g2Errs = m_errs;
	psramResult.g2BitMask = m_bitMask;
	printk("  %u errors (bits %02x) -> %s\n", m_errs, m_bitMask, m_errs ? "FAIL" : "PASS");
}

static const uint32_t divs[] = {16, 8, 6, 4, 2};

static void g3(struct freqResult *res, const char *tag)
{
	printk("\n[%s] quad 0x38 / 0xEB, RXDS off\n", tag);
	for (unsigned f = 0; f < ARRAY_SIZE(divs); f++) {
		struct freqResult *r = &res[f];
		uint32_t div = divs[f], hz = psramResult.ospiHz / div;
		uint32_t bw = burstFor(hz, 8 + 6, 2), br = burstFor(hz, 8 + 6 + 6, 2);
		memset(r, 0, sizeof(*r));
		r->hz = hz;
		r->div = div;
		r->burstW = bw;
		r->burstR = br;
		r->chosen = -1;
		printk(" %u Hz (OSPI clock / %u): write %u B (%u clocks), read %u B (%u clocks) per burst\n", hz, div,
		       bw, 14 + 2 * bw, br, 20 + 2 * br);

		/* write a 4 KB block once (writes don't use the sample delay), then read it at each delay */
		setClock(div, 0);
		m_seed = 0xa5a50000u + f;
		resetCounts();
		m_logged = MAX_LOGGED; /* quiet during the sweep */
		quadBlock("sweep", 0x100000, 4096, genHash, bw, br, true);
		uint32_t nset = MIN(2 * (div + 3), 32u);
		r->sweepN = nset;
		printk("  sample delay (2*RSD+SE) 0..%u:", nset - 1);
		for (uint32_t s = 0; s < nset; s++) {
			setClock(div, (s >> 1) | ((s & 1) << 16));
			resetCounts();
			m_logged = MAX_LOGGED;
			quadBlock("sweep", 0x100000, 4096, genHash, bw, br, false);
			if (m_errs == 0) {
				r->sweepPass |= BIT(s);
			}
			printk(" %s", m_errs == 0 ? "ok" : "x");
		}
		printk("\n");
		/* middle of the longest passing run */
		int bestStart = -1, bestLen = 0;
		for (int s = 0; s < (int)nset;) {
			if (!(r->sweepPass & BIT(s))) {
				s++;
				continue;
			}
			int e = s;
			while (e < (int)nset && (r->sweepPass & BIT(e))) {
				e++;
			}
			if (e - s > bestLen) {
				bestLen = e - s;
				bestStart = s;
			}
			s = e;
		}
		if (bestStart < 0) {
			printk("  no sample delay works at %u Hz\n", hz);
			continue;
		}
		r->chosen = bestStart + (bestLen - 1) / 2;
		uint32_t dly = (r->chosen >> 1) | ((r->chosen & 1) << 16);
		setClock(div, dly);
		printk("  using RSD %u SE %u (passing run %d..%d)\n", r->chosen >> 1, r->chosen & 1, bestStart,
		       bestStart + bestLen - 1);

		/* data lines: in quad mode each nibble is SIO3..SIO0, so 0x11 / 0x22 / 0x44 / 0x88 isolate a line */
		static const uint8_t lines[][4] = {{0x11, 0x11, 0x11, 0x11}, {0x22, 0x22, 0x22, 0x22},
						   {0x44, 0x44, 0x44, 0x44}, {0x88, 0x88, 0x88, 0x88},
						   {0xee, 0xdd, 0xbb, 0x77}, {0x00, 0xff, 0x00, 0xff},
						   {0x5a, 0xa5, 0x0f, 0xf0}};
		resetCounts();
		for (unsigned p = 0; p < ARRAY_SIZE(lines); p++) {
			memcpy(m_fixed, lines[p], 4);
			m_fixedN = 4;
			quadBlock("lines", 0x200000 + p * 1024, 1024, genFixed, bw, br, true);
		}
		r->lineErrs = m_errs;
		printk("  data-line patterns: %u errors (bits %02x)\n", m_errs, m_bitMask);

		/* whole chip */
		uint32_t passes = div == 16 ? 2 : 1;
		resetCounts();
		m_maxR = m_maxW = 0;
		for (uint32_t p = 0; p < passes; p++) {
			uint32_t e0 = m_errs, t0 = k_uptime_get_32();
			fullChip(p ? ~(0x5eed0000u + f) : (0x5eed0000u + f), bw, br);
			r->fullPasses++;
			printk("  8 MB pass %u: %u errors, %u ms\n", p + 1, m_errs - e0, k_uptime_get_32() - t0);
		}
		r->fullErrs = m_errs;
		r->fullBitMask = m_bitMask;
		r->maxReadNs = cycToNs(m_maxR);
		r->maxWriteNs = cycToNs(m_maxW);
		printk("  -> %s at %u Hz: %u errors over %u x 8 MB (bits %02x); longest burst incl. software read %u ns,"
		       " write %u ns; CE# low by clock count read %u ns, write %u ns\n",
		       (r->fullErrs == 0 && r->lineErrs == 0) ? "PASS" : "FAIL", hz, r->fullErrs, r->fullPasses,
		       r->fullBitMask, r->maxReadNs, r->maxWriteNs,
		       (uint32_t)((20 + 2 * br) * 1000000000ull / hz), (uint32_t)((14 + 2 * bw) * 1000000000ull / hz));
	}
}

static void summary(void)
{
	printk("\n==== PSRAM summary (OSPI clock %u Hz, RXDS off) ====\n", psramResult.ospiHz);
	printk("G1 ID MF %02x KGD %02x: %s\n", psramResult.id[0], psramResult.id[1],
	       psramResult.g1ok ? "PASS" : "FAIL");
	printk("G2 single line: %u errors: %s\n", psramResult.g2Errs, psramResult.g2Errs ? "FAIL" : "PASS");
	for (int g = 0; g < 2; g++) {
		struct freqResult *res = g ? psramResult.g4 : psramResult.g3;
		if (res[0].hz == 0) {
			continue;
		}
		printk("%s%s\n", g ? "G4 quad, camera clock on P2_3" : "G3 quad", "");
		for (unsigned f = 0; f < ARRAY_SIZE(divs); f++) {
			struct freqResult *r = &res[f];
			printk("  %8u Hz: delays ok %08x/%u chosen %d, lines %u err, %u x 8 MB %u err -> %s\n", r->hz,
			       r->sweepPass, r->sweepN, r->chosen, r->lineErrs, r->fullPasses, r->fullErrs,
			       (r->chosen >= 0 && r->fullPasses && !r->fullErrs && !r->lineErrs) ? "PASS" : "FAIL");
		}
	}
	printk("P2_3 high in %u of 1000 reads; timeouts %u\n", psramResult.g4ClockHighs, psramResult.timeouts);
	printk("==== end ====\n");
}

int main(void)
{
	psramResult.magic = 0x50535241; /* "PSRA" */
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

	const struct device *clk = DEVICE_DT_GET(DT_CLOCKS_CTLR(PINS));
	clock_control_subsys_t id = (clock_control_subsys_t)DT_CLOCKS_CELL(PINS, clkid);
	uint32_t hz = 0;
	int e1 = clock_control_on(clk, id);
	int e2 = clock_control_get_rate(clk, id, &hz);
	psramResult.ospiHz = hz ? hz : 160000000u;
	int e3 = pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(PINS), PINCTRL_STATE_DEFAULT);
	printk("\n[psram_test] OSPI0 C pins (CE# P7_2, SCLK P7_0, SIO0-3 P6_0-P6_3), no RXDS; clock on %d, rate %d "
	       "(%u Hz), pins %d; core %u Hz\n",
	       e1, e2, hz, e3, CORE_HZ);
	wr(R_ENR, 0);
	wr(R_IMR, 0);
	wr(R_SER, 0);
	sys_write32(0, AES + AES_CTRL); /* no XIP / decryption */

	g1();
	g2();
	g3(psramResult.g3, "G3");

	/* G4: camera clock on P2_3 (fw_alif's 160 MHz / 7), then G3 again */
	pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(DT_NODELABEL(cam_mclk_pins)), PINCTRL_STATE_DEFAULT);
	sys_write32((7u << 16) | 1u, HE_CAMERA_PIXCLK);
	k_busy_wait(100);
	for (int i = 0; i < 1000; i++) {
		psramResult.g4ClockHighs += (sys_read32(GPIO2_EXT_PORTA) >> 3) & 1;
		k_busy_wait(1 + (i % 7));
	}
	printk("\n[G4] camera clock on P2_3: pin read high %u / 1000 times (toggling if neither 0 nor 1000)\n",
	       psramResult.g4ClockHighs);
	g3(psramResult.g4, "G4");
	sys_write32(sys_read32(HE_CAMERA_PIXCLK) & ~1u, HE_CAMERA_PIXCLK);

	psramResult.done = 1;
	for (;;) {
		summary();
		k_sleep(K_SECONDS(30));
	}
	return 0;
}
