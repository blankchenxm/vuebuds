/*
 * BLE peripheral "mustard" on Zephyr, same protocol as fw/ble_manager.c + fw/ble_cus.c:
 *   service 47ea1400-a0e4-554e-5282-0afcd3246970
 *   data    ...1402  notify: [seq, flags, payload...], flags bit0 = start of frame; fw/'s
 *                   start-of-frame payload begins with width, height (uint16 LE each); here
 *                   flags bit1 is set and it begins with ble_frame_header_t (v2, ble.h)
 *   control ...1403  write 0xB1: start the camera stream (read / notify, 1 byte)
 *                    write 0xB2: take one picture (not in fw/; see snapshot.h)
 *                    longer writes (0xB3 ...): commands for the main thread (image.c, ringcmd.c)
 *   data packets with flags bit2 are M2 replies [seq, 0x04, type, ...] (ringcmd.h)
 * A disconnect no longer reboots the chip (fw/ did; hub #124, INTERFACES C2 "断线不重启"): the
 * board advertises again and keeps its ring, clock and index; 0xBC reboots it on request.
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/crypto.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "nrf_log.h"
#include "event.h"
#include "timers.h"
#include "ble.h"
#include "power.h"
#include "timesync.h"

#define ADV_INTERVAL 300  // 187.5 ms in 0.625 ms units, as fw/main.h APP_ADV_INTERVAL
#define PACKET_FLAG_START_OF_FRAME 0x01
#define PACKET_FLAG_HEADER_V2 0x02
#define PACKET_FLAG_REPLY 0x04  // M2 reply packet (R_STATUS ..., ble.h)
#define CMD_STREAM_START 0xB1
#define CMD_STREAM_STOP 0xB0
#define CMD_SNAPSHOT 0xB2
#define CMD_TIME 0xBB  // R_TIME (ringcmd.h): stamped here, on the BT RX thread
#define CMD_ANCHOR 0xBE  // INTERFACES D3: bridge -> Alif board, stamped like 0xBB; nRF boards ignore it
#define NOTIFY_IN_FLIGHT CONFIG_BT_ATT_TX_COUNT
#define NOTIFY_WAIT_MS 2000  // no notification completed for this long: give up the frame

#define UUID_BASE(x) BT_UUID_128_ENCODE(0x47ea0000 | (x), 0xa0e4, 0x554e, 0x5282, 0x0afcd3246970)
static const struct bt_uuid_128 serviceUuid = BT_UUID_INIT_128(UUID_BASE(0x1400));
static const struct bt_uuid_128 dataUuid = BT_UUID_INIT_128(UUID_BASE(0x1402));
static const struct bt_uuid_128 controlUuid = BT_UUID_INIT_128(UUID_BASE(0x1403));

static struct bt_conn *currentConn;
// Connection interval in use (1.25 ms units, 0: not connected). Read over J-Link after a power
// measurement (hub #134: macOS does not report it and RTT is not read while measuring).
volatile uint16_t bleConnIntervalUnits;
static atomic_t m_connections;   // connections since boot; the current one's number while connected
static volatile uint32_t m_connId;  // 0 while disconnected
static void (*bleTimeRequestHook)(uint32_t token, uint64_t rx_us);  // 0xBB (ringcmd.c)
static void (*bleAnchorHook)(uint64_t anchor_us, uint64_t rx_us);     // 0xBE (fw_alif timesync_alif.c)
static bool (*m_priorityPending)(void);  // R_TIME waiting (ringcmd.c): sent between a frame's packets
static void (*m_prioritySend)(void);
static uint8_t controlValue;
static uint8_t sequenceNumber;
static uint8_t packet[CONFIG_BT_L2CAP_TX_MTU];
K_SEM_DEFINE(notifySlots, NOTIFY_IN_FLIGHT, NOTIFY_IN_FLIGHT);
BUILD_ASSERT(sizeof(ble_frame_header_t) == 22, "frame header v2 is 22 bytes (host/protocol.py HEADER_V2)");
K_MSGQ_DEFINE(commandQueue, sizeof(ble_command_t), 8, 4);
// Data notifications come from the main thread (stream, pictures) and the ring sender thread
// (ringcmd.c): one frame's packets go out back to back, replies between frames (recursive).
K_MUTEX_DEFINE(txLock);

static void dataCccChanged(const struct bt_gatt_attr *attr, uint16_t value)
{
  if (value & BT_GATT_CCC_NOTIFY) {
    eventQueuePush(EVENT_BLE_DATA_STREAM_START);
  } else {
    eventQueuePush(EVENT_BLE_DATA_STREAM_STOP);
  }
}

static ssize_t controlRead(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, uint16_t len,
                           uint16_t offset)
{
  return bt_gatt_attr_read(conn, attr, buf, len, offset, &controlValue, sizeof(controlValue));
}

static ssize_t controlWrite(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
                            uint16_t offset, uint8_t flags)
{
  uint64_t rx_us = timesyncLocalUs();  // first: the time a 0xBB arrived (INTERFACES C2 R_TIME)
  if (offset != 0 || len < 1 || len > BLE_COMMAND_MAX) {
    return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
  }
  uint8_t cmd = *(const uint8_t *)buf;
  if (cmd == CMD_TIME) {
    if (len >= 5 && bleTimeRequestHook) {
      bleTimeRequestHook(sys_get_le32((const uint8_t *)buf + 1), rx_us);
    }
    return len;  // not logged: hosts ask hundreds of times
  }
  if (cmd == CMD_ANCHOR) {
    if (len >= 9 && bleAnchorHook) {
      bleAnchorHook(sys_get_le64((const uint8_t *)buf + 1), rx_us);
    }
    return len;  // the bridge sends it every second; not set on the nRF boards (plan E): ignored
  }
  NRF_LOG_INFO("writing to 1403 0x%02x (%u bytes)", cmd, len);
  if (len > 1 || (cmd != CMD_STREAM_START && cmd != CMD_SNAPSHOT && cmd != CMD_STREAM_STOP)) {
    ble_command_t c = {.len = len};
    memcpy(c.data, buf, len);
    if (k_msgq_put(&commandQueue, &c, K_NO_WAIT) == 0) {
      eventQueuePush(EVENT_BLE_COMMAND);
    }
  } else if (cmd == CMD_STREAM_START) {
    eventQueuePush(EVENT_CAMERA_STREAM_START);
  } else if (cmd == CMD_SNAPSHOT) {
    eventQueuePush(EVENT_CAMERA_SNAPSHOT);
  }
  // 0xB0 (stream stop) did nothing in fw/ either; the audio / timesync commands are not ported.
  return len;
}

static void controlCccChanged(const struct bt_gatt_attr *attr, uint16_t value) {}

BT_GATT_SERVICE_DEFINE(mustardService,
  BT_GATT_PRIMARY_SERVICE(&serviceUuid),
  BT_GATT_CHARACTERISTIC(&dataUuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
  BT_GATT_CCC(dataCccChanged, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
  BT_GATT_CHARACTERISTIC(&controlUuid.uuid,
                         BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_NOTIFY,
                         BT_GATT_PERM_READ | BT_GATT_PERM_WRITE, controlRead, controlWrite, NULL),
  BT_GATT_CCC(controlCccChanged, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

#define DATA_ATTR (&mustardService.attrs[2])
#define CONTROL_ATTR (&mustardService.attrs[5])

// V3 boards name their side (INTERFACES C2, hub PR #128): "mustardL" / "mustardR", in the
// advertising packet itself (31 bytes: flags 3 + name 10 + 128-bit UUID 18) and as the GATT device
// name. Set by the image (V3L / V3R), not at run time. The DK stays "mustard".
#ifdef BOARD_V3
#define ADV_NAME CONFIG_BT_DEVICE_NAME BOARD_SIDE
#else
#define ADV_NAME CONFIG_BT_DEVICE_NAME
#endif

static const struct bt_data advData[] = {
  BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
  BT_DATA(BT_DATA_NAME_COMPLETE, ADV_NAME, sizeof(ADV_NAME) - 1),
  BT_DATA_BYTES(BT_DATA_UUID128_ALL, UUID_BASE(0x1400)),
};

#ifdef CONN_INTERVAL_MS
/* Build option (hub #134 M8, power measurements only): ask the central for this connection interval.
 * Apple's accessory rules want max >= min + 15 ms; the supervision timeout is 6 s. */
