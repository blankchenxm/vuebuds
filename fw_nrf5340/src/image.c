#include <string.h>

#include <zephyr/kernel.h>

#include "nrf_log.h"
#include "capture.h"
#include "codec.h"
#include "psram.h"
#include "timers.h"
#include "image.h"
#include "timesync.h"
#include "ring.h"

#define PNG_LEVEL 6  // zlib default; the PC check (tools/codec_test) matched OpenCV's PNG size
#define BENCH_FORMATS 7

// Boot format (0xB3 changes it). fw_alif builds JPEG q85 (hub #307: no PSRAM, compressed pictures in the ring).
#ifndef IMAGE_FORMAT_DEFAULT
#define IMAGE_FORMAT_DEFAULT BLE_FORMAT_RAW
#define IMAGE_QUALITY_DEFAULT 0
#endif
static uint8_t m_format = IMAGE_FORMAT_DEFAULT;
static uint8_t m_quality = IMAGE_QUALITY_DEFAULT;
static uint16_t m_frame_id;
static bool m_bench;  // 0xB4: the next frame goes out raw, PNG and JPEG q95 / 90 / 85 / 75 / 60
static ble_frame_header_t m_header;
static uint64_t m_capture_us;  // full capture time of the prepared frame
static bool m_common_clock;
static uint64_t m_capture_local;  // the same on the board's own clock (RTC0 us)

/* Raw frames: the standard region, row by row out of the capture slot. */
static size_t readRaw(void *ctx, uint32_t offset, uint8_t *dst, size_t n)
{
  const camera_frame_t *f = ctx;
  size_t done = 0;
  while (done < n) {
    uint32_t row = (offset + done) / f->width, col = (offset + done) % f->width;
    size_t k = MIN(n - done, (size_t)(f->width - col));
    memcpy(dst + done, f->pixels + row * f->stride + col, k);
    done += k;
  }
  return done;
}

/*
 * Encoder output: random access (PNG seeks back), in the PSRAM past the ring (RING_BYTES) when
 * the board has one, else in the frame pool past slot 0 and the encoders' workspace (stream /
 * picture builds use slot 0 only; the ring then shares this RAM, see encode()).
 */
typedef struct {
  codec_io_t io;
  uint8_t *ram;   // NULL: PSRAM at base
  uint32_t base;
  int32_t cap, pos, size;
  bool failed;
} sink_t;

static sink_t m_sink;
static bool m_codec_ready;

static int32_t sinkWrite(codec_io_t *io, const uint8_t *data, int32_t len)
{
  sink_t *s = io->ctx;
  if (s->pos + len > s->cap || (s->ram == NULL && !psramWrite(s->base + s->pos, data, len))) {
    s->failed = true;
    return 0;
  }
  if (s->ram != NULL) {
    memcpy(s->ram + s->pos, data, len);
  }
  s->pos += len;
  s->size = MAX(s->size, s->pos);
  return len;
}

static int32_t sinkRead(codec_io_t *io, uint8_t *data, int32_t len)
{
  sink_t *s = io->ctx;
  len = MIN(len, s->size - s->pos);
  if (len <= 0 || (s->ram == NULL && !psramRead(s->base + s->pos, data, len))) {
    return 0;
  }
  if (s->ram != NULL) {
    memcpy(data, s->ram + s->pos, len);
  }
  s->pos += len;
  return len;
}

static int32_t sinkSeek(codec_io_t *io, int32_t position)
{
  sink_t *s = io->ctx;
  s->pos = position;
  return position;
}

/* BLE reader over the sink. */
static size_t readEncoded(void *ctx, uint32_t offset, uint8_t *dst, size_t n)
{
  sink_t *s = ctx;
  s->pos = offset;
  return (size_t)sinkRead(&s->io, dst, n);
}

static uint8_t *m_ram;  // frame pool past slot 0 and the workspace
static uint32_t m_ram_bytes;

