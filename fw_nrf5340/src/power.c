/*
 * V3 board (balsamic3) wired to the XM3 battery (hub #145, Xiaomeng 12-04): power button, two LEDs and
 * the battery voltage, all through the MAX77650 PMIC (power.h). Only built with BOARD_V3.
 *
 * MAX77650 / MAX77651 datasheet (rev. on Farnell 2301697) and the Linux driver register map:
 * - CNFG_GLBL 0x10: SFT_RST [1:0] = 0b10 software power off (PWR_HLD is tied to SYS on V3).
 * - STAT_GLBL 0x05: STAT_EN [2] = debounced nEN asserted (the POWER button S1 held).
 * - INT_GLBL 0x00 (read clears): nEN_F [2] (pressed), nEN_R [3] (released); INTM_GLBL 0x06, 1 = masked.
 *   nIRQ (open drain) -> P0.23.
 * - Current sinks: CNFG_LEDx_A 0x40+x: LED_FS [7:6] (00 off, 01 = 3.2 mA range, 0.1 mA steps),
 *   BRT [4:0]: I = 0.1 mA x (BRT + 1); CNFG_LEDx_B 0x43+x: P_LED [7:4] period 0.5 s x (P + 1),
 *   D_LED [3:0] on-duty 6.25 % x (D + 1); CNFG_LED_TOP 0x46: EN_LED_MSTR [0].
 *   LED0 -> D1, LED1 -> D2 (board.yaml); LED2 unused.
 * - AMUX: CNFG_CHG_I 0x20 MUX_SEL [3:0]; 0b0011 = BATT voltage, VBATT = VAMUX x 4.6 V / 1.25 V
 *   (table 7); the buffer draws 50 uA while selected, so it is selected only while converting.
 *   AMUX -> P0.04 = SAADC AIN0.
 */
#ifdef BOARD_V3

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <nrfx_saadc.h>

#include "pmic.h"
#include "power.h"

#define REG_INT_GLBL   0x00
#define REG_STAT_GLBL  0x05
#define REG_INTM_GLBL  0x06
#define REG_CNFG_GLBL  0x10
#define REG_CNFG_CHG_I 0x20
#define REG_LED_A(x)   (0x40 + (x))
#define REG_LED_B(x)   (0x43 + (x))
#define REG_LED_TOP    0x46

#define INT_NEN_F BIT(2)
#define INT_NEN_R BIT(3)
#define STAT_EN   BIT(2)
#define SFT_RST_POWER_OFF 0x02
#define MUX_SEL_VBATT 0x3

/* Which LED does what (hub #145: "one power LED, one Bluetooth LED"; fw-mac's pick, see xm3_demo/README). */
#define LED_POWER 1  // D2
#define LED_BLE   0  // D1
#ifndef LED_BRT
#define LED_BRT 9    // 0.1 mA x (9 + 1) = 1.0 mA while lit (3.2 mA range)
#endif
#define LED_A_ON  ((0x1 << 6) | (LED_BRT & 0x1f))
#define LED_B(period_half_s, duty16) ((((period_half_s) - 1) << 4) | ((duty16) - 1))
#define LED_SOLID      LED_B(1, 16)  // 100 %
#define LED_HEARTBEAT  LED_B(8, 1)   // 4 s period, 6.25 % = 250 ms on
#define LED_FAST       LED_B(1, 8)   // 0.5 s period, 50 %

#define LONG_PRESS_MS 1500
#define BUSY_HOLD_MS  500            // Bluetooth LED stays on this long after the last activity
#define BATTERY_PERIOD_S 60
#define BATTERY_IDLE_MS 2000         // no capture / transfer for this long before a reading
#define AMUX_SETTLE_MS 5

static const struct device *const i2c = DEVICE_DT_GET(DT_NODELABEL(i2c1));
static const struct device *const gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
#define NIRQ_PIN 23

static bool m_ok;
static volatile bool m_connected;
static volatile int64_t m_busy_until;  // k_uptime_get() until which the board counts as busy
static volatile bool m_armed;          // a press counts only after the power-on press was released
static volatile uint16_t m_battery_mv;
static volatile uint8_t m_battery_pct = 255;

static int wr(uint8_t reg, uint8_t val)
{
  return i2c_reg_write_byte(i2c, PMIC_I2C_ADDR, reg, val);
}

static int rd(uint8_t reg, uint8_t *val)
{
  return i2c_reg_read_byte(i2c, PMIC_I2C_ADDR, reg, val);
}

static void led(int which, bool on, uint8_t pattern)
{
  wr(REG_LED_B(which), pattern);
  wr(REG_LED_A(which), on ? LED_A_ON : 0);
}