static void requestInterval(struct k_work *work)
{
  struct bt_conn *conn = currentConn;
  if (!conn) {
    return;
  }
  uint16_t min = (uint16_t)(CONN_INTERVAL_MS * 4 / 5), max = (uint16_t)((CONN_INTERVAL_MS + 15) * 4 / 5);
  struct bt_le_conn_param p = BT_LE_CONN_PARAM_INIT(min, max, 0, 600);
  int err = bt_conn_le_param_update(conn, &p);
  NRF_LOG_RAW_INFO("%08d [ble] asked for interval %u-%u ms (%d)\n", systemTimeGetMs(), CONN_INTERVAL_MS,
                   CONN_INTERVAL_MS + 15, err);
}
static K_WORK_DELAYABLE_DEFINE(intervalWork, requestInterval);
#endif

static void mtuExchanged(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
  NRF_LOG_INFO("ATT MTU exchange %s, MTU %u", err ? "failed" : "done", bt_gatt_get_mtu(conn));
}
static struct bt_gatt_exchange_params mtuParams = {.func = mtuExchanged};

static void connected(struct bt_conn *conn, uint8_t err)
{
  if (err) {
    NRF_LOG_RAW_INFO("%08d [ble] connection failed (0x%02x)\n", systemTimeGetMs(), err);
    return;
  }
  currentConn = bt_conn_ref(conn);
  // Notifications still in the stack when the last link dropped may never complete: start full.
  k_sem_reset(&notifySlots);
  for (int i = 0; i < NOTIFY_IN_FLIGHT; i++) {
    k_sem_give(&notifySlots);
  }
  m_connId = (uint32_t)atomic_inc(&m_connections) + 1;
  NRF_LOG_RAW_INFO("%08d [ble] connected (connection %u since boot)\n", systemTimeGetMs(), m_connId);
  powerConnected(true);  // Bluetooth LED (V3, hub #145)
  bt_gatt_exchange_mtu(conn, &mtuParams);  // like nrf_ble_gatt: ask for the largest MTU (498, prj.conf)
  struct bt_conn_info info;
  if (bt_conn_get_info(conn, &info) == 0) {
#ifdef BLE_CONN_INFO_INTERVAL_UNITS
    bleConnIntervalUnits = info.le.interval;  // older Zephyr (fw_alif, sdk-alif v2.4.0): 1.25 ms units
#else
    bleConnIntervalUnits = (uint16_t)(info.le.interval_us / 1250);
#endif
  }
#ifdef CONN_INTERVAL_MS
  k_work_reschedule(&intervalWork, K_SECONDS(6));  // after the stack's own update (5 s)
#endif
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
  bleConnIntervalUnits = 0;
  NRF_LOG_RAW_INFO("%08d [ble] disconnected (0x%02x)\n", systemTimeGetMs(), reason);
  powerConnected(false);
  m_connId = 0;  // a frame or reply still going out stops at its next packet
  timesyncDisconnected();
  if (currentConn) {
    bt_conn_unref(currentConn);
    currentConn = NULL;
  }
  eventQueuePush(EVENT_BLE_DISCONNECTED);
}

