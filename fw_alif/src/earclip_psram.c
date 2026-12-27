/*
 * Ear clip PSRAM boot step (hub #325, order version 7 item 6): APS6404L on OSPI0 pin set C, no RXDS.
 * Reset command first, then the ID and a small write / read check at the slowest setting. NOT RUN ON AN EAR CLIP.
 *
 * Same registers and settings as fw_alif/psram_test (branch test/alif-psram-ospi0c), which ran on an SK-B1 with a
 * flywired APS6404L on the same six pins (hub #307, 12-24): one line, 10 MHz, 2 mA slow edges = 0 errors there.
 * Quad reads failed there when all four lines switched together, so nothing here uses them.
 *
 * The picture ring still lives in the DTCM (psram_none.c): this only reports whether the PSRAM answers.
 * Every burst is 4 data bytes: 64 clocks at 10 MHz = 6.4 us, inside the chip's 8 us CE# low limit (tCEM), and it is
 * queued completely before it starts. Never write to a full TX FIFO: that wedges the core's bus (hub #307).
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>

#include "earclip.h"

#define OSPI 0x83000000u
#define AES 0x83001000u
#define R_CTRLR0 0x00
#define R_CTRLR1 0x04
#define R_ENR 0x08
#define R_SER 0x10
#define R_BAUDR 0x14
#define R_TXFTLR 0x18
#define R_RXFTLR 0x1c
#define R_SR 0x28
#define R_IMR 0x2c
#define R_DR 0x60
#define R_RX_SAMPLE_DLY 0xf0
#define R_SPI_CTRLR0 0xf4
#define SR_BUSY BIT(0)
#define SR_TFE BIT(2)
#define SR_RFNE BIT(3)
#define FRF_SINGLE 0
#define FRF_QUAD 2
#define TMOD_TX 1
#define TMOD_EEPROM 3
#define SPI_INST_QUAD (2u | (2u << 8))  // instruction on 4 lines, 8 bits, no address
#define DIV_10MHZ 16                    // OSPI clock 160 MHz
#define BURST 4
#define TIMEOUT_US 10000

#define PINS DT_NODELABEL(earclip_psram_pins)
PINCTRL_DT_DEFINE(PINS);

static void wr(uint32_t off, uint32_t v)
{
	sys_write32(v, OSPI + off);
}

static uint32_t rd(uint32_t off)
{
	return sys_read32(OSPI + off);
}

static bool waitFor(uint32_t mask, uint32_t want)
{
	uint32_t t0 = k_cycle_get_32();
	while ((rd(R_SR) & mask) != want) {
		if (k_cyc_to_us_floor32(k_cycle_get_32() - t0) > TIMEOUT_US) {
			return false;
		}
	}
	return true;
}

static void mode(uint32_t frf, uint32_t tmod, uint32_t spiCtrl, uint32_t rxFrames, uint32_t startLevel)
{
	wr(R_ENR, 0);
	wr(R_CTRLR0, BIT(31) | (frf << 22) | (tmod << 10) | 7u);  // master, 8-bit frames
	wr(R_CTRLR1, rxFrames ? rxFrames - 1 : 0);
	wr(R_SPI_CTRLR0, spiCtrl);  // SPI_RXDS_EN (bit 18) stays 0
	wr(R_TXFTLR, (startLevel - 1) << 16);
	wr(R_RXFTLR, 0);
	wr(R_ENR, 1);
	wr(R_SER, 1);
}

static bool command(uint32_t frf, uint8_t c)
{
	mode(frf, TMOD_TX, frf == FRF_QUAD ? SPI_INST_QUAD : 0, 0, 1);
	wr(R_DR, c);
	return waitFor(SR_BUSY | SR_TFE, SR_TFE);
}

static void header(uint8_t op, uint32_t addr)
{
	wr(R_DR, op);
	wr(R_DR, (addr >> 16) & 0xff);
	wr(R_DR, (addr >> 8) & 0xff);
	wr(R_DR, addr & 0xff);
}

static bool readBytes(uint8_t op, uint32_t addr, uint8_t *buf, uint32_t n)
{
	mode(FRF_SINGLE, TMOD_EEPROM, 0, n, 4);
	header(op, addr);
	for (uint32_t i = 0; i < n; i++) {
		if (!waitFor(SR_RFNE, SR_RFNE)) {
			return false;
		}
		buf[i] = (uint8_t)rd(R_DR);
	}
	return waitFor(SR_BUSY | SR_TFE, SR_TFE);
}

static bool writeBytes(uint32_t addr, const uint8_t *buf, uint32_t n)
{
	mode(FRF_SINGLE, TMOD_TX, 0, 0, 4 + n);
	header(0x02, addr);
	for (uint32_t i = 0; i < n; i++) {
		wr(R_DR, buf[i]);
	}
	return waitFor(SR_BUSY | SR_TFE, SR_TFE);
}

static uint8_t pattern(uint32_t addr)
{
	return (uint8_t)((addr * 0x9E3779B1u) >> 24);
}

bool earclipPsramBoot(void)
{
	const struct device *clk = DEVICE_DT_GET(DT_CLOCKS_CTLR(PINS));
	int err = clock_control_on(clk, (clock_control_subsys_t)DT_CLOCKS_CELL(PINS, clkid));

	wr(R_ENR, 0);
	wr(R_IMR, 0);
	wr(R_SER, 0);
	sys_write32(0, AES);  // no XIP / decryption
	wr(R_BAUDR, DIV_10MHZ);
	wr(R_RX_SAMPLE_DLY, 0);
	mode(FRF_SINGLE, TMOD_TX, 0, 0, 1);  // clock idle low and CE# high before the pins are handed over
	err = err ?: pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(PINS), PINCTRL_STATE_DEFAULT);
	if (err) {
		printk("[earclip] PSRAM: clock / pins failed (%d)\n", err);
		return false;
	}
	k_busy_wait(200);

	// Reset enable + reset, first on 4 lines (a B1 reset without power loss can leave the chip in QPI mode), then on 1.
	bool ok = command(FRF_QUAD, 0x66) && command(FRF_QUAD, 0x99);
	k_busy_wait(100);
	ok = ok && command(FRF_SINGLE, 0x66) && command(FRF_SINGLE, 0x99);
	k_busy_wait(200);

	uint8_t id[2] = {0};
	ok = ok && readBytes(0x9F, 0, id, sizeof(id));
	if (!ok || id[0] != 0x0d || id[1] != 0x5d) {
		printk("[earclip] PSRAM: ID %02x %02x%s, expected 0d 5d\n", id[0], id[1], ok ? "" : " (timeout)");
		return false;
	}

	static const uint32_t base[] = {0x000000, 0x3FFC00, 0x7FFF00};
	uint32_t errs = 0;
	uint8_t buf[BURST];
	for (int pass = 0; pass < 2 && ok; pass++) {
		for (int b = 0; b < ARRAY_SIZE(base) && ok; b++) {
			for (uint32_t a = base[b]; a < base[b] + 256 && ok; a += BURST) {
				if (pass == 0) {
					for (int i = 0; i < BURST; i++) {
						buf[i] = pattern(a + i);
					}
					ok = writeBytes(a, buf, BURST);
				} else {
					ok = readBytes(0x03, a, buf, BURST);
					for (int i = 0; i < BURST; i++) {
						errs += buf[i] != pattern(a + i);
					}
				}
			}
		}
	}
	printk("[earclip] PSRAM: reset, ID 0d 5d, 768 B at 10 MHz one line: %u errors%s (not used by the ring yet)\n", errs,
	       ok ? "" : ", TIMEOUT");
	return ok && errs == 0;
}