/* ---------------- Bluetooth LED ---------------- */

static void bleLedIdle(void)
{
  led(LED_BLE, m_connected, LED_HEARTBEAT);
}

static void busyDone(struct k_work *w)
{
  if (k_uptime_get() >= m_busy_until) {
    bleLedIdle();
  }
}
static K_WORK_DELAYABLE_DEFINE(m_busy_work, busyDone);

static void bleLedWork(struct k_work *w)
{
  if (k_uptime_get() < m_busy_until) {
    led(LED_BLE, true, LED_SOLID);
  } else {
    bleLedIdle();
  }
}
static K_WORK_DEFINE(m_ble_led_work, bleLedWork);

void powerConnected(bool connected)
{
  m_connected = connected;
  if (m_ok) {
    k_work_submit(&m_ble_led_work);  // I2C from the system work queue, not the BT RX thread
  }
}

void powerActivity(void)
{
  if (!m_ok) {
    return;
  }
  bool was_busy = k_uptime_get() < m_busy_until;
  m_busy_until = k_uptime_get() + BUSY_HOLD_MS;
  if (!was_busy) {
    k_work_submit(&m_ble_led_work);
  }
  k_work_reschedule(&m_busy_work, K_MSEC(BUSY_HOLD_MS + 10));
}

/* ---------------- power button ---------------- */

static void powerOff(void)
{
  printk("[power] long press: power off\n");
  led(LED_BLE, false, LED_SOLID);
  led(LED_POWER, true, LED_FAST);  // the visible hint, then everything goes dark
  k_msleep(1500);
  led(LED_POWER, false, LED_SOLID);
  uint8_t glbl = 0;
  rd(REG_CNFG_GLBL, &glbl);
  wr(REG_CNFG_GLBL, (glbl & ~0x03) | SFT_RST_POWER_OFF);
  k_msleep(2000);  // the PMIC turns the rails off within ms; still running: something else powers the board
  printk("[power] still on 2 s after the power-off request (CNFG_GLBL 0x%02x): another supply?\n", glbl);
  led(LED_POWER, true, LED_HEARTBEAT);
  bleLedIdle();
}

static void longPress(struct k_work *w)
{
  uint8_t stat = 0;
  if (rd(REG_STAT_GLBL, &stat) == 0 && (stat & STAT_EN) && m_armed) {
    powerOff();
  }
}
static K_WORK_DELAYABLE_DEFINE(m_press_work, longPress);

static void nirqWork(struct k_work *w)
{
  uint8_t irq = 0, stat = 0;
  rd(REG_INT_GLBL, &irq);  // clears it, nIRQ goes high again
  rd(REG_STAT_GLBL, &stat);
  if (irq & INT_NEN_R) {
    m_armed = true;  // released: from now on a press counts
    k_work_cancel_delayable(&m_press_work);
  }
  if ((irq & INT_NEN_F) && (stat & STAT_EN) && m_armed) {
    k_work_reschedule(&m_press_work, K_MSEC(LONG_PRESS_MS));
  }
}
static K_WORK_DEFINE(m_nirq_work, nirqWork);

static struct gpio_callback m_nirq_cb;

static void nirqIsr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
  k_work_submit(&m_nirq_work);
}

/* ---------------- battery ---------------- */

/* Resting Li-ion / LiPo open-circuit voltage -> charge, a common single-cell table; under load and
 * from cell to cell it is off by 10-20 % (INTERFACES draft, hub PR #144). */
static const uint16_t kMv[] = {3270, 3610, 3690, 3710, 3730, 3750, 3770, 3790, 3800, 3820, 3840,
                               3850, 3870, 3910, 3950, 3980, 4020, 4080, 4110, 4150, 4200};
static uint8_t percentOf(uint16_t mv)
{
  if (mv <= kMv[0]) {
    return 0;
  }
  for (int i = 1; i < ARRAY_SIZE(kMv); i++) {
    if (mv <= kMv[i]) {
      return (uint8_t)(5 * (i - 1) + (5 * (mv - kMv[i - 1]) + (kMv[i] - kMv[i - 1]) / 2) / (kMv[i] - kMv[i - 1]));
    }
  }
  return 100;
}