// Advertising does not resume by itself after a connection (Zephyr 4: BT_LE_ADV_OPT_CONN): start it
// again once the connection object is free.
static void advertise(void);
static void advertiseAgain(struct k_work *work)
{
  advertise();
}
static K_WORK_DEFINE(advertiseWork, advertiseAgain);

static void recycled(void)
{
  k_work_submit(&advertiseWork);
}

static void controlNotify(struct k_work *work)
{
  struct bt_conn *conn = currentConn;
  if (conn && bt_gatt_is_subscribed(conn, CONTROL_ATTR, BT_GATT_CCC_NOTIFY)) {
    bt_gatt_notify(conn, CONTROL_ATTR, &controlValue, sizeof(controlValue));
  }
}
static K_WORK_DEFINE(controlNotifyWork, controlNotify);

static void paramsUpdated(struct bt_conn *conn, uint16_t interval, uint16_t latency, uint16_t timeout)
{
  bleConnIntervalUnits = interval;
  // Same text as fw/ (min, max in ms; host/ble_bench.py parses it). Zephyr reports the one in use.
  NRF_LOG_INFO("Connection interval updated: %d, %d", (5 * interval) / 4, (5 * interval) / 4);
  // fw/ writes 0xFF to the control characteristic here (notified if enabled). Notified from
  // the system work queue: this callback runs on the BT RX thread, which must not block on a
  // TX buffer while a frame fills the queue.
  controlValue = 0xFF;
  k_work_submit(&controlNotifyWork);
}

