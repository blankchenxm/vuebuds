/*
 * BLE central for up to two camera boards. The bridge, not the PC's Bluetooth stack, sets the
 * link: connection interval (from the PC's configure command, the same for both links),
 * 2M PHY, data length 251, ATT MTU 498, and it rejects the boards' own parameter requests
 * (fw_nrf5340 asks for 7.5-15 ms after 5 s). Connection events are extended while there is
 * radio time (CONFIG_BT_CTLR_SDC_CONN_EVENT_EXTEND_DEFAULT), so one link alone gets the whole
 * interval and two links share it.
 *
 * Connects one board at a time (one pending LE create at a time), reconnects after a drop.
 * Every data notification goes to the PC as a FRAME_NOTIFY frame from the BT RX thread; when
 * USB is slower than the radio that thread blocks, the controller runs out of RX buffers and
 * BLE flow control holds the board back (no packet is dropped).
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/sys/byteorder.h>
#include <bluetooth/hci_vs_sdc.h>
#include <hal/nrf_rtc.h>

#include "central.h"
#include "usb.h"

#define UUID_BASE(x) BT_UUID_128_ENCODE(0x47ea0000 | (x), 0xa0e4, 0x554e, 0x5282, 0x0afcd3246970)
static const struct bt_uuid_128 dataUuid = BT_UUID_INIT_128(UUID_BASE(0x1402));
static const struct bt_uuid_128 controlUuid = BT_UUID_INIT_128(UUID_BASE(0x1403));

#define CONNECT_TIMEOUT_10MS 300  // give up one connect attempt after 3 s, try the next slot
#define SUPERVISION_TIMEOUT_10MS 400

typedef struct {
  bool used;
  bt_addr_le_t addr;
  struct bt_conn *conn;
  bool connected;
  bool ready;
  uint16_t dataHandle, controlHandle;
  struct bt_gatt_discover_params disc;
  struct bt_gatt_discover_params cccDisc;
  struct bt_gatt_subscribe_params sub;
  bool subscribed;  // sub is in the host's subscription list (until its notify(NULL))
  struct k_work resub;  // subscribe on the current link once the previous link's sub is gone
  struct bt_gatt_exchange_params mtu;
  struct k_work setup;  // PHY, data length, MTU, discovery: off the BT RX thread
  uint32_t packets, bytes;  // notifications since the last stats line
  // Latest connection anchor point on the bridge's controller clock (time sync, plan E).
  bool anchorValid;
  uint64_t anchorUs;
  uint16_t anchorCounter;
  bool clockChecked;
  // INTERFACES D3 (Alif boards): 0xBE / 'A' writes timed right after an anchor report.
  struct k_work_delayable anchored;
  uint64_t lastWriteUs;     // bridge time of this bridge's last other write to the link
  uint64_t lastNotifyUs;    // bridge time of the board's last notification
  uint64_t nextAnchorRefUs;  // next 0xBE due (bridge time)
  bool tokenPending;        // 'A' from the PC: 0xBB <token> in a known event
  uint32_t token;
} slot_t;

static slot_t slots[CENTRAL_SLOTS];
static uint16_t interval = 12;  // 15 ms until the PC configures it
static bool connecting;
static K_MUTEX_DEFINE(lock);
static struct k_spinlock anchorLock;

#define CMD_TIME_REFERENCE 0xB5  // fw_nrf5340/src/timesync.h
#define REFERENCE_PERIOD_S 5
#define CMD_ANCHOR 0xBE          // INTERFACES D3: [cmd][anchor us u64] = "this packet goes out at this anchor"
#define CMD_TIME 0xBB            // INTERFACES C2: [cmd][token u32] -> R_TIME
#define ANCHOR_REF_PERIOD_US 1000000u
/* hub #307 E6: no 0xBE while the board is sending (a notification less than this long ago). A write arriving
 * while an Alif board streams sometimes stops its ROM controller for good: with 0xBE once a second 3-7 such
 * stalls per board in 5 min of two-board streaming, without it 0 (12-17). The board keeps its fit meanwhile. */
#define ANCHOR_REF_QUIET_US 200000u
#define ANCHORED_AFTER_US 1000u   // write at least this long after the anchor report's event ...
#define ANCHORED_BEFORE_US 3000u  // ... and at least this long before the next event

