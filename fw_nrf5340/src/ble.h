/* BLE peripheral, same protocol as fw/ble_manager.c + ble_cus.c (see host/protocol.py). */
#ifndef BLE_H_
#define BLE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Frame header v2 (2026-10-11, host/protocol.py): the start-of-frame packet has flags bit1 set
 * and its payload starts with this header instead of v1's width, height. Little endian.
 */
#define BLE_FORMAT_RAW  0  // 8-bit gray, width x height
#define BLE_FORMAT_PNG  1
#define BLE_FORMAT_JPEG 2

#define BLE_HEADER_COMMON_CLOCK    0x01  // capture_us is on the bridge's common clock (time sync)
#define BLE_HEADER_MANUAL_EXPOSURE 0x02
#define BLE_HEADER_SKIPPED         0x04  // 0xB8: at least one period was skipped before this picture
#define BLE_HEADER_FROM_RING       0x08  // M2: sent out of the ring buffer (after an R_FRAME reply)
#define BLE_HEADER_TIMED           0x10  // 0xB8: taken by the timed capture (not a 0xB2 request)
#define BLE_HEADER_FETCH_ENCODED   0x20  // 0xBD: a raw ring frame encoded as JPEG when fetched (hub #163)

typedef struct __packed {
  uint16_t width;
  uint16_t height;
  uint8_t format;         // BLE_FORMAT_*
  uint8_t quality;        // JPEG quality, else 0
  uint32_t length;        // image bytes after the header (raw: width x height)
  uint32_t capture_us;    // FVLD rise of this frame (board clock unless BLE_HEADER_COMMON_CLOCK)
  uint16_t frame_id;      // frames sent since boot
  uint16_t integration;   // exposure registers read after the frame: 0x0202 / 0x0203 (rows)
  uint8_t analog_gain;    // 0x0205
  uint16_t digital_gain;  // 0x020E << 8 | 0x020F
  uint8_t flags;          // BLE_HEADER_*
} ble_frame_header_t;

/* Copies image bytes [offset, offset + n) to dst; returns the bytes copied (0: source failed). */
typedef size_t (*ble_reader_t)(void *ctx, uint32_t offset, uint8_t *dst, size_t n);

/* Multi-byte control commands (0xB3 ...), queued for the main thread (EVENT_BLE_COMMAND). */
#define BLE_COMMAND_MAX 24  // 0xB7: 1 + 8 + 2 + 8 bytes
typedef struct {
  uint8_t len;
  uint8_t data[BLE_COMMAND_MAX];
} ble_command_t;

void bleInit(void);  // starts advertising
// Sends header + header->length bytes from read() and returns when every packet is queued.
bool bleSendImage(const ble_frame_header_t *header, ble_reader_t read, void *ctx);
bool bleNextCommand(ble_command_t *cmd);  // false when the queue is empty
/* M2 reply packet [seq, flags 0x04, type, data...] (ringcmd.h); sent between frames. */
bool bleSendReply(uint8_t type, const void *data, uint16_t len);
/* The same; fill() completes the packet right before it goes to the stack (R_TIME's send time). */
bool bleSendReplyFill(uint8_t type, const void *data, uint16_t len, void (*fill)(uint8_t *packet));
/* Number of the current connection since boot (1, 2, ...), 0 while disconnected. Work queued for one
 * connection is dropped when this changes (a disconnect does not reboot the board, hub #124). */
int bleRestartController(void);  // fw_alif only (hub #307 E6)
uint32_t bleConnection(void);
/* 0xBB: called on the BT RX thread with the token and the local time (RTC0 us) the write arrived. */
void bleSetTimeRequestHandler(void (*handler)(uint32_t token, uint64_t rx_us));
/* INTERFACES D3: 0xBE <anchor> from the bridge (Alif boards), with the time it arrived (as 0xBB). */
void bleSetAnchorHandler(void (*handler)(uint64_t anchor_us, uint64_t rx_us));
/* A reply that goes out between two packets of a frame: pending() is checked after every frame
 * packet and send() then sends it (with the data channel held). */
void bleSetPriorityReply(bool (*pending)(void), void (*send)(void));
/* Hold the data channel across several sends (an R_FRAME reply and its frame); recursive. */
void bleLock(void);
void bleUnlock(void);

#endif
