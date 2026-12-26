/*
 * Ear clip power and board setup (hub #325, earclip.h). Built only with CAM_BOARD=EARCLIP. NOT RUN ON A BOARD.
 *
 * Sources (all documents, nothing measured):
 *   [R]  kicad-agent-flow 4f6d166 boards/earclip/review/design-review/README.md "For the firmware" and "Firmware notes"
 *   [R2] same commit, review/design-review/final-2026-12-24/r2_base_power.md (R2-04 .. R2-13)
 *   [PG] MAX77650/51 programmer's guide (the copy cited in boards/earclip/datasheets/README.md): OTP table p.3,
 *        baseline initialisation p.5, charger management pp.6-7, register pages 9-31
 *   [DS] MAX77650 data sheet Rev 0: I2C address table 11 (0x48), AMUX table 7 (VBATT: 1.25 V = 4.6 V)
 *   fw_nrf5340/src/pmic.c: the same PMIC on the V3 (address 0x48, SBB2 / LDO codes read back on V3 boards)
 *
 * Order at boot (SYS_INIT, POST_KERNEL 90, after the GPIO (40) and I2C (50) drivers, before main()):
 *   0. Flex pins in 1.8 V mode: before this, by the SE run profile (vdd-ioflex, PRE_KERNEL_1); read back in step 7.
 *   1. B1 pins: XSHUTDN (P0_5) low, as the front board's 10k already holds it; AMP_EN (P3_7) low = amplifier off.
 *   2. MAX77650A check (DIDM 0, CID 0x3): the charger codes below are for the A version only (ICHGIN_LIM codes depend on
 *      the OTP bit ICHGIN_LIM_DEF). Anything else: no write at all, the camera stays in reset.
 *   3. +2V8 (SBB2, OTP 3.3 V) ramped to 2.8 V one step at a time ([PG] example 5); read back. The first PMIC write.
 *      The camera leaves reset only after it (camera_alif.c releaseReset(): XSLEEP low, XSHUTDN high, XSLEEP high).
 *   4. +1V8 (LDO, OTP 1.85 V): never above 1.85 V (T5837 absolute max 1.98 V, LDO +-3 %); lowered if it reads higher.
 *   5. PMIC GPIO: push-pull output low (ball not connected, resets to an input).
 *   6. Charger, values WAITING FOR XIAOMENG (hub #325, the board session's proposal of 12-24): VSYS_REG 4.40 V first, then
 *      CHG_CV 4.20 V and CHG_CV_JEITA 4.10 V ([PG] 5.1: the other order is overridden by the chip), 30 mA, 22.5 mA when cool
 *      or warm, fast-charge timer 7 h, thermistor on with the default thresholds (5 / 15 / 35 / 45 C, computed), input
 *      limit 95 mA always. Read back; CHG_EN only if all read back right.
 *   7. Unused balls pulled down, flex mode read back, PSRAM reset + slow check (earclip_psram.c).
 *   8. Dock: polled every second ([R]: the PMIC interrupt cannot wake the B1 from STOP). Docked: CHG_CV checked, input limit
 *      95 mA written, CHG_EN = 1. Undocked: CHG_EN = 0 ([PG] p.6).
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/printk.h>

#include <se_service.h>

#include "board.h"
#include "earclip.h"

#define PMIC_ADDR 0x48  // [DS] table 11 (ADDR = 1); the V3's MAX77650 answers here

/* registers ([PG] section 9) */
#define REG_INT_GLBL 0x00
#define REG_INT_CHG 0x01
#define REG_STAT_CHG_B 0x03  // CHG_DTLS [7:4], CHGIN_DTLS [3:2], CHG [1]
#define REG_ERCFLAG 0x04
#define REG_STAT_GLBL 0x05  // DIDM [7:6]
#define REG_CNFG_GLBL 0x10  // SBIA_LPM [5]
#define REG_CID 0x11        // CID [3:0]
#define REG_CNFG_GPIO 0x12  // DO [3], DRV [2], DIR [0]
#define REG_CNFG_CHG_B 0x19 // VCHGIN_MIN [7:5], ICHGIN_LIM [4:2], I_PQ [1], CHG_EN [0]
#define REG_CNFG_CHG_D 0x1B // TJ_REG [7:5], VSYS_REG [4:0]
#define REG_CNFG_CHG_E 0x1C // CHG_CC [7:2], T_FAST_CHG [1:0]
#define REG_CNFG_CHG_F 0x1D // CHG_CC_JEITA [7:2], THM_EN [1]
#define REG_CNFG_CHG_G 0x1E // CHG_CV [7:2], USBS [1]
#define REG_CNFG_CHG_H 0x1F // CHG_CV_JEITA [7:2]
#define REG_CNFG_CHG_I 0x20 // IMON_DISCHG_SCALE [7:4], MUX_SEL [3:0]
#define REG_CNFG_SBB2_A 0x2D // IP_SBB2 [7:6], TV_SBB2 [5:0]: 0.8 V + 50 mV x code
#define REG_CNFG_LDO_A 0x38  // TV_LDO [6:0]: 1.35 V + 12.5 mV x code