static void connectNext(struct k_work *work);
static void scheduleReference(void);
static void clockCheck(int i);
static void anchoredSend(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(connectWork, connectNext);

static void text(int slot, const char *fmt, ...)
{
  char buf[120];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintk(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  n = MIN(n, (int)sizeof(buf) - 1);
  printk("[bridge] slot %d: %s\n", slot, buf);
  usbSendFrame(FRAME_TEXT, slot < 0 ? 0xFF : slot, buf, n);
}

static int slotOf(struct bt_conn *conn)
{
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if (slots[i].conn == conn) {
      return i;
    }
  }
  return -1;
}

static void sendEvent(int i, uint8_t state, uint8_t reason)
{
  central_event_t ev = {.state = state, .addr_type = slots[i].addr.type, .reason = reason};
  memcpy(ev.addr, slots[i].addr.a.val, 6);
  struct bt_conn_info info;
  if (slots[i].conn && slots[i].connected && bt_conn_get_info(slots[i].conn, &info) == 0) {
    ev.interval_1250us = info.le.interval_us / 1250;
    ev.tx_phy = info.le.phy->tx_phy == BT_GAP_LE_PHY_2M ? 2 : 1;
    ev.rx_phy = info.le.phy->rx_phy == BT_GAP_LE_PHY_2M ? 2 : 1;
    ev.tx_len = info.le.data_len->tx_max_len;
    ev.rx_len = info.le.data_len->rx_max_len;
    ev.mtu = bt_gatt_get_mtu(slots[i].conn);
  }
  usbSendFrame(FRAME_EVENT, i, &ev, sizeof(ev));
}

/* ---- notifications, discovery ---- */

static uint8_t onNotify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params, const void *data,
                        uint16_t length)
{
  slot_t *s = CONTAINER_OF(params, slot_t, sub);
  int i = s - slots;
  if (data == NULL) {
    // The host removed this subscription. Normally that is the link going away, but after a link
    // loss (board reset, supervision timeout) it was also seen right after the board's new link
    // had subscribed (2026-11-19: 0.01 s after "ready", 1 of 12 reconnects); the PC then got
    // no more notifications from that board. The host keeps subscriptions per peer address,
    // so this is most likely the previous link's cleanup. Subscribe again on the current link.
    bool current = s->connected && s->conn == conn;
    s->subscribed = false;
    text(i, "notifications off%s", current ? "" : " (previous link)");
    if (s->connected) {
      k_work_submit(&s->resub);
    }
    return BT_GATT_ITER_STOP;
  }
  s->packets++;
  s->bytes += length;
  centralNowUs(&s->lastNotifyUs);
  usbSendFrame(FRAME_NOTIFY, i, data, length);
  return BT_GATT_ITER_CONTINUE;
}

// The CCC write is done: the board sends notifications from now on (until then a reply to a
// command written right after "ready" was lost, hub #68: R_NONE 5 right after a reconnect).
static void onSubscribed(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params)
{
  slot_t *s = CONTAINER_OF(params, slot_t, sub);
  int i = s - slots;
  if (err) {
    text(i, "subscribe failed (CCC write 0x%02x)", err);
    return;
  }
  if (s->ready || !s->connected || s->conn != conn) {
    return;
  }
  s->ready = true;
  text(i, "ready: data 0x%04x, control 0x%04x", s->dataHandle, s->controlHandle);
  scheduleReference();
  sendEvent(i, CENTRAL_READY, 0);
}