static void dataLenUpdated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
  NRF_LOG_INFO("Data length updated to %u bytes.", info->tx_max_len);
}

static void phyUpdated(struct bt_conn *conn, struct bt_conn_le_phy_info *info)
{
  NRF_LOG_INFO("PHY updated: tx %u, rx %u", info->tx_phy, info->rx_phy);
}

BT_CONN_CB_DEFINE(connCallbacks) = {
  .connected = connected,
  .disconnected = disconnected,
  .le_param_updated = paramsUpdated,
  .le_data_len_updated = dataLenUpdated,
  .le_phy_updated = phyUpdated,
  .recycled = recycled,
};

static void advertise(void)
{
  int err = bt_le_adv_start(BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, ADV_INTERVAL, ADV_INTERVAL, NULL), advData,
                            ARRAY_SIZE(advData), NULL, 0);
  if (err && err != -EALREADY) {
    NRF_LOG_RAW_INFO("%08d [ble] advertising failed (%d)\n", systemTimeGetMs(), err);
  } else {
    NRF_LOG_RAW_INFO("%08d [ble] advertising\n", systemTimeGetMs());
  }
}

void bleInit(void)
{
  int err = bt_enable(NULL);
#ifdef BOARD_V3
  if (!err) {
    bt_set_name(ADV_NAME);  // GATT device name (0x2A00) = the advertised name
  }
#endif
  if (err) {
    NRF_LOG_RAW_INFO("[ble] bt_enable failed (%d)\n", err);
    return;
  }
  timesyncBleReady();
  uint8_t generation = 0;
  bt_rand(&generation, sizeof(generation));  // INTERFACES C2: the clock generation starts random
  timesyncSetGeneration(generation);
  bt_addr_le_t addr;
  size_t count = 1;
  bt_id_get(&addr, &count);
  char str[BT_ADDR_LE_STR_LEN];
  bt_addr_le_to_str(&addr, str, sizeof(str));
  NRF_LOG_RAW_INFO("%08d [ble] address -> %s, clock generation %u\n", systemTimeGetMs(), str, generation);
  advertise();
}

/* hub #307 E6 (fw_alif only; nRF builds never call it): restart only the Bluetooth controller after the Alif
 * ROM controller stopped answering. bt_disable() sends no HCI command (the connection is dropped as
 * disconnected on the host side) and the HCI driver powers ES0 down; bt_enable() starts it again. The clock,
 * time sync and the ring are untouched. */
int bleRestartController(void)
{
  int err = bt_disable();
  if (err) {
    return err;
  }
  err = bt_enable(NULL);
  if (err) {
    return err;
  }
  advertise();
  return 0;
}

uint32_t bleConnection(void)
{
  return m_connId;
}

void bleSetAnchorHandler(void (*handler)(uint64_t anchor_us, uint64_t rx_us))
{
  bleAnchorHook = handler;
}

void bleSetTimeRequestHandler(void (*handler)(uint32_t token, uint64_t rx_us))
{
  bleTimeRequestHook = handler;
}

void bleSetPriorityReply(bool (*pending)(void), void (*send)(void))
{
  m_priorityPending = pending;
  m_prioritySend = send;
}

static bool sendImage(const ble_frame_header_t *header, ble_reader_t read, void *ctx);

/* Called when a packet waited NOTIFY_WAIT_MS for a free notification slot (count: in a row, 0 after a packet
 * went out). Default: nothing (the frame is dropped, as before). fw_alif overrides it (hub #307 E6). */
__weak void bleNotifyStalled(uint32_t count)
{
}
static uint32_t m_stalls;

static void notifyDone(struct bt_conn *conn, void *user_data)
{
  k_sem_give(&notifySlots);
}