bool imageCodecReady(void)
{
  if (m_codec_ready) {
    return true;
  }
  uint32_t spare;
  uint8_t *mem = frame_pool_after(1, &spare);
  size_t ws = codecWorkspaceSize();
  if (mem == NULL || spare < ws || codecInit(mem, ws) != 0) {
    NRF_LOG_RAW_INFO("[img] no room for the encoders (%u B after slot 0, %u needed)\n", spare, (unsigned)ws);
    return false;
  }
  m_sink.io = (codec_io_t){sinkWrite, sinkRead, sinkSeek, &m_sink};
  if (psramCheckFinish()) {  // boot check (psram.h); waits if the picture comes within 2 s of boot
    m_sink.ram = NULL;
    m_sink.base = RING_BYTES;
    m_sink.cap = PSRAM_SIZE - RING_BYTES;
  } else {
    m_sink.ram = mem + ((ws + 3) & ~3u);
    m_sink.cap = spare - ((ws + 3) & ~3u);
  }
  m_ram = mem + ((ws + 3) & ~3u);
  m_ram_bytes = spare - ((ws + 3) & ~3u);
  NRF_LOG_RAW_INFO("[img] encoders ready: workspace %u B, output in %s (%u KB)\n", (unsigned)ws,
                   m_sink.ram ? "RAM" : "PSRAM", m_sink.cap / 1024);
  m_codec_ready = true;
  return true;
}

/* Encode into the sink; returns the size, or <= 0 (then the frame goes out raw). */
static int32_t encode(const camera_frame_t *frame, uint8_t format, uint8_t quality, uint32_t *us)
{
  if (!imageCodecReady()) {
    return -1;
  }
  if (m_sink.ram != NULL && ringCount() > 0 && !ringInPsram()) {
    // No PSRAM: the ring lives in this RAM too (ringcmd.c), and this picture overwrites it.
    NRF_LOG_RAW_INFO("%08d [img] no PSRAM: the ring shares the encoder output RAM, emptied\n", systemTimeGetMs());
    ringReset();
  }
  m_sink.pos = m_sink.size = 0;
  m_sink.failed = false;
  int64_t t0 = k_uptime_ticks();
  int32_t n = format == BLE_FORMAT_JPEG
                  ? codecJpeg(frame->pixels, frame->stride, frame->width, frame->height, quality, &m_sink.io)
                  : codecPng(frame->pixels, frame->stride, frame->width, frame->height, PNG_LEVEL, &m_sink.io);
  *us = (uint32_t)k_ticks_to_us_floor64(k_uptime_ticks() - t0);
  if (m_sink.failed) {
    NRF_LOG_RAW_INFO("[img] output full (%u KB)\n", m_sink.cap / 1024);
    return -1;
  }
  return n;
}

static bool sendRaw(const camera_frame_t *frame)
{
  m_header.format = BLE_FORMAT_RAW;
  m_header.quality = 0;
  m_header.length = (uint32_t)frame->width * frame->height;
  return bleSendImage(&m_header, readRaw, (void *)frame);
}

/*
 * The encoder output area in the PSRAM (RING_BYTES .. the end, 512 KB) is shared with the ring sender's
 * fetch-time JPEG (hub #163, ringcmd.c): whoever uses it holds imageOutLock. The main thread waits for
 * it; the sender only tries (it holds the JPEG encoder meanwhile, so it must not wait).
 */
K_MUTEX_DEFINE(imageOutLock);

bool imageOutTake(uint32_t *base, uint32_t *bytes)
{
  if (!imageCodecReady() || m_sink.ram != NULL || k_mutex_lock(&imageOutLock, K_NO_WAIT) != 0) {
    return false;  // no PSRAM, or a picture is being encoded / sent
  }
  *base = m_sink.base;
  *bytes = m_sink.cap;
  return true;
}

void imageOutGive(void)
{
  k_mutex_unlock(&imageOutLock);
}

static bool sendEncoded(const camera_frame_t *frame, uint8_t format, uint8_t quality);