static void subscribe(int i)
{
  slot_t *s = &slots[i];
  if (!s->dataHandle || !s->controlHandle) {
    text(i, "service not found (data 0x%04x, control 0x%04x)", s->dataHandle, s->controlHandle);
    bt_conn_disconnect(s->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    return;
  }
  if (s->subscribed) {
    // The previous link's subscription is still listed (same params): not ready yet; its
    // notify(NULL) submits resub.
    text(i, "waiting for the previous link's subscription to be removed");
    return;
  }
  memset(&s->sub, 0, sizeof(s->sub));
  s->sub.notify = onNotify;
  s->sub.subscribe = onSubscribed;
  s->sub.value = BT_GATT_CCC_NOTIFY;
  s->sub.value_handle = s->dataHandle;
  s->sub.ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
  s->sub.end_handle = s->controlHandle;  // the data CCC sits between the two characteristics
  s->sub.disc_params = &s->cccDisc;
  int err = bt_gatt_subscribe(s->conn, &s->sub);
  if (err) {
    text(i, "subscribe failed (%d)", err);
    return;
  }
  s->subscribed = true;  // ready once the CCC write is done (onSubscribed)
}

static void resubscribe(struct k_work *work)
{
  slot_t *s = CONTAINER_OF(work, slot_t, resub);
  // Only once discovery has found the handles; until then onDiscover subscribes.
  if (s->conn && s->connected && s->dataHandle && s->controlHandle && !s->subscribed) {
    s->ready = false;
    subscribe(s - slots);
  }
}

static uint8_t onDiscover(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                          struct bt_gatt_discover_params *params)
{
  slot_t *s = CONTAINER_OF(params, slot_t, disc);
  if (attr == NULL) {
    subscribe(s - slots);
    return BT_GATT_ITER_STOP;
  }
  const struct bt_gatt_chrc *chrc = attr->user_data;
  if (bt_uuid_cmp(chrc->uuid, &dataUuid.uuid) == 0) {
    s->dataHandle = chrc->value_handle;
  } else if (bt_uuid_cmp(chrc->uuid, &controlUuid.uuid) == 0) {
    s->controlHandle = chrc->value_handle;
  }
  return BT_GATT_ITER_CONTINUE;
}

static void onMtu(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
  int i = slotOf(conn);
  if (i < 0) {
    return;
  }
  text(i, "MTU %u%s", bt_gatt_get_mtu(conn), err ? " (exchange failed)" : "");
  slot_t *s = &slots[i];
  memset(&s->disc, 0, sizeof(s->disc));
  s->disc.func = onDiscover;
  s->disc.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
  s->disc.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
  s->disc.type = BT_GATT_DISCOVER_CHARACTERISTIC;
  int e = bt_gatt_discover(conn, &s->disc);
  if (e) {
    text(i, "discovery failed (%d)", e);
  }
}

/* ---- time sync (plan E, as nrf/samples/bluetooth/conn_time_sync) ---- */

/* Controller anchor point reports: one per connection event and link. */
static bool onVendorEvent(struct net_buf_simple *buf)
{
  uint8_t *code = net_buf_simple_pull_mem(buf, sizeof(*code));
  if (*code != SDC_HCI_SUBEVENT_VS_CONN_ANCHOR_POINT_UPDATE_REPORT) {
    return false;
  }
  const sdc_hci_subevent_vs_conn_anchor_point_update_report_t *evt = (const void *)buf->data;
  struct bt_conn *conn = bt_hci_conn_lookup_handle(evt->conn_handle);
  if (conn == NULL) {
    return true;
  }
  int i = slotOf(conn);
  bt_conn_unref(conn);
  if (i >= 0) {
    k_spinlock_key_t key = k_spin_lock(&anchorLock);
    slots[i].anchorValid = true;
    slots[i].anchorUs = evt->anchor_point_us;
    slots[i].anchorCounter = evt->event_counter;
    k_spin_unlock(&anchorLock, key);
    if (slots[i].ready && (slots[i].tokenPending || (evt->anchor_point_us >= slots[i].nextAnchorRefUs &&
                                                     evt->anchor_point_us >= slots[i].lastNotifyUs +
                                                                             ANCHOR_REF_QUIET_US))) {
      k_work_schedule(&slots[i].anchored, K_NO_WAIT);
    }
  }
  return true;
}

/* [cmd][anchor us u64][event counter u16] (+ [T u64] for timed commands) */
static int writeTimed(int i, uint8_t cmd, const uint64_t *t_us)
{
  slot_t *s = &slots[i];
  uint8_t msg[19];
  k_spinlock_key_t key = k_spin_lock(&anchorLock);
  bool valid = s->anchorValid;
  msg[0] = cmd;
  sys_put_le64(s->anchorUs, &msg[1]);
  sys_put_le16(s->anchorCounter, &msg[9]);
  k_spin_unlock(&anchorLock, key);
  if (!valid || !s->ready || !s->conn) {
    return -EAGAIN;
  }
  size_t len = 11;
  if (t_us) {
    sys_put_le64(*t_us, &msg[11]);
    len = 19;
  }
  centralNowUs(&s->lastWriteUs);
  return bt_gatt_write_without_response(s->conn, s->controlHandle, msg, len, false);
}

/* References keep the boards' mapping fresh (event counters wrap after 65536 events). */
static void sendReferences(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(referenceWork, sendReferences);
static void sendReferences(struct k_work *work)
{
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if (slots[i].ready) {
      /* hub #307 E6: not to the Alif boards (public address; the nRF boards use random static ones). They
       * ignore 0xB5 (bridge time from 0xBE), and a write arriving while one sends notifications sometimes
       * stops its ROM controller: with 0xB5 every 5 s 1 such stall in 10 min of two-board ring + fetch,
       * without it 0 in 20 min (12-17). */
      if (slots[i].addr.type != BT_ADDR_LE_PUBLIC) {
        writeTimed(i, CMD_TIME_REFERENCE, NULL);
      }
      if (!slots[i].clockChecked) {
        slots[i].clockChecked = true;
        clockCheck(i);
      }
    }
  }
  k_work_reschedule(&referenceWork, K_SECONDS(REFERENCE_PERIOD_S));
}

static void scheduleReference(void)
{
  k_work_reschedule(&referenceWork, K_MSEC(200));  // after a couple of anchor reports
}

/* ---- connection management ---- */

static void connectNext(struct k_work *work)
{
  k_mutex_lock(&lock, K_FOREVER);
  if (!connecting) {
    for (int i = 0; i < CENTRAL_SLOTS; i++) {
      slot_t *s = &slots[i];
      if (!s->used || s->conn) {
        continue;
      }
      struct bt_conn_le_create_param create =
          BT_CONN_LE_CREATE_PARAM_INIT(BT_CONN_LE_OPT_NONE, BT_GAP_SCAN_FAST_INTERVAL, BT_GAP_SCAN_FAST_INTERVAL);
      create.timeout = CONNECT_TIMEOUT_10MS;
      struct bt_le_conn_param param = BT_LE_CONN_PARAM_INIT(interval, interval, 0, SUPERVISION_TIMEOUT_10MS);
      int err = bt_conn_le_create(&s->addr, &create, &param, &s->conn);
      if (err) {
        s->conn = NULL;
        text(i, "connect failed to start (%d)", err);
        k_work_reschedule(&connectWork, K_MSEC(500));
      } else {
        connecting = true;
      }
      break;
    }
  }
  k_mutex_unlock(&lock);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
  k_mutex_lock(&lock, K_FOREVER);
  int i = slotOf(conn);
  connecting = false;
  if (i < 0) {
    k_mutex_unlock(&lock);
    return;
  }
  slot_t *s = &slots[i];
  if (err) {
    // 0x02 (unknown connection id): the 3 s attempt timed out; the board is off or busy.
    bt_conn_unref(s->conn);
    s->conn = NULL;
    k_mutex_unlock(&lock);
    k_work_reschedule(&connectWork, K_MSEC(100));
    return;
  }
  s->connected = true;
  s->dataHandle = s->controlHandle = 0;
  k_mutex_unlock(&lock);

  char addr[BT_ADDR_LE_STR_LEN];
  bt_addr_le_to_str(&s->addr, addr, sizeof(addr));
  text(i, "connected %s", addr);
  sendEvent(i, CENTRAL_CONNECTED, 0);

  // These wait for HCI command completions, which the BT RX thread (running this callback)
  // delivers: calling them here deadlocks ("Controller unresponsive" assert).
  k_work_submit(&s->setup);
}

static void setupLink(struct k_work *work)
{
  slot_t *s = CONTAINER_OF(work, slot_t, setup);
  struct bt_conn *conn = s->conn;
  if (!conn || !s->connected) {
    return;
  }
  int i = s - slots;
  int err = bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M);
  if (err) {
    text(i, "PHY update failed (%d)", err);
  }
  err = bt_conn_le_data_len_update(conn, BT_LE_DATA_LEN_PARAM_MAX);
  if (err) {
    text(i, "data length update failed (%d)", err);
  }
  s->mtu.func = onMtu;
  if (bt_gatt_exchange_mtu(conn, &s->mtu) != 0) {
    onMtu(conn, 0, &s->mtu);  // the board already exchanged it
  }
  k_work_reschedule(&connectWork, K_NO_WAIT);  // next slot
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
  k_mutex_lock(&lock, K_FOREVER);
  int i = slotOf(conn);
  if (i < 0) {
    k_mutex_unlock(&lock);
    return;
  }
  slot_t *s = &slots[i];
  s->connected = false;
  s->ready = false;
  s->clockChecked = false;
  k_spinlock_key_t akey = k_spin_lock(&anchorLock);
  s->anchorValid = false;
  k_spin_unlock(&anchorLock, akey);
  bt_conn_unref(s->conn);
  s->conn = NULL;
  k_mutex_unlock(&lock);
  text(i, "disconnected (0x%02x)", reason);
  sendEvent(i, CENTRAL_DISCONNECTED, reason);
  k_work_reschedule(&connectWork, K_MSEC(300));  // the board reboots on disconnect (~1 s)
}