#define CID_MAX77650A 0x3
#define SBIA_LPM BIT(5)

/* values ([R] / [R2] numbers, [PG] code tables) */
#define TV_SBB2_2V8 0x28        // 0.8 + 40 x 0.05 = 2.80 V
#define TV_LDO_1V85 0x28        // 1.35 + 40 x 0.0125 = 1.85 V: the OTP value and the most this rail may ever be set to
#define VSYS_REG_4V40 0x0C      // 4.100 V + 12 x 25 mV, [R2] R2-04
#define CHG_CV_4V20 0x18        // 3.600 V + 24 x 25 mV, [R] (BQ29700 OVP 4.275 V, [R2] section 3)
#define CHG_CC_30MA 0x03        // 7.5 mA x (1 + 3); [R] 30-37.5 mA, the lower one (cell 70 mAh, 0.43 C)
#define T_FAST_CHG_7H 0x3       // 7 h: in the cool / warm zones the current is low and 5 h could end in a timer fault
#define CHG_CV_JEITA_4V10 0x14  // 3.600 V + 20 x 25 mV (reset value 3.6 V would stop at 3.6 V above about 35 C)
#define CHG_CC_JEITA_22MA5 0x02 // 7.5 mA x (1 + 2)
#define ICHGIN_LIM_95MA 0x0     // ICHGIN_LIM_DEF = 0 (MAX77650A): code 0 = 95 mA. 190 mA leaves D3 (200 mA) no margin
#define CHGIN_DTLS_OK 0x3
#define MUX_SEL_OFF 0x0
#define MUX_SEL_VBATT 0x3

#define DOCK_POLL_MS 1000

static const struct device *const i2c = DEVICE_DT_GET(DT_NODELABEL(i2c1));
static const struct device *const gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
static const struct device *const gpio3 = DEVICE_DT_GET(DT_NODELABEL(gpio3));

static bool m_pmicOk;      // a MAX77650A answered
static bool m_cam28;       // +2V8 read back 2.8 V
static bool m_chargerOk;   // charger configuration read back right
static bool m_docked;
static uint8_t m_chgDtls = 0xff;
static struct k_work_delayable m_dockWork;

static int rd(uint8_t reg, uint8_t *val)
{
	return i2c_reg_read_byte(i2c, PMIC_ADDR, reg, val);
}

static int wr(uint8_t reg, uint8_t val)
{
	return i2c_reg_write_byte(i2c, PMIC_ADDR, reg, val);
}

/* write, then read back; 0 only if the register holds exactly val */
static int wrCheck(uint8_t reg, uint8_t val)
{
	uint8_t back = 0;
	int err = wr(reg, val);
	if (!err) {
		err = rd(reg, &back);
	}
	if (!err && back != val) {
		printk("[earclip] PMIC 0x%02x: wrote 0x%02x, reads 0x%02x\n", reg, val, back);
		err = -EIO;
	}
	return err;
}

bool earclipCameraPowerOk(void)
{
	return m_cam28;
}

bool earclipDocked(void)
{
	return m_docked;
}

/* ---- B1 pins ---- */

static void pinsSafe(void)
{
	// XSHUTDN low before anything else: the camera must not leave reset while +2V8 is still 3.3 V.
	int e1 = device_is_ready(gpio0) ? gpio_pin_configure(gpio0, XSHUTDOWN_PIN, GPIO_OUTPUT_LOW) : -ENODEV;
	// AMP_EN P3_7 = MAX98357A SD_MODE: low = shut down ([R] "SD_MODE low when no audio", 340 uA otherwise).
	int e2 = device_is_ready(gpio3) ? gpio_pin_configure(gpio3, 7, GPIO_OUTPUT_LOW) : -ENODEV;
	printk("[earclip] XSHUTDN P0_5 low (%d), AMP_EN P3_7 low (%d); P15_1 (IMU INT1), P15_0 / P3_0 (mic NC pads), "
	       "P3_6 (IMU INT2), P2_4 (PMU nIRQ) inputs only\n", e1, e2);
}

