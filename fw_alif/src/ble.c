/*
 * BLE peripheral on the SK-B1 (Zephyr host stack + Alif HCI), the same GATT service and packet format
 * as fw_nrf5340/src/ble.c, which this is trimmed from (hub #300 T2 / T4):
 *   service 47ea1400-..., data 1402 (notify), control 1403 (write / notify), ATT MTU 498, DLE 251;
 *   start-of-frame packet [seq, 0x03, 22-byte header v2, data...], then [seq, 0x00, data...].
 * Left out: time sync (0xB5 / 0xBB, nRF controller vendor events), ring replies, V3 power LED.
 * Added: ask the central for the 2M PHY once connected (the nRF boards leave it to the central).
 * Name "mustardA" so the host tools that look for "mustardL" / "mustardR" never take it.
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>

#include "ble.h"

LOG_MODULE_REGISTER(ble, LOG_LEVEL_INF);

#define ADV_INTERVAL 300  // 187.5 ms, as fw_nrf5340
#define PACKET_FLAG_START_OF_FRAME 0x01
#define PACKET_FLAG_HEADER_V2 0x02
#define PACKET_FLAG_REPLY 0x04
#define NOTIFY_IN_FLIGHT CONFIG_BT_ATT_TX_COUNT
#define NOTIFY_WAIT_MS 2000

#define UUID_BASE(x) BT_UUID_128_ENCODE(0x47ea0000 | (x), 0xa0e4, 0x554e, 0x5282, 0x0afcd3246970)
static const struct bt_uuid_128 serviceUuid = BT_UUID_INIT_128(UUID_BASE(0x1400));
static const struct bt_uuid_128 dataUuid = BT_UUID_INIT_128(UUID_BASE(0x1402));
static const struct bt_uuid_128 controlUuid = BT_UUID_INIT_128(UUID_BASE(0x1403));

static struct bt_conn *currentConn;
static atomic_t m_connections;
static volatile uint32_t m_connId;
static uint8_t controlValue;
static uint8_t sequenceNumber;
static uint8_t packet[CONFIG_BT_L2CAP_TX_MTU];
K_SEM_DEFINE(notifySlots, NOTIFY_IN_FLIGHT, NOTIFY_IN_FLIGHT);
BUILD_ASSERT(sizeof(ble_frame_header_t) == 22, "frame header v2 is 22 bytes (host/protocol.py HEADER_V2)");
K_MSGQ_DEFINE(commandQueue, sizeof(ble_command_t), 8, 4);
K_MUTEX_DEFINE(txLock);

static void dataCccChanged(const struct bt_gatt_attr *attr, uint16_t value)
{
	LOG_INF("data notifications %s", (value & BT_GATT_CCC_NOTIFY) ? "on" : "off");
}

static ssize_t controlRead(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, uint16_t len,
			   uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, &controlValue, sizeof(controlValue));
}

static ssize_t controlWrite(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
			    uint16_t offset, uint8_t flags)
{
	if (offset != 0 || len < 1 || len > BLE_COMMAND_MAX) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	ble_command_t c = {.len = len};
	memcpy(c.data, buf, len);
	LOG_INF("writing to 1403 0x%02x (%u bytes)", c.data[0], len);
	k_msgq_put(&commandQueue, &c, K_NO_WAIT);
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

static const struct bt_data advData[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, UUID_BASE(0x1400)),
};

static void mtuExchanged(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	LOG_INF("ATT MTU exchange %s, MTU %u", err ? "failed" : "done", bt_gatt_get_mtu(conn));
}
static struct bt_gatt_exchange_params mtuParams = {.func = mtuExchanged};

/* Not from the BT RX thread (the connected callback): PHY / MTU requests there can deadlock. */
static void linkSetup(struct k_work *work)
{
	struct bt_conn *conn = currentConn;
	if (!conn) {
		return;
	}
	bt_gatt_exchange_mtu(conn, &mtuParams);
	int err = bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M);
	LOG_INF("asked for the 2M PHY (%d)", err);
}
static K_WORK_DELAYABLE_DEFINE(linkWork, linkSetup);

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		LOG_WRN("connection failed (0x%02x)", err);
		return;
	}
	currentConn = bt_conn_ref(conn);
	k_sem_reset(&notifySlots);
	for (int i = 0; i < NOTIFY_IN_FLIGHT; i++) {
		k_sem_give(&notifySlots);
	}
	m_connId = (uint32_t)atomic_inc(&m_connections) + 1;
	struct bt_conn_info info;
	uint32_t interval_us = 0;
	if (bt_conn_get_info(conn, &info) == 0) {
		interval_us = info.le.interval * 1250u;
	}
	LOG_INF("connected (connection %u since boot), interval %u us", m_connId, interval_us);
	k_work_reschedule(&linkWork, K_MSEC(100));
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("disconnected (0x%02x)", reason);
	m_connId = 0;
	if (currentConn) {
		bt_conn_unref(currentConn);
		currentConn = NULL;
	}
	ble_command_t stop = {.len = 1, .data = {0xB0}};  // stop a stream
	k_msgq_put(&commandQueue, &stop, K_NO_WAIT);
}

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