static bool paramRequest(struct bt_conn *conn, struct bt_le_conn_param *param)
{
  int i = slotOf(conn);
  if (param->interval_min <= interval && interval <= param->interval_max) {
    param->interval_min = param->interval_max = interval;  // keep ours
    return true;
  }
  text(i, "rejected parameter request %u-%u (keeping %u)", param->interval_min, param->interval_max, interval);
  return false;
}

static void paramUpdated(struct bt_conn *conn, uint16_t itv, uint16_t latency, uint16_t timeout)
{
  int i = slotOf(conn);
  if (i >= 0) {
    text(i, "interval %u.%02u ms, latency %u", itv * 125 / 100, (itv * 125) % 100, latency);
    sendEvent(i, CENTRAL_UPDATED, 0);
  }
}

static void phyUpdated(struct bt_conn *conn, struct bt_conn_le_phy_info *phy)
{
  int i = slotOf(conn);
  if (i >= 0) {
    text(i, "PHY tx %u rx %u", phy->tx_phy, phy->rx_phy);
    sendEvent(i, CENTRAL_UPDATED, 0);
  }
}

static void dataLenUpdated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
  int i = slotOf(conn);
  if (i >= 0) {
    text(i, "data length tx %u rx %u", info->tx_max_len, info->rx_max_len);
    sendEvent(i, CENTRAL_UPDATED, 0);
  }
}