/* ---- PMIC ---- */

static bool pmicCheck(void)
{
	uint8_t stat = 0, cid = 0, erc = 0, intG = 0, intC = 0, chgB = 0;
	int err = rd(REG_STAT_GLBL, &stat) | rd(REG_CID, &cid);
	if (err) {
		printk("[earclip] MAX77650 at 0x%02x does not answer (%d): no PMIC setting, camera stays in reset\n",
		       PMIC_ADDR, err);
		return false;
	}
	// [PG] baseline step E / F: ERCFLAG and the interrupt registers (read clears them) once per boot, for the log.
	rd(REG_ERCFLAG, &erc);
	rd(REG_INT_GLBL, &intG);
	rd(REG_INT_CHG, &intC);
	rd(REG_STAT_CHG_B, &chgB);
	printk("[earclip] PMIC STAT_GLBL 0x%02x (DIDM %u) CID 0x%x ERCFLAG 0x%02x INT_GLBL 0x%02x INT_CHG 0x%02x "
	       "STAT_CHG_B 0x%02x\n", stat, stat >> 6, cid & 0x0f, erc, intG, intC, chgB);
	if ((stat >> 6) != 0 || (cid & 0x0f) != CID_MAX77650A) {
		printk("[earclip] not a MAX77650A: nothing written (charger codes depend on the OTP version)\n");
		return false;
	}
	return true;
}

/* +2V8 to 2.8 V, one 50 mV step at a time with the main bias in normal mode ([PG] p.8 example 5). */
static bool sbb2To2V8(void)
{
	uint8_t glbl = 0, a = 0;
	if (rd(REG_CNFG_GLBL, &glbl) || rd(REG_CNFG_SBB2_A, &a)) {
		return false;
	}
	uint8_t boot = a;
	if (glbl & SBIA_LPM) {
		wr(REG_CNFG_GLBL, glbl & ~SBIA_LPM);
		k_busy_wait(100);
	}
	uint8_t code = a & 0x3f;
	while (code != TV_SBB2_2V8) {
		code += code > TV_SBB2_2V8 ? -1 : 1;
		if (wr(REG_CNFG_SBB2_A, (a & 0xc0) | code)) {
			break;
		}
		k_busy_wait(100);
	}
	k_busy_wait(2000);  // [PG]: 2 ms for the regulator to settle
	bool ok = !rd(REG_CNFG_SBB2_A, &a) && (a & 0x3f) == TV_SBB2_2V8;
	printk("[earclip] +2V8 SBB2 0x%02x -> 0x%02x: %u -> %u mV%s\n", boot, a, 800 + 50 * (boot & 0x3f),
	       800 + 50 * (a & 0x3f), ok ? "" : " NOT SET: camera stays in reset");
	return ok;
}

static void ldoLimit(void)
{
	uint8_t a = 0;
	if (rd(REG_CNFG_LDO_A, &a)) {
		return;
	}
	uint8_t boot = a & 0x7f;
	if (boot > TV_LDO_1V85) {
		wrCheck(REG_CNFG_LDO_A, (a & 0x80) | TV_LDO_1V85);
		rd(REG_CNFG_LDO_A, &a);
	}
	printk("[earclip] +1V8 LDO %u -> %u mV (limit 1850)\n", 1350 + (125 * boot) / 10, 1350 + (125 * (a & 0x7f)) / 10);
}

