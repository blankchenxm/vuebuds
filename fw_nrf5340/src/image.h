/*
 * Frame output over BLE (frame header v2, ble.h): the image format chosen at run time
 * (control command 0xB3) and the exposure settings (0xB6). Commands, little endian:
 *   B3 <format> <quality>                    format: 0 raw, 1 PNG, 2 JPEG (quality 1-100)
 *   B4                                       codec bench: the next frame (a picture in picture
 *                                            builds) goes out 7 times with the same frame id:
 *                                            raw, PNG, JPEG q95 / 90 / 85 / 75 / 60
 *   B6 00                                    automatic exposure
 *   B6 01 <integration u16> <again u8> <dgain u16>   fixed exposure (HM0360), register values
 *   B6 02 <max integration u16> <flicker step u16>   auto exposure with this ceiling, lines; 0 0 = the
 *                                            table's defaults (INTERFACES C2, hub #163); B6 00 resets it
 */
#ifndef IMAGE_H_
#define IMAGE_H_

#include <stdbool.h>

#include "ble.h"
#include "camera.h"

#define IMAGE_CMD_SET_FORMAT   0xB3
#define IMAGE_CMD_CODEC_BENCH  0xB4
#define IMAGE_CMD_SET_EXPOSURE 0xB6

/* Right after a good frame, while the sensor is still awake: header fields and exposure. */
void imagePrepare(const camera_frame_t *frame);
/* Sends the prepared frame in the current format; false if it was not sent. */
bool imageSend(const camera_frame_t *frame);
void imageAddFlags(uint8_t flags);  // BLE_HEADER_*, between imagePrepare() and imageSend()
const ble_frame_header_t *imageHeader(void);  // as prepared (frame_id / format / length set by imageSend)
/* 64-bit capture time of the prepared frame; true if on the bridge's clock. */
bool imageCaptureTime(uint64_t *us);
uint64_t imageCaptureLocal(void);  // capture time of the prepared frame on the board's own clock (RTC0 us)
void imageFormat(uint8_t *format, uint8_t *quality);  // the 0xB3 setting
bool imageCodecReady(void);  // encoders' workspace set up (first call)
/* Frame pool RAM past slot 0 and the encoders' workspace (the ring's store without a PSRAM). */
uint8_t *imageRam(uint32_t *bytes);
/*
 * hub #151: a ring JPEG collects in RAM and goes to the PSRAM in one write (one QSPI wake instead of
 * ~22). V3 only (the DK keeps its QSPI on); JPEG_STREAM_WRITE builds the old way (written as encoded).
 */
#if defined(BOARD_V3) && !defined(JPEG_STREAM_WRITE)
#define JPEG_BATCH
#endif
uint8_t *imageJpegBatchBuf(uint32_t *bytes);  // the PNG state + the spare RAM after the workspace (hold the PNG state)
/* The PSRAM encoder output area (512 KB), shared with ringcmd.c's fetch-time JPEG (hub #163); false: busy / no PSRAM. */
bool imageOutTake(uint32_t *base, uint32_t *bytes);
void imageOutGive(void);
void imageCommand(const ble_command_t *cmd);

#endif