BT_CONN_CB_DEFINE(connCallbacks) = {
  .connected = connected,
  .disconnected = disconnected,
  .le_param_req = paramRequest,
  .le_param_updated = paramUpdated,
  .le_phy_updated = phyUpdated,
  .le_data_len_updated = dataLenUpdated,
};

/* RTT only: notifications per second per slot; CPU load with -Dfw_bridge_CONFIG_SCHED_THREAD_USAGE_ALL=y
 * -Dfw_bridge_CONFIG_THREAD_RUNTIME_STATS=y (excludes the controller's zero-latency interrupts). */
static void stats(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(statsWork, stats);
static void stats(struct k_work *work)
{
  uint64_t unused;
  centralNowUs(&unused);  // counts RTC0 wraps
#ifdef CONFIG_SCHED_THREAD_USAGE_ALL
  static uint64_t lastAll, lastIdle;
  k_thread_runtime_stats_t all;
  k_thread_runtime_stats_all_get(&all);
  uint64_t dAll = all.total_cycles - lastAll, dIdle = all.idle_cycles - lastIdle;
  lastAll = all.total_cycles;
  lastIdle = all.idle_cycles;
  if (dAll + dIdle) {
    printk("[bridge] CPU busy %u%%\n", (uint32_t)(100 * dAll / (dAll + dIdle)));
  }
#endif
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if (slots[i].packets) {
      printk("[bridge] slot %d: %u packets/s, %u KB/s\n", i, slots[i].packets, slots[i].bytes / 1024);
      slots[i].packets = slots[i].bytes = 0;
    }
  }
  k_work_reschedule(&statsWork, K_SECONDS(1));
}

/* ---- API ---- */