/* [PG] baseline step J and 5.1: VSYS_REG before CHG_CV and CHG_CV_JEITA. CHG_EN is set by the dock poll. */
static bool chargerSetup(void)
{
	uint8_t d = 0, i = 0;
	int err = rd(REG_CNFG_CHG_D, &d);
	err |= wrCheck(REG_CNFG_CHG_D, (d & 0xe0) | VSYS_REG_4V40);  // TJ_REG kept
	err |= wrCheck(REG_CNFG_CHG_G, CHG_CV_4V20 << 2);            // USBS 0: CHGIN not suspended
	err |= wrCheck(REG_CNFG_CHG_H, CHG_CV_JEITA_4V10 << 2);
	err |= wrCheck(REG_CNFG_CHG_E, (CHG_CC_30MA << 2) | T_FAST_CHG_7H);
	err |= wrCheck(REG_CNFG_CHG_F, (CHG_CC_JEITA_22MA5 << 2) | BIT(1));  // THM_EN = 1
	err |= rd(REG_CNFG_CHG_I, &i);
	err |= wrCheck(REG_CNFG_CHG_I, (i & 0xf0) | MUX_SEL_OFF);  // AMUX off when not measuring ([PG] p.31)
	printk("[earclip] charger (values not confirmed yet, hub #325): VSYS 4.40 V, CV 4.20 V, 30 mA, 7 h; cool / warm 4.10 V, "
	       "22.5 mA; input 95 mA -> %s\n", err ? "FAILED, charger stays off" : "ok");
	return !err;
}

/* [PG] 5.3: the battery regulation voltage must be right whenever charging can happen */
static bool chargerCvOk(void)
{
	uint8_t g = 0, h = 0, d = 0;
	return !rd(REG_CNFG_CHG_G, &g) && !rd(REG_CNFG_CHG_H, &h) && !rd(REG_CNFG_CHG_D, &d) && (g >> 2) == CHG_CV_4V20 &&
	       (h >> 2) == CHG_CV_JEITA_4V10 && (d & 0x1f) == VSYS_REG_4V40;
}

static void chargeEnable(bool on)
{
	uint8_t b = 0;
	if (rd(REG_CNFG_CHG_B, &b)) {
		return;
	}
	uint8_t want = (b & ~(0x1c | BIT(0))) | (ICHGIN_LIM_95MA << 2) | (on ? BIT(0) : 0);
	int err = wrCheck(REG_CNFG_CHG_B, want);
	printk("[earclip] %s: CNFG_CHG_B 0x%02x -> 0x%02x (%s)\n", on ? "input limit 95 mA, CHG_EN 1" : "CHG_EN 0", b,
	       want, err ? "write failed" : "ok");
}

static void dockPoll(struct k_work *work)
{
	uint8_t b = 0;
	if (!rd(REG_STAT_CHG_B, &b)) {
		bool docked = ((b >> 2) & 3) == CHGIN_DTLS_OK;
		uint8_t dtls = b >> 4;
		if (docked && !chargerCvOk()) {
			// [PG] 5.3: wrong CV -> no charging; set the whole configuration again
			printk("[earclip] CHG_CV / VSYS_REG changed: charger off, configuring again\n");
			chargeEnable(false);
			m_chargerOk = chargerSetup();
			m_docked = false;  // forces the docking path below
		}
		if (docked != m_docked) {
			m_docked = docked;
			printk("[earclip] %s\n", docked ? "docked (CHGIN ok)" : "undocked");
			chargeEnable(docked && m_chargerOk);
		}
		if (dtls != m_chgDtls) {
			m_chgDtls = dtls;
			printk("[earclip] CHG_DTLS %u%s\n", dtls, dtls >= 0xa ? " (charger suspended: timer or temperature fault)" : "");
		}
	}
	k_work_reschedule(&m_dockWork, K_MSEC(DOCK_POLL_MS));
}

/* ---- unused balls, flex bank, PSRAM ---- */

PINCTRL_DT_DEFINE(DT_NODELABEL(earclip_idle_pins));
static bool m_psramOk;

bool earclipPsramOk(void)
{
	return m_psramOk;
}

static void boardRest(void)
{
	int err = pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(DT_NODELABEL(earclip_idle_pins)), PINCTRL_STATE_DEFAULT);
	run_profile_t run = {0};
	int errRun = se_service_get_run_cfg(&run);
	printk("[earclip] unused balls pulled down (%d); flex bank %s (%d)\n", err,
	       errRun ? "not read" : run.vdd_ioflex_3V3 == IOFLEX_LEVEL_1V8 ? "1.8 V mode" : "3.3 V MODE: WRONG", errRun);
	m_psramOk = earclipPsramBoot();
}