static bool sendFormat(const camera_frame_t *frame, uint8_t format, uint8_t quality)
{
  if (format == BLE_FORMAT_RAW) {
    return sendRaw(frame);
  }
  k_mutex_lock(&imageOutLock, K_FOREVER);
  bool ok = sendEncoded(frame, format, quality);
  k_mutex_unlock(&imageOutLock);
  return ok;
}

static bool sendEncoded(const camera_frame_t *frame, uint8_t format, uint8_t quality)
{
  uint32_t us;
  int32_t n = encode(frame, format, quality, &us);
  if (n <= 0) {
    NRF_LOG_RAW_INFO("%08d [img] frame %u: %s q%u failed (%d), sent raw\n", systemTimeGetMs(), m_header.frame_id,
                     format == BLE_FORMAT_JPEG ? "JPEG" : "PNG", quality, n);
    return sendRaw(frame);
  }
  m_header.format = format;
  m_header.quality = format == BLE_FORMAT_JPEG ? quality : PNG_LEVEL;
  m_header.length = n;
  // host/codec_bench.py reads these lines (RTT) for the encode time.
  NRF_LOG_RAW_INFO("%08d [img] frame %u: %s q%u %u B, encode %u us\n", systemTimeGetMs(), m_header.frame_id,
                   format == BLE_FORMAT_JPEG ? "JPEG" : "PNG", m_header.quality, n, us);
  int64_t t0 = k_uptime_get();
  bool ok = bleSendImage(&m_header, readEncoded, &m_sink);
  NRF_LOG_RAW_INFO("%08d [img] frame %u: queued in %u ms\n", systemTimeGetMs(), m_header.frame_id,
                   (uint32_t)(k_uptime_get() - t0));
  return ok;
}

void imagePrepare(const camera_frame_t *frame)
{
  const capture_stats_t *stats = capture_stats();
  (void)stats;
  memset(&m_header, 0, sizeof(m_header));
  m_header.width = frame->width;
  m_header.height = frame->height;
  // FVLD rise: hardware time (RTC0 capture), on the bridge's clock once it sent a reference.
  uint64_t bridge_us;
  m_capture_local = timesyncLastFvldUs();
  m_common_clock = timesyncLocalToBridge(m_capture_local, &bridge_us);
  if (m_common_clock) {
    m_header.capture_us = (uint32_t)bridge_us;
    m_header.flags |= BLE_HEADER_COMMON_CLOCK;
    m_capture_us = bridge_us;
  } else {
#ifdef CAPTURE_STRESS_US
    m_header.capture_us = stats->start_us;  // no RTC0 time sync in these builds
    m_capture_us = stats->start_us;
#else
    // The board's own clock (RTC0), the clock R_TIME reports (hub #124; was the log timer's start_us).
    m_header.capture_us = (uint32_t)m_capture_local;
    m_capture_us = m_capture_local;
#endif
  }
  camera_exposure_t e;
  if (cameraReadExposure(&e)) {
    m_header.integration = e.integration;
    m_header.analog_gain = e.analog_gain;
    m_header.digital_gain = e.digital_gain;
  }
  if (cameraExposureManual()) {
    m_header.flags |= BLE_HEADER_MANUAL_EXPOSURE;
  }
}

/*
 * hub #151: room for one whole JPEG before it goes to the PSRAM in one write: the PNG
 * encoder's state (not used while JPEG frames go into the ring) plus the RAM after the workspace
 * (unused when the ring is in the PSRAM). Ends at the end of the frame pool. The caller holds the PNG
 * state (codecPngStateTake) while it uses this.
 */
uint8_t *imageJpegBatchBuf(uint32_t *bytes)
{
  extern void *codecPngState;  // codec.c
  if (!imageCodecReady() || codecPngState == NULL) {
    *bytes = 0;
    return NULL;
  }
  uint8_t *p = (uint8_t *)codecPngState;
  *bytes = (uint32_t)((m_ram + m_ram_bytes) - p);
  return p;
}