void centralInit(void)
{
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    k_work_init(&slots[i].setup, setupLink);
    k_work_init(&slots[i].resub, resubscribe);
    k_work_init_delayable(&slots[i].anchored, anchoredSend);
  }
  int err = bt_enable(NULL);
  printk("[bridge] Bluetooth %s (%d)\n", err ? "failed" : "on", err);
  bt_hci_register_vnd_evt_cb(onVendorEvent);
  sdc_hci_cmd_vs_conn_anchor_point_update_event_report_enable_t enable = {.enable = true};
  err = hci_vs_sdc_conn_anchor_point_update_event_report_enable(&enable);
  printk("[bridge] anchor point reports %s (%d)\n", err ? "failed" : "on", err);
  k_work_reschedule(&statsWork, K_SECONDS(1));
}

void centralConfigure(const bt_addr_le_t *addrs, uint8_t count, uint16_t interval_1250us)
{
  k_mutex_lock(&lock, K_FOREVER);
  bool changed = interval_1250us && interval_1250us != interval;
  if (interval_1250us) {
    interval = interval_1250us;
  }
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    slot_t *s = &slots[i];
    bool want = i < count;
    if (want && s->used && bt_addr_le_eq(&s->addr, &addrs[i])) {
      if (changed && s->conn && s->connected) {
        struct bt_le_conn_param p = BT_LE_CONN_PARAM_INIT(interval, interval, 0, SUPERVISION_TIMEOUT_10MS);
        bt_conn_le_param_update(s->conn, &p);
      }
      // Kept link: tell the (possibly new) PC session where it stands.
      if (s->connected) {
        sendEvent(i, s->ready ? CENTRAL_READY : CENTRAL_CONNECTED, 0);
      }
      continue;
    }
    if (s->conn) {
      bt_conn_disconnect(s->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);  // slot freed in disconnected()
    }
    s->used = want;
    if (want) {
      bt_addr_le_copy(&s->addr, &addrs[i]);
    }
  }
  k_mutex_unlock(&lock);
  k_work_reschedule(&connectWork, K_NO_WAIT);
}

void centralWrite(uint8_t mask, const uint8_t *data, uint16_t len)
{
  // Back to back: each write goes out at its own link's next connection event.
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if (!(mask & BIT(i))) {
      continue;
    }
    slot_t *s = &slots[i];
    int8_t err = -ENOTCONN;
    if (s->conn && s->connected && s->controlHandle) {
      centralNowUs(&s->lastWriteUs);
      err = bt_gatt_write_without_response(s->conn, s->controlHandle, data, len, false);
    }
    usbSendFrame(FRAME_WRITE, i, &err, 1);
  }
}

void centralTimedWrite(uint8_t mask, uint16_t delay_ms, uint8_t cmd)
{
  // One bridge time T for every link: the newest anchor point plus the delay.
  uint64_t base = 0;
  k_spinlock_key_t key = k_spin_lock(&anchorLock);
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if ((mask & BIT(i)) && slots[i].anchorValid) {
      base = MAX(base, slots[i].anchorUs);
    }
  }
  k_spin_unlock(&anchorLock, key);
  uint64_t t_us = base + (uint64_t)delay_ms * 1000;
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if (mask & BIT(i)) {
      int8_t err = base ? writeTimed(i, cmd, &t_us) : -EAGAIN;
      usbSendFrame(FRAME_WRITE, i, &err, 1);
    }
  }
  uint8_t msg[9] = {cmd};
  sys_put_le64(base ? t_us : 0, &msg[1]);
  usbSendFrame(FRAME_TIMED, 0xFF, msg, sizeof(msg));  // T in us (0: no anchor, nothing sent)
  text(-1, "timed 0x%02x at %u.%03u ms (bridge clock)", cmd, (uint32_t)(t_us / 1000), (uint32_t)(t_us % 1000));
}

/* Bridge time = the controller clock: RTC0 (32768 Hz, 24 bits = 512 s, owned by MPSL; reading
 * it is harmless), extended here by counting its wraps. stats() reads it every second, so no
 * wrap is missed, with or without a board connected. Call with anchorLock held. */
static uint32_t rtcLast, rtcEpochs;
static uint64_t rtcTicks(void)
{
  uint32_t t = nrf_rtc_counter_get(NRF_RTC0);
  if (t < rtcLast) {
    rtcEpochs++;
  }
  rtcLast = t;
  return ((uint64_t)rtcEpochs << 24) | t;
}

bool centralNowUs(uint64_t *us)
{
  k_spinlock_key_t key = k_spin_lock(&anchorLock);
  uint64_t ticks = rtcTicks();
  k_spin_unlock(&anchorLock, key);
  *us = ticks * 15625u / 512u;
  return true;
}