#ifdef POWER_AMUX_DEBUG
static nrf_saadc_resistor_t m_dbg_res = NRF_SAADC_RESISTOR_DISABLED;
#endif
#ifdef POWER_AMUX_DEBUG
static nrf_saadc_input_t m_dbg_input = NRF_SAADC_INPUT_AIN0;
#define SAADC_INPUT m_dbg_input
#else
#define SAADC_INPUT NRF_SAADC_INPUT_AIN0
#endif
static int saadcMv(uint16_t *amux_mv)
{
  nrfx_saadc_channel_t ch = NRFX_SAADC_DEFAULT_CHANNEL_SE(SAADC_INPUT, 0);
#ifdef POWER_AMUX_DEBUG
  ch.channel_config.resistor_p = m_dbg_res;
#endif
  ch.channel_config.gain = NRF_SAADC_GAIN1_4;  // internal 0.6 V reference -> 2.4 V full scale
  ch.channel_config.acq_time = NRF_SAADC_ACQTIME_40US;
  int err = nrfx_saadc_init(NRFX_SAADC_DEFAULT_CONFIG_IRQ_PRIORITY);
  if (err) {
    return err;
  }
  int32_t sum = 0;
  const int n = 16;
  err = nrfx_saadc_channel_config(&ch);
  if (!err) {
    err = nrfx_saadc_simple_mode_set(BIT(0), NRF_SAADC_RESOLUTION_12BIT, NRF_SAADC_OVERSAMPLE_DISABLED, NULL);
  }
  for (int i = 0; i < n && !err; i++) {
    nrf_saadc_value_t v = 0;
    err = nrfx_saadc_buffer_set(&v, 1);
    if (!err) {
      err = nrfx_saadc_mode_trigger();  // blocking (no event handler)
    }
    sum += v < 0 ? 0 : v;
  }
  nrfx_saadc_uninit();
  if (!err) {
    *amux_mv = (uint16_t)((sum * 2400 / n) / 4096);
  }
  return err;
}

static void batteryRead(void)
{
  uint8_t chgI = 0;
  if (rd(REG_CNFG_CHG_I, &chgI)) {
    return;
  }
  wr(REG_CNFG_CHG_I, (chgI & 0xf0) | MUX_SEL_VBATT);
  k_msleep(AMUX_SETTLE_MS);
  uint16_t amux = 0;
  int err = saadcMv(&amux);
  wr(REG_CNFG_CHG_I, chgI & 0xf0);  // AMUX off (50 uA while on)
  if (err) {
    printk("[power] battery: SAADC error %d\n", err);
    return;
  }
  uint32_t mv = (uint32_t)amux * 4600 / 1250;
  if (mv < 2500 || mv > 4500) {
    // Not a Li-ion voltage: AMUX not reaching AIN0 (on the first two V3 boards on XM3 the pin floats,
    // hub #145): report "not read" instead of a wrong number.
    printk("[power] battery: AMUX %u mV -> %u mV is not a battery voltage, reported as unknown\n", amux, mv);
    m_battery_mv = 0;
    m_battery_pct = 255;
    return;
  }
  m_battery_mv = (uint16_t)mv;
  m_battery_pct = percentOf(m_battery_mv);
  printk("[power] battery %u mV (AMUX %u mV) ~%u %%\n", m_battery_mv, amux, m_battery_pct);
}

