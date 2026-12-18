/* BLE central: up to two "mustard" camera boards (fw_nrf5340/src/ble.c protocol). */
#ifndef CENTRAL_H_
#define CENTRAL_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/addr.h>

#define CENTRAL_SLOTS 2

/* Bridge -> PC frame types (usbSendFrame) */
#define FRAME_NOTIFY 'N'  // payload: one data notification ([seq, flags, ...])
#define FRAME_EVENT  'E'  // payload: central_event_t
#define FRAME_TEXT   'S'  // payload: log text
#define FRAME_WRITE  'W'  // payload: int8 result of a control write (0 = queued)
#define FRAME_TIME   'Q'  // payload: token u32, bridge time u64 (us, controller clock), ok u8 (always 1)
#define FRAME_TIMED  'T'  // payload: command u8, T u64 (us, bridge time; 0 = not sent, no anchor yet)
#define FRAME_ANCHORED 'A' // payload: token u32, anchor u64 (us, bridge time, 0 = not sent), ok u8 (INTERFACES D3)

enum {
  CENTRAL_DISCONNECTED = 0,
  CENTRAL_CONNECTED = 1,
  CENTRAL_READY = 2,    // notifications on, control handle known
  CENTRAL_UPDATED = 3,  // connection parameters / PHY / data length changed
};

typedef struct __packed {
  uint8_t state;
  uint8_t addr_type;
  uint8_t addr[6];          // LSB first, as bt_addr_t
  uint16_t interval_1250us;
  uint8_t tx_phy, rx_phy;   // 1 = 1M, 2 = 2M
  uint16_t tx_len, rx_len;  // data length
  uint16_t mtu;
  uint8_t reason;           // HCI reason on disconnect
} central_event_t;

void centralInit(void);
/* Connect to these boards (slot i = addrs[i]); slots whose address did not change keep their link. */
void centralConfigure(const bt_addr_le_t *addrs, uint8_t count, uint16_t interval_1250us);
/* Write without response to the control characteristic of every ready slot in mask. */
void centralWrite(uint8_t mask, const uint8_t *data, uint16_t len);
/* Drop the links in mask; they reconnect by themselves (the camera reboots on disconnect). */
void centralDisconnect(uint8_t mask);
/* hub #277: link of this slot is set up (subscribed); used by the NCM build's test page. */
bool centralIsReady(uint8_t slot);
/* Time sync: write [cmd][this link's anchor u64][counter u16][T u64] to every ready slot in mask,
 * T = the newest anchor point + delay_ms (the same T for all), e.g. cmd 0xB7 = picture at T. */
void centralTimedWrite(uint8_t mask, uint16_t delay_ms, uint8_t cmd);

/* Bridge time (the controller clock the anchor points use), us, from the bridge's boot. */
bool centralNowUs(uint64_t *us);
/* 'A' [slot u8][token u32] from the PC (INTERFACES D3): 0xBB <token> to that board as the first packet of a
 * known connection event; FRAME_ANCHORED gives that event's anchor. */
void centralAnchoredTime(uint8_t slot, uint32_t token);
/* 'Q' [token u32] from the PC: reply FRAME_TIME at once (PC <-> bridge clock, INTERFACES C1). */
void centralTimeReply(uint32_t token);

#endif