/* INTERFACES D3: one write that goes out as the bridge's first packet of the next connection event, whose
 * anchor (newest anchor + one interval) is then known: 'A' (0xBB <token>, reply FRAME_ANCHORED to the PC)
 * or the once-a-second 0xBE <anchor>. Runs from the anchor report; waits until ANCHORED_AFTER_US after the
 * anchor, gives up for this event when less than ANCHORED_BEFORE_US is left or when another write of this
 * bridge went out after the anchor (it would go first), and tries again at the next report. */
static void anchoredSend(struct k_work *work)
{
  slot_t *s = CONTAINER_OF(k_work_delayable_from_work(work), slot_t, anchored);
  int i = s - slots;
  k_spinlock_key_t key = k_spin_lock(&anchorLock);
  bool valid = s->anchorValid;
  uint64_t anchor = s->anchorUs;
  k_spin_unlock(&anchorLock, key);
  uint64_t now;
  centralNowUs(&now);
  uint32_t interval_us = interval * 1250u;
  if (!valid || !s->ready || !s->conn || now < anchor) {
    return;
  }
  uint64_t since = now - anchor;
  if (since < ANCHORED_AFTER_US) {
    k_work_schedule(&s->anchored, K_USEC(ANCHORED_AFTER_US - since));
    return;
  }
  if (since + ANCHORED_BEFORE_US > interval_us || s->lastWriteUs + 500 > anchor) {
    return;  // the next report tries again
  }
  uint64_t at = anchor + interval_us;
  uint8_t msg[9];
  int err;
  if (s->tokenPending) {
    s->tokenPending = false;
    msg[0] = CMD_TIME;
    sys_put_le32(s->token, &msg[1]);
    err = bt_gatt_write_without_response(s->conn, s->controlHandle, msg, 5, false);
    uint8_t reply[13];
    sys_put_le32(s->token, &reply[0]);
    sys_put_le64(err ? 0 : at, &reply[4]);
    reply[12] = err == 0;
    usbSendFrame(FRAME_ANCHORED, i, reply, sizeof(reply));
  } else {
    msg[0] = CMD_ANCHOR;
    sys_put_le64(at, &msg[1]);
    err = bt_gatt_write_without_response(s->conn, s->controlHandle, msg, 9, false);
    s->nextAnchorRefUs = now + ANCHOR_REF_PERIOD_US;
  }
}

void centralAnchoredTime(uint8_t slot, uint32_t token)
{
  if (slot >= CENTRAL_SLOTS || !slots[slot].ready) {
    uint8_t reply[13] = {0};
    sys_put_le32(token, &reply[0]);
    usbSendFrame(FRAME_ANCHORED, slot, reply, sizeof(reply));
    return;
  }
  slots[slot].token = token;
  slots[slot].tokenPending = true;  // sent after the next anchor report
}

/* Once per link: the RTC-based bridge time must sit just after the newest anchor point. */
static void clockCheck(int i)
{
  uint64_t now;
  centralNowUs(&now);
  k_spinlock_key_t key = k_spin_lock(&anchorLock);
  bool valid = slots[i].anchorValid;
  uint64_t anchor = slots[i].anchorUs;
  k_spin_unlock(&anchorLock, key);
  if (valid) {
    text(i, "clock check: bridge time - newest anchor = %d us", (int32_t)(now - anchor));
  }
}

void centralTimeReply(uint32_t token)
{
  uint8_t msg[13];
  uint64_t now;
  bool ok = centralNowUs(&now);
  sys_put_le32(token, &msg[0]);
  sys_put_le64(now, &msg[4]);
  msg[12] = ok;
  usbSendFrame(FRAME_TIME, 0xFF, msg, sizeof(msg));
}

void centralDisconnect(uint8_t mask)
{
  for (int i = 0; i < CENTRAL_SLOTS; i++) {
    if ((mask & BIT(i)) && slots[i].conn) {
      bt_conn_disconnect(slots[i].conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    }
  }
}

/* hub #277: the browser test page (net.c) waits for both links before it starts the stream. */
bool centralIsReady(uint8_t slot)
{
  return slot < CENTRAL_SLOTS && slots[slot].ready;
}