static void batteryWork(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(m_battery_work, batteryWork);

static void batteryWork(struct k_work *w)
{
  int64_t now = k_uptime_get();
  if (now < m_busy_until + BATTERY_IDLE_MS) {
    k_work_reschedule(&m_battery_work, K_MSEC(m_busy_until + BATTERY_IDLE_MS - now + 10));  // busy: soon after it
    return;
  }
  batteryRead();
  k_work_reschedule(&m_battery_work, K_SECONDS(BATTERY_PERIOD_S));
}

void powerBattery(uint16_t *mv, uint8_t *pct)
{
  *mv = m_battery_mv;
  *pct = m_battery_pct;
}

/* ---------------- start ---------------- */

static void powerLedBootDone(struct k_work *w)
{
  led(LED_POWER, true, LED_HEARTBEAT);
}
static K_WORK_DELAYABLE_DEFINE(m_boot_led_work, powerLedBootDone);

void powerInit(void)
{
  uint8_t irq = 0, stat = 0;
  if (!device_is_ready(i2c) || rd(REG_INT_GLBL, &irq) || rd(REG_STAT_GLBL, &stat)) {
    printk("[power] PMIC not answering: no button / LEDs / battery\n");
    return;
  }
  m_ok = true;
  m_armed = !(stat & STAT_EN);  // still held from the power-on press: wait for its release
  wr(REG_LED_TOP, 0x01);        // EN_LED_MSTR
  led(LED_BLE, false, LED_HEARTBEAT);
  led(LED_POWER, true, LED_SOLID);  // on for ~1 s at boot, then the 4 s heartbeat
  k_work_schedule(&m_boot_led_work, K_MSEC(1000));

  wr(REG_INTM_GLBL, 0x7f & ~(INT_NEN_F | INT_NEN_R));  // only the button raises nIRQ
  rd(REG_INT_GLBL, &irq);                               // drop anything pending
  if (device_is_ready(gpio0)) {
    gpio_pin_configure(gpio0, NIRQ_PIN, GPIO_INPUT | GPIO_PULL_UP);
    gpio_init_callback(&m_nirq_cb, nirqIsr, BIT(NIRQ_PIN));
    gpio_add_callback(gpio0, &m_nirq_cb);
    gpio_pin_interrupt_configure(gpio0, NIRQ_PIN, GPIO_INT_EDGE_FALLING);
  }
#ifdef POWER_AMUX_DEBUG
  {
    static const uint8_t sel[] = {0x0, 0x3, 0x9, 0xA, 0x3, 0x3, 0x3};
    static const nrf_saadc_resistor_t res[] = {0, 0, 0, 0, NRF_SAADC_RESISTOR_PULLDOWN, NRF_SAADC_RESISTOR_PULLUP,
                                               NRF_SAADC_RESISTOR_DISABLED};
    uint8_t chgI = 0;
    rd(REG_CNFG_CHG_I, &chgI);
    for (int i = 0; i < ARRAY_SIZE(sel); i++) {
      uint8_t back = 0;
      wr(REG_CNFG_CHG_I, (chgI & 0xf0) | sel[i]);
      rd(REG_CNFG_CHG_I, &back);
      m_dbg_res = res[i];
      k_msleep(20);
      uint16_t mv = 0;
      int e = saadcMv(&mv);
      printk("[power] AMUX debug: MUX_SEL 0x%x (CNFG_CHG_I 0x%02x -> 0x%02x), SAADC resistor %d: %u mV (err %d)\n", sel[i], chgI, back, res[i], mv, e);
    }
    wr(REG_CNFG_CHG_I, chgI & 0xf0);
    m_dbg_res = NRF_SAADC_RESISTOR_DISABLED;
    // hub #145 self-checks: the SAADC chain on internal inputs; AIN0 with MUX_SEL 3 after a long settle,
    // read back around the conversion; PMIC on/off state.
    uint16_t mv = 0;
    m_dbg_input = NRF_SAADC_INPUT_VDD;
    int e = saadcMv(&mv);
    printk("[power] AMUX debug: SAADC VDD = %u mV x? (gain 1/4: VDD direct, expect ~1800) err %d\n", mv, e);
    m_dbg_input = NRF_SAADC_INPUT_VDDHDIV5;
    e = saadcMv(&mv);
    printk("[power] AMUX debug: SAADC VDDH/5 = %u mV (VDDH tied to +1V8: expect ~360) err %d\n", mv, e);
    m_dbg_input = NRF_SAADC_INPUT_AIN0;
    uint8_t b1 = 0, b2 = 0, st = 0, gl = 0;
    wr(REG_CNFG_CHG_I, (chgI & 0xf0) | MUX_SEL_VBATT);
    k_msleep(200);
    rd(REG_CNFG_CHG_I, &b1);
    e = saadcMv(&mv);
    rd(REG_CNFG_CHG_I, &b2);
    rd(REG_STAT_GLBL, &st);
    rd(REG_CNFG_GLBL, &gl);
    printk("[power] AMUX debug: MUX_SEL 3 after 200 ms: %u mV (CNFG_CHG_I 0x%02x / 0x%02x around it, STAT_GLBL 0x%02x, CNFG_GLBL 0x%02x) err %d\n",
           mv, b1, b2, st, gl, e);
    printk("[power] AMUX debug: P0.04 PIN_CNF 0x%08x (MCUSEL [30:28]), GPIO DIR 0x%08x\n", NRF_P0->PIN_CNF[4], NRF_P0->DIR);
    wr(REG_CNFG_CHG_I, chgI & 0xf0);
  }
#endif
#ifdef POWER_BATTERY
  // Battery voltage (hub #145): not in R_STATUS (Xiaomeng 12-04: dropped for now; the AMUX does not reach
  // P0.04 on the first two XM3 boards). Build with POWER_BATTERY to log it once a minute.
  k_work_schedule(&m_battery_work, K_SECONDS(2));
#endif
  printk("[power] button armed %s, LEDs: power = D%d, Bluetooth = D%d (%u.%u mA)\n", m_armed ? "now" : "after release",
         LED_POWER + 1, LED_BLE + 1, (LED_BRT + 1) / 10, (LED_BRT + 1) % 10);
}

#endif  // BOARD_V3