static void paramsUpdated(struct bt_conn *conn, uint16_t interval, uint16_t latency, uint16_t timeout)
{
	LOG_INF("Connection interval updated: %d, %d", (5 * interval) / 4, (5 * interval) / 4);
}

static void dataLenUpdated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
	LOG_INF("Data length updated to %u bytes.", info->tx_max_len);
}

static void phyUpdated(struct bt_conn *conn, struct bt_conn_le_phy_info *info)
{
	LOG_INF("PHY updated: tx %u, rx %u", info->tx_phy, info->rx_phy);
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
		LOG_ERR("advertising failed (%d)", err);
	} else {
		LOG_INF("advertising as %s", CONFIG_BT_DEVICE_NAME);
	}
}

void bleInit(void)
{
	int err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable failed (%d)", err);
		return;
	}
	bt_addr_le_t addr;
	size_t count = 1;
	bt_id_get(&addr, &count);
	char str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(&addr, str, sizeof(str));
	LOG_INF("address -> %s", str);
	advertise();
}

uint32_t bleConnection(void)
{
	return m_connId;
}

bool bleWaitCommand(ble_command_t *cmd, k_timeout_t timeout)
{
	return k_msgq_get(&commandQueue, cmd, timeout) == 0;
}

bool bleNextCommand(ble_command_t *cmd)
{
	return k_msgq_get(&commandQueue, cmd, K_NO_WAIT) == 0;
}

static void notifyDone(struct bt_conn *conn, void *user_data)
{
	k_sem_give(&notifySlots);
}

static bool sendPacket(uint16_t length, uint32_t conn_id)
{
	if (conn_id == 0 || m_connId != conn_id) {
		return false;
	}
	if (k_sem_take(&notifySlots, K_MSEC(NOTIFY_WAIT_MS)) != 0) {
		LOG_WRN("no notification completed in %d ms, frame dropped", NOTIFY_WAIT_MS);
		return false;
	}
	if (currentConn == NULL || m_connId != conn_id) {
		k_sem_give(&notifySlots);
		return false;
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
		LOG_ERR("ble transmit failed: %d", err);
		return false;
	}
	return true;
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
	bleLock();
	bool ok = false;
	struct bt_conn *conn = currentConn;
	uint32_t id = m_connId;
	if (conn != NULL && id != 0 && 3u + len <= MIN(bt_gatt_get_mtu(conn) - 3, sizeof(packet))) {
		packet[0] = sequenceNumber;
		packet[1] = PACKET_FLAG_REPLY;
		packet[2] = type;
		memcpy(&packet[3], data, len);
		ok = sendPacket(3 + len, id);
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
	struct bt_conn *conn = currentConn;
	uint32_t id = m_connId;
	bool ok = conn != NULL && id != 0;
	if (ok) {
		uint16_t maxPayload = MIN(bt_gatt_get_mtu(conn) - 3, sizeof(packet));
		bool startOfFrame = true;
		uint32_t offset = 0;
		while (ok && (startOfFrame || offset < header->length)) {
			uint16_t length = 0;
			packet[length++] = sequenceNumber;
			packet[length++] = startOfFrame ? (PACKET_FLAG_START_OF_FRAME | PACKET_FLAG_HEADER_V2) : 0;
			if (startOfFrame) {
				memcpy(&packet[length], header, sizeof(*header));
				length += sizeof(*header);
			}
			while (length < maxPayload && offset < header->length) {
				size_t n = read(ctx, offset, &packet[length],
						MIN(maxPayload - length, header->length - offset));
				if (n == 0) {
					ok = false;
					break;
				}
				length += n;
				offset += n;
			}
			ok = ok && sendPacket(length, id);
			startOfFrame = false;
			sequenceNumber++;
		}
	}
	bleUnlock();
	return ok;
}