static int earclipPowerEarly(void)
{
	pinsSafe();
	if (!device_is_ready(i2c)) {
		printk("[earclip] i2c1 not ready: no PMIC setting, camera stays in reset\n");
		boardRest();
		return 0;
	}
	m_pmicOk = pmicCheck();
	if (m_pmicOk) {
		m_cam28 = sbb2To2V8();
		ldoLimit();
		wrCheck(REG_CNFG_GPIO, 0x04);  // DIR 0 (output), DRV 1 (push-pull), DO 0 (low)
		m_chargerOk = chargerSetup();
		k_work_init_delayable(&m_dockWork, dockPoll);
		k_work_schedule(&m_dockWork, K_NO_WAIT);  // also covers "docked at boot"
	}
	boardRest();
	return 0;
}

SYS_INIT(earclipPowerEarly, POST_KERNEL, 90);

/* ---- cell voltage: PMIC AMUX -> B1 P0_4 (ANA_S4) ---- */

/* NOT CHECKED: ADC12 result width after the driver's averaging (DT: 256 samples, >> 8) and its full-scale
 * voltage. Assumed 12 bits over 1800 mV; compare with a meter on the first board and correct these two. */
#define EARCLIP_ADC_BITS 12
#define EARCLIP_ADC_FULL_SCALE_MV 1800
#define AMUX_FS_MV 1250   // [DS] table 7: AMUX 1.25 V full scale
#define VBATT_FS_MV 4600  // [DS] table 7: VBATT 4.6 V at full scale
#define ADC_CHANNEL_AMUX 4

int earclipBatteryMv(void)
{
	const struct device *adc = DEVICE_DT_GET(DT_NODELABEL(adc0));
	if (!m_pmicOk || !device_is_ready(adc)) {
		return -ENODEV;
	}
	uint8_t i = 0;
	if (rd(REG_CNFG_CHG_I, &i) || wr(REG_CNFG_CHG_I, (i & 0xf0) | MUX_SEL_VBATT)) {
		return -EIO;
	}
	k_msleep(1);  // AMUX settling: not given in the documents read
	struct adc_channel_cfg cfg = {.channel_id = ADC_CHANNEL_AMUX, .differential = 0};
	static uint32_t sample;
	struct adc_sequence seq = {
		.channels = BIT(ADC_CHANNEL_AMUX),
		.buffer = &sample,
		.buffer_size = sizeof(sample),
	};
	int err = adc_channel_setup(adc, &cfg);
	if (!err) {
		err = adc_read(adc, &seq);
	}
	wr(REG_CNFG_CHG_I, (i & 0xf0) | MUX_SEL_OFF);  // the multiplexer draws current when on
	if (err) {
		return err;
	}
	uint32_t amuxMv = (sample * EARCLIP_ADC_FULL_SCALE_MV) >> EARCLIP_ADC_BITS;
	return (int)(amuxMv * VBATT_FS_MV / AMUX_FS_MV);
}

/* ---- speaker level ---- */

int earclipSpeakerLimitDbfs(int cellMv)
{
	// [R2] R2-05: at 9 dB amplifier gain -9 dBFS is about 0.2 W / 60 mA, -6 dBFS about 0.4 W / 120 mA from a
	// 70 mAh cell; mute below about 3.4 V (the sag can reach the PMIC UVLO, which then stays off until docked).
	// The -12 dBFS step below 3.6 V is this firmware's own; the board session agreed (hub #325, 12-24), Xiaomeng not yet.
	if (cellMv < 0) {
		return SPK_DEFAULT_DBFS;  // unknown: no more than the default
	}
	if (cellMv < SPK_MUTE_MV) {
		return SPK_MUTED;
	}
	if (cellMv < SPK_LOW_CELL_MV) {
		return SPK_LOW_CELL_DBFS;
	}
	return SPK_MAX_DBFS;
}

int earclipSpeakerClampDbfs(int requestedDbfs, int cellMv)
{
	int limit = earclipSpeakerLimitDbfs(cellMv);
	return requestedDbfs > limit ? limit : requestedDbfs;
}

uint16_t earclipSpeakerScaleQ15(int dbfs)
{
	// 32768 x 10^(dBFS / 20), whole dB from 0 to -30; below that (and SPK_MUTED) 0
	static const uint16_t q15[] = {
		32767, 29205, 26029, 23198, 20675, 18427, 16423, 14637, 13045, 11627, 10362,
		9235, 8231, 7336, 6538, 5827, 5193, 4629, 4125, 3677, 3277, 2920,
		2603, 2320, 2068, 1843, 1642, 1464, 1305, 1163, 1036};
	if (dbfs > 0) {
		dbfs = 0;
	}
	return -dbfs < (int)ARRAY_SIZE(q15) ? q15[-dbfs] : 0;
}