// Queue one packet on connection conn_id; waits while NOTIFY_IN_FLIGHT notifications are in the stack.
// fill (may be NULL) completes the packet right before it goes to the stack (R_TIME's send time).
static bool sendPacket(uint16_t length, uint32_t conn_id, void (*fill)(uint8_t *packet))
{
  if (conn_id == 0 || m_connId != conn_id) {
    return false;  // disconnected (or a new connection: the rest of this frame is not sent there)
  }
  if (k_sem_take(&notifySlots, K_MSEC(NOTIFY_WAIT_MS)) != 0) {
    NRF_LOG_RAW_INFO("%08d [ble] no notification completed in %d ms, frame dropped\n", systemTimeGetMs(),
                     NOTIFY_WAIT_MS);
    bleNotifyStalled(++m_stalls);
    return false;
  }
  m_stalls = 0;
  if (currentConn == NULL || m_connId != conn_id) {
    k_sem_give(&notifySlots);
    return false;
  }
  if (fill) {
    fill(packet);
  }
  struct bt_gatt_notify_params params = {
    .attr = DATA_ATTR,
    .data = packet,
    .len = length,
    .func = notifyDone,
  };
  int err = bt_gatt_notify_cb(currentConn, &params);
  if (err) {
    k_sem_give(&notifySlots);
    NRF_LOG_ERROR("ble transmit failed: %d", err);
    return false;
  }
  return true;
}

bool bleNextCommand(ble_command_t *cmd)
{
  return k_msgq_get(&commandQueue, cmd, K_NO_WAIT) == 0;
}

void bleLock(void)
{
  k_mutex_lock(&txLock, K_FOREVER);
}

void bleUnlock(void)
{
  k_mutex_unlock(&txLock);
}

bool bleSendReply(uint8_t type, const void *data, uint16_t len)
{
  return bleSendReplyFill(type, data, len, NULL);
}

bool bleSendReplyFill(uint8_t type, const void *data, uint16_t len, void (*fill)(uint8_t *packet))
{
  bleLock();
  bool ok = false;
  struct bt_conn *conn = currentConn;
  uint32_t id = m_connId;
  if (conn != NULL && id != 0 && 3u + len <= MIN(bt_gatt_get_mtu(conn) - 3, sizeof(packet))) {
    packet[0] = sequenceNumber;
    packet[1] = PACKET_FLAG_REPLY;
    packet[2] = type;
    memcpy(&packet[3], data, len);
    ok = sendPacket(3 + len, id, fill);
    if (ok) {
      sequenceNumber++;
    }
  }
  bleUnlock();
  return ok;
}

bool bleSendImage(const ble_frame_header_t *header, ble_reader_t read, void *ctx)
{
  bleLock();
  bool ok = sendImage(header, read, ctx);
  bleUnlock();
  return ok;
}

static bool sendImage(const ble_frame_header_t *header, ble_reader_t read, void *ctx)
{
  powerActivity();  // Bluetooth LED on while a picture goes out (V3, hub #145)
  struct bt_conn *conn = currentConn;
  uint32_t id = m_connId;
  if (conn == NULL || id == 0) {
    return false;
  }
  uint16_t maxPayload = MIN(bt_gatt_get_mtu(conn) - 3, sizeof(packet));
  bool startOfFrame = true;
  uint32_t offset = 0;

  while (startOfFrame || offset < header->length) {
    uint16_t length = 0;
    packet[length++] = sequenceNumber;
    packet[length++] = startOfFrame ? (PACKET_FLAG_START_OF_FRAME | PACKET_FLAG_HEADER_V2) : 0;
    if (startOfFrame) {
      memcpy(&packet[length], header, sizeof(*header));
      length += sizeof(*header);
    }
    while (length < maxPayload && offset < header->length) {
      size_t n = read(ctx, offset, &packet[length], MIN(maxPayload - length, header->length - offset));
      if (n == 0) {
        NRF_LOG_RAW_INFO("%08d [ble] image source failed at byte %u, frame dropped\n", systemTimeGetMs(), offset);
        return false;
      }
      length += n;
      offset += n;
    }
    if (!sendPacket(length, id, NULL)) {
      return false;  // disconnected (EVENT_BLE_DISCONNECTED follows) or stalled
    }
    startOfFrame = false;
    sequenceNumber++;
    if (m_priorityPending && m_priorityPending()) {
      m_prioritySend();  // R_TIME between two packets of the frame (INTERFACES C2 send order)
    }
  }
  return true;
}