uint8_t *imageRam(uint32_t *bytes)
{
  if (!imageCodecReady()) {
    *bytes = 0;
    return NULL;
  }
  *bytes = m_ram_bytes;
  return m_ram;
}

void imageFormat(uint8_t *format, uint8_t *quality)
{
  *format = m_format;
  *quality = m_quality;
}

uint64_t imageCaptureLocal(void)
{
  return m_capture_local;
}

bool imageCaptureTime(uint64_t *us)
{
  *us = m_capture_us;
  return m_common_clock;
}

const ble_frame_header_t *imageHeader(void)
{
  return &m_header;
}

void imageAddFlags(uint8_t flags)
{
  m_header.flags |= flags;
}

bool imageSend(const camera_frame_t *frame)
{
  m_header.frame_id = ++m_frame_id;
  NRF_LOG_RAW_INFO("%08d [img] frame %u: %ux%u, exposure %u / 0x%02x / 0x%04x\n", systemTimeGetMs(),
                   m_header.frame_id, frame->width, frame->height, m_header.integration, m_header.analog_gain,
                   m_header.digital_gain);
  if (m_bench) {
    m_bench = false;
    static const struct {
      uint8_t format, quality;
    } bench[BENCH_FORMATS] = {{BLE_FORMAT_RAW, 0},   {BLE_FORMAT_PNG, 0},   {BLE_FORMAT_JPEG, 95}, {BLE_FORMAT_JPEG, 90},
                              {BLE_FORMAT_JPEG, 85}, {BLE_FORMAT_JPEG, 75}, {BLE_FORMAT_JPEG, 60}};
    for (int i = 0; i < BENCH_FORMATS; i++) {
      if (!sendFormat(frame, bench[i].format, bench[i].quality)) {
        return false;
      }
    }
    return true;
  }
  return sendFormat(frame, m_format, m_quality);
}

void imageCommand(const ble_command_t *cmd)
{
  const uint8_t *d = cmd->data;
  switch (d[0]) {
    case IMAGE_CMD_SET_FORMAT:
      if (cmd->len < 3 || d[1] > BLE_FORMAT_JPEG || (d[1] == BLE_FORMAT_JPEG && (d[2] < 1 || d[2] > 100))) {
        NRF_LOG_RAW_INFO("%08d [img] bad format command\n", systemTimeGetMs());
        break;
      }
      m_format = d[1];
      m_quality = d[2];
      NRF_LOG_RAW_INFO("%08d [img] format %u, quality %u\n", systemTimeGetMs(), m_format, m_quality);
      break;
    case IMAGE_CMD_CODEC_BENCH:
      m_bench = true;
      NRF_LOG_RAW_INFO("%08d [img] codec bench: next frame raw, PNG, JPEG q95 / 90 / 85 / 75 / 60\n",
                       systemTimeGetMs());
      break;
    case IMAGE_CMD_SET_EXPOSURE:
      if (cmd->len >= 2 && d[1] == 0) {
        cameraSetExposure(NULL);
        cameraSetAeLimit(0, 0);  // 0xB6 0: auto exposure, no ceiling (hub #163 / #184; the boot ceiling is ~8.3 ms)
      } else if (cmd->len >= 6 && d[1] == 2) {
        // 0xB6 2 <max integration u16> <flicker step u16>: auto exposure with this ceiling (INTERFACES C2)
        cameraSetExposure(NULL);
        cameraSetAeLimit(d[2] | (d[3] << 8), d[4] | (d[5] << 8));
      } else if (cmd->len >= 7 && d[1] == 1) {
        camera_exposure_t e = {
          .integration = d[2] | (d[3] << 8),
          .analog_gain = d[4],
          .digital_gain = d[5] | (d[6] << 8),
        };
        cameraSetExposure(&e);
      }
      break;
    default:
      NRF_LOG_RAW_INFO("%08d [img] unknown command 0x%02x (%u bytes)\n", systemTimeGetMs(), d[0], cmd->len);
      break;
  }
}
