/*
 * M2 commands (hub INTERFACES C2 / D, Xiaomeng 11-21; hub #68): ring buffer, status, fetch.
 * Direct connection without the bridge (INTERFACES C2 / D2, Xiaomeng 12-03; hub #124): 0xB8 3,
 * 0xBB, 0xBC, no reboot on a disconnect.
 * Control characteristic, little endian. Times (u64 us) are on the clock in use: the ring's clock
 * once a ring was started (mode 2: the bridge's, timesync.h; mode 3: the board's own RTC0, from
 * boot), before that the bridge's once it sent a reference, else the board's. The ring index keeps
 * board times and converts them when they go out.
 *   B8 02 <period u16 ms>        ring buffer: a picture at every multiple of the period on the
 *                                bridge's clock, stored, not sent (snapshot.h); again: new period
 *                                                                                    -> R_STATUS
 *   B8 03 <period u16 ms> <T0 u64>  the same at T0 + k * period on the board's clock (T0 = 0: now);
 *                                again while running: new period / T0, frames kept   -> R_STATUS
 *   B8 00                        stop (timed capture or ring); frames stay           -> R_STATUS
 *   B8 01 <period u16 ms>        timed capture (snapshot.h), no reply
 *   B9                           status                                              -> R_STATUS
 *   BA 00 <t u64>                the frame nearest to t                 -> R_FRAME + frame / R_NONE
 *   BA 01 <t u64>                the newest frame at or before t        -> R_FRAME + frame / R_NONE
 *   BA 02 <t1 u64> <t2 u64> <n u8>  frames in [t1, t2], oldest first, at most n (<= 32)
 *                                -> (R_FRAME + frame) x k, R_DONE k / R_NONE
 *   BA 03 <frame number u32>     by frame number                        -> R_FRAME + frame / R_NONE
 *   BB <token u32>               what time is it on the board                        -> R_TIME
 *   BD <format u8> [<quality u8>] fetch format (INTERFACES C2, hub #163; no reply): 0 = as stored,
 *                                2 <1-100> = raw ring frames go out as JPEG of this quality (header
 *                                format 2, flags + 0x20, R_FRAME length = the JPEG's). Boot default 2 85
 *   BC                           reboot (no reply)
 *
 * Replies: one notification each on the data characteristic, [seq, 0x04, type, ...] (ble.h),
 * sent between frames by the ring sender thread, which also sends the fetched frames (lower
 * priority than the main thread, so the ring keeps capturing while a fetch goes out).
 *   01 R_STATUS  state u8 (0 stopped / 1 timed / 2 ring) . period u16 . format u8 . quality u8 .
 *                frames u16 . oldest number u32 . oldest time u64 . newest number u32 . newest
 *                time u64 . now u64 . used KB u16 . total KB u16 . skipped u16 . overwritten u32 .
 *                PSRAM state u8 (0 ok, 1 no ID, 2 bad at once, 3 bad after 2 s; within 2 s of
 *                boot the reply waits for the check) . synced u8
 *   02 R_FRAME   number u32 . capture time u64 . length u32; the frame follows (header v2:
 *                frame_id = number low 16 bits, capture_us = time low 32 bits, flags + 0x08)
 *   03 R_NONE    reason u8 . oldest time u64 . newest time u64; reasons: 0 overwritten (before the
 *                oldest), 1 not taken yet (after the newest), 2 ring empty, 3 busy (previous fetch
 *                still going out), 4 bad arguments, 5 not synced, 6 the raw frame read back for a
 *                fetch-time JPEG failed its CRC (not sent)
 *   04 R_DONE    count u8
 *   05 R_TIME    token u32 . write arrived u64 (taken in controlWrite, BT RX thread) . reply handed
 *                to the stack u64 . clock u8 (0 board, 1 bridge) . clock generation u8; sent first:
 *                between two packets of a frame going out
 * R_STATUS state 3 = ring on the board's clock; after camera u8 come clock generation u8 (byte 53)
 * and grid changes u16 (new grids while the ring ran, since its start). The clock generation starts
 * random at boot and goes up when earlier times can no longer be compared with new ones (a bridge
 * reference that jumps, the clock in use changes).
 */
#ifndef RINGCMD_H_
#define RINGCMD_H_

#include <stdbool.h>
#include <stdint.h>

#include "ble.h"
#include "camera.h"

#define RINGCMD_STATUS 0xB9
#define RINGCMD_FETCH  0xBA
#define RINGCMD_TIME   0xBB  // handled in ble.c / ringcmd.c, never queued
#define RINGCMD_REBOOT 0xBC  // main.c
#define RINGCMD_FETCH_FORMAT 0xBD  // fetch format (INTERFACES C2, hub #163)
#define RINGCMD_FETCH_QUALITY_DEFAULT 85

#define R_STATUS 0x01
#define R_FRAME  0x02
#define R_NONE   0x03
#define R_DONE   0x04
#define R_TIME   0x05

#define R_NONE_OVERWRITTEN 0
#define R_NONE_NOT_YET     1
#define R_NONE_EMPTY       2
#define R_NONE_BUSY        3
#define R_NONE_BAD_ARGS    4
#define R_NONE_NOT_SYNCED  5
#define R_NONE_BAD_READ    6  // the raw frame read back for a fetch-time JPEG failed its CRC (hub #163)

#define RINGCMD_RANGE_MAX 32

void ringcmdInit(void);  // main thread, after the PSRAM boot check (or on the first use)
/* 0xB8 / 0xB9 / 0xBA (main thread). */
void ringcmdCommand(const ble_command_t *cmd);
/* The prepared picture (imagePrepare) into the ring in the 0xB3 format (PNG: stored raw);
 * send: then R_FRAME + the frame (0xB2 while the ring runs). False if not stored. */
bool ringcmdStore(const camera_frame_t *frame, bool send);

#endif
