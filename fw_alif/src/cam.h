/* HM0360 on the SK-B1 LP-CAM 8-bit parallel port (hub #300 T3a / T3b / T4). */
#ifndef CAM_H_
#define CAM_H_

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	uint16_t width;          // 320 (QVGA, sub-sampled) or 640 (VGA)
	uint8_t core_div;        // Sensor_Core = MCLK / core_div (1, 2, 4, 8); 8-bit PCLK = Sensor_Core
	uint8_t pattern;         // HM0360 0x0601: 0 off, 0x01 colour bar, 0x21 walking 1
	uint8_t pclk_invert;     // HM0360 0x3112 bit 2 (PCLKO polarity)
	uint8_t frames;          // frames to capture in this run
	uint8_t gated;           // 1: output timing of fw/'s 1-bit table (PCLK gated by line, no porch, VSYNC mode)
} cam_run_t;

typedef struct {
	int status;              // 0 ok, < 0 errno of the step that failed
	uint32_t frames_ok;
	uint32_t frames_err;
	uint32_t first_ms;       // stream start -> first frame dequeued
	uint32_t period_us;      // median time between consecutive frames
	uint32_t bytes;          // bytes in the last frame
	uint8_t or_all, and_all; // OR / AND of every pixel byte of the last frame (data-line check)
	uint32_t pattern_errors; // walking-1: bytes that are not a power of two (in the last frame)
} cam_result_t;

int camRegWrite(uint16_t reg, uint8_t value);
int camRegRead(uint16_t reg, uint8_t *value);

/* T3a: start XVCLK = (LP-CAM pixel clock input) / div, then read the model ID (0x0360 expected). */
int camStart(uint32_t div, uint16_t *model_id);
/* T3b: configure the sensor (our tables, 8-bit), capture run->frames frames, measure. */
int camRun(const cam_run_t *run, cam_result_t *res);
/* Last good frame of the last run (for T4): pointer stays valid until the next camRun(). */
const uint8_t *camLastFrame(uint16_t *width, uint16_t *height, uint32_t *capture_ms);
/* Extra sensor register writes applied after the tables (0xE2 / 0xE3), and the CPI line width (0xE4,
 * 0 = the image width): for trying output settings over BLE without rebuilding. */
int camExtraAdd(uint16_t reg, uint8_t value);
void camExtraClear(void);
void camSetCpiWidth(uint16_t width);

/* hub #307: the picture flow (camera_alif.c) shares these. */
int camConfigure(const cam_run_t *run);  // tables + 8-bit interface, sensor left in standby (MODE_SELECT 0)
void camMclk(uint32_t div);              // XVCLK = 160 MHz / div; 0 = off
struct video_buffer *camBuffer(int i);   // the video buffers (allocated once, CONFIG_VIDEO_BUFFER_POOL_NUM_MAX)
/* true: hm0360_dvp's set_stream does nothing; camera_alif.c owns MODE_SELECT / XSLEEP, and the CPI driver stops
 * itself after every picture (one buffer queued), which must not put the sensor in standby. */
extern volatile bool camDvpPassive;

/* Exposure registers after the last frame (frame header v2 fields). */
void camExposure(uint16_t *integration, uint8_t *again, uint16_t *dgain);

#endif
