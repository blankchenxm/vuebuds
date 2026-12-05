#include <stddef.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include "nrf_log.h"

#include "ble.h"
#include "camera.h"
#include "image.h"
#include "psram.h"
#include "ring.h"
#include "snapshot.h"
#include "timers.h"
#include "timesync.h"
#include "ringcmd.h"
#include "power.h"

#define TX_STACK 2048
#define TX_PRIORITY K_PRIO_PREEMPT(5)  // below the main thread (0): capture first
#define TIME_STACK 1536
// R_TIME goes out first (INTERFACES C2): above every preemptible thread, so it is not held up by the
// main thread's encoding; while another thread sends a frame, that thread sends it between packets.
#define TIME_PRIORITY K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1)

typedef enum { JOB_FETCH, JOB_SEND } job_type_t;

// Jobs and replies belong to the connection they came on (bleConnection()): after a disconnect
// (no reboot since hub #124) the frame going out and the queues are dropped (INTERFACES C2).
typedef struct {
  uint8_t type;   // job_type_t
  uint8_t mode;   // 0xBA mode
  uint8_t n;
  uint32_t seq;
  uint32_t conn;
  uint64_t t1, t2;  // on the clock in use when the command came (clockInUse())
} job_t;

typedef struct {
  uint8_t type;  // R_STATUS: built when sent; R_NONE: reason
  uint8_t reason;
  uint32_t conn;
} reply_t;

typedef struct {
  uint32_t token;
  uint64_t rx_us;  // board clock
  uint32_t conn;
} time_req_t;

K_MSGQ_DEFINE(ringcmdJobs, sizeof(job_t), 4, 4);
K_MSGQ_DEFINE(ringcmdReplies, sizeof(reply_t), 8, 4);
K_SEM_DEFINE(ringcmdWake, 0, 64);
K_MSGQ_DEFINE(ringcmdTimeReqs, sizeof(time_req_t), 8, 4);
K_SEM_DEFINE(ringcmdTimeWake, 0, 8);

static bool m_inited;
static uint32_t m_seq;               // ring frame numbers, from 1 (since boot)
static uint32_t m_period_ms;         // of the last ring start (for "nearest" at the ends)
static volatile bool m_fetch_busy;   // a 0xBA is queued or going out
static struct k_spinlock m_clock_lock;
static uint8_t m_last_clock = SNAPSHOT_CLOCK_NONE;
static volatile uint8_t m_ring_generation;  // the clock generation the ring's times were stored in
static void ringTimesCurrent(void);

static uint64_t le64(const uint8_t *p)
{
  return sys_get_le64(p);
}

static uint32_t le32(const uint8_t *p)
{
  return sys_get_le32(p);
}

void ringcmdInit(void)
{
  if (m_inited) {
    return;
  }
  if (psramCheckFinish()) {  // boot check (psram.h): waits until 2 s after boot
    ringInit(NULL, 0);
    m_inited = true;
    return;
  }
  // No PSRAM: the RAM past slot 0 and the encoders, once the camera has set up the frame pool.
  uint32_t ram_bytes = 0;
  uint8_t *ram = imageCodecReady() ? imageRam(&ram_bytes) : NULL;
  if (ram) {
    ringInit(ram, ram_bytes);
    m_inited = true;
  }
}

static void queueReply(uint8_t type, uint8_t reason)
{
  reply_t r = {type, reason, bleConnection()};
  if (k_msgq_put(&ringcmdReplies, &r, K_NO_WAIT) != 0) {
    NRF_LOG_RAW_INFO("%08d [ringcmd] reply queue full, reply 0x%02x dropped\n", systemTimeGetMs(), type);
    return;
  }
  k_sem_give(&ringcmdWake);
}

static bool queueJob(job_t *j)
{
  j->conn = bleConnection();
  if (k_msgq_put(&ringcmdJobs, j, K_NO_WAIT) != 0) {
    return false;
  }
  k_sem_give(&ringcmdWake);
  return true;
}

/*
 * The clock of the times this board gives out (INTERFACES C2, hub #124): the ring's clock once a ring
 * was started (mode 2: the bridge's, mode 3: the board's own; kept after 0xB8 0 for the frames left),
 * before that the bridge's once it sent a reference, else the board's. A change of this clock raises
 * the clock generation. The ring stores each frame's time on the ring's clock as taken at capture
 * (unchanged until it is fetched, INTERFACES C2) and its board time; when the generation changes
 * (bridge restart: the reference jumps) the bridge times are worked out again from the board times.
 */
static uint8_t clockInUse(void)
{
  uint8_t c = snapshotRingClock();
  if (c == SNAPSHOT_CLOCK_NONE) {
    c = timesyncHasReference() ? SNAPSHOT_CLOCK_BRIDGE : SNAPSHOT_CLOCK_LOCAL;
  }
  k_spinlock_key_t key = k_spin_lock(&m_clock_lock);
  if (m_last_clock != SNAPSHOT_CLOCK_NONE && c != m_last_clock) {
    timesyncBumpGeneration();
  }
  m_last_clock = c;
  k_spin_unlock(&m_clock_lock, key);
  ringTimesCurrent();
  return c;
}

static uint64_t toClock(uint64_t local_us, uint8_t clock)
{
  uint64_t b;
  if (clock == SNAPSHOT_CLOCK_BRIDGE && timesyncLocalToBridge(local_us, &b)) {
    return b;
  }
  return local_us;
}

static uint64_t toBridge(uint64_t local_us)
{
  return toClock(local_us, SNAPSHOT_CLOCK_BRIDGE);
}

// Before the ring's times are used or added to: a new clock generation re-bases bridge times.
static void ringTimesCurrent(void)
{
  uint8_t gen = timesyncGeneration();
  if (gen != m_ring_generation) {
    if (snapshotRingClock() == SNAPSHOT_CLOCK_BRIDGE && timesyncHasReference()) {
      ringRebase(toBridge);
      NRF_LOG_RAW_INFO("%08d [ring] clock generation %u: bridge times worked out again\n", systemTimeGetMs(), gen);
    }
    m_ring_generation = gen;
  }
}

static uint8_t psramCode(void)
{
  switch (psramState()) {
    case PSRAM_STATE_OK: return 0;
    case PSRAM_STATE_NO_ID: return 1;
    case PSRAM_STATE_BAD_AT_ONCE: return 2;
    case PSRAM_STATE_BAD_LATER: return 3;
    default: return 0xFF;  // still checking (sendStatus waits for the result)
  }
}

/* ---------------- main thread ---------------- */

bool ringcmdStore(const camera_frame_t *frame, bool send)
{
  ringcmdInit();
  if (!imageCodecReady()) {  // the encoders need the frame pool (camera started)
    return false;
  }
  // Stored on the ring's clock (mode 2: the bridge's, mode 3: the board's) and on the board's.
  clockInUse();  // re-bases the ring first if the clock generation changed
  uint64_t local = imageCaptureLocal();
  uint64_t t = toClock(local, snapshotRingClock());
  const ble_frame_header_t *h = imageHeader();
  ring_meta_t meta = {.integration = h->integration, .digital_gain = h->digital_gain, .analog_gain = h->analog_gain,
                      .flags = (h->flags & ~BLE_HEADER_COMMON_CLOCK) | BLE_HEADER_FROM_RING, .local_us = local};
  uint8_t format, quality;
  imageFormat(&format, &quality);
  uint32_t seq = m_seq + 1, us;
  bool jpeg = format == BLE_FORMAT_JPEG;
  bool ok = jpeg ? ringAppendJpeg(frame, quality, seq, t, &meta, &us) : ringAppend(frame, seq, t, &meta, &us);
  if (!ok) {
    NRF_LOG_RAW_INFO("%08d [ring] frame %u NOT stored (write errors %u, refused for the frame being sent %u)\n",
                     systemTimeGetMs(), seq, ringStats()->write_errors, ringStats()->pinned_fails);
    return false;
  }
  m_seq = seq;
  const ring_entry_t *e = ringNewest();
  // host/m2_test.py reads these lines (RTT) to check fetched frames against the stored CRC.
  // t: on the ring's clock (as R_FRAME gives it).
  NRF_LOG_RAW_INFO("%08d [ring] stored %u t %u.%03u ms: %s%u %u B crc %08x, %s %u us, %u frames %u KB\n",
                   systemTimeGetMs(), seq, (uint32_t)(t / 1000000), (uint32_t)(t / 1000 % 1000), jpeg ? "q" : "raw",
                   jpeg ? quality : 0, e->len, e->crc, jpeg ? "encode + write" : "write", us, ringCount(),
                   ringStats()->used_bytes / 1024);
  if (send) {
    job_t j = {.type = JOB_SEND, .seq = seq};
    if (!queueJob(&j)) {
      NRF_LOG_RAW_INFO("%08d [ringcmd] job queue full, frame %u not sent\n", systemTimeGetMs(), seq);
    }
  }
  return true;
}

static void fetchCommand(const uint8_t *d, uint8_t len)
{
  job_t j = {.type = JOB_FETCH, .mode = len >= 2 ? d[1] : 0xFF};
  bool ok;
  switch (j.mode) {
    case 0:
    case 1:
      ok = len >= 10;
      if (ok) {
        j.t1 = le64(d + 2);
      }
      break;
    case 2:
      ok = len >= 19;
      if (ok) {
        j.t1 = le64(d + 2);
        j.t2 = le64(d + 10);
        j.n = d[18];
        ok = j.t1 <= j.t2 && j.n >= 1 && j.n <= RINGCMD_RANGE_MAX;
      }
      break;
    case 3:
      ok = len >= 6;
      if (ok) {
        j.seq = le32(d + 2);
      }
      break;
    default:
      ok = false;
  }
  if (!ok) {
    NRF_LOG_RAW_INFO("%08d [ringcmd] bad fetch command (mode %u, %u bytes)\n", systemTimeGetMs(), j.mode, len);
    queueReply(R_NONE, R_NONE_BAD_ARGS);
    return;
  }
  // No bridge reference, and no ring on the board's clock (0xB8 3) either: not synced, as before hub #124
  // (INTERFACES C2: mode 2 and an unsynced board answer reason 5).
  if (snapshotRingClock() != SNAPSHOT_CLOCK_LOCAL && !timesyncHasReference()) {
    queueReply(R_NONE, R_NONE_NOT_SYNCED);
    return;
  }
  if (m_fetch_busy) {
    queueReply(R_NONE, R_NONE_BUSY);
    return;
  }
  m_fetch_busy = true;
  if (!queueJob(&j)) {
    m_fetch_busy = false;
    queueReply(R_NONE, R_NONE_BUSY);
  }
}

void ringcmdCommand(const ble_command_t *cmd)
{
  const uint8_t *d = cmd->data;
  switch (d[0]) {
    case SNAPSHOT_CMD_TIMED: {
      uint8_t mode = cmd->len >= 2 ? d[1] : 0xFF;
      if (mode == 1) {
        snapshotTimedCommand(d, cmd->len);  // no reply (F5)
        break;
      }
      if (mode == 0) {
        snapshotStop();
        queueReply(R_STATUS, 0);
        break;
      }
      uint16_t period = cmd->len >= 4 ? sys_get_le16(d + 2) : 0;
      bool ok = (mode == 2 || (mode == 3 && cmd->len >= 12)) && period >= SNAPSHOT_PERIOD_MIN_MS &&
                period <= SNAPSHOT_PERIOD_MAX_MS;
      if (!ok) {
        NRF_LOG_RAW_INFO("%08d [ringcmd] bad 0xB8: mode %u, period %u ms (%u bytes)\n", systemTimeGetMs(), mode, period,
                         cmd->len);
        queueReply(R_NONE, R_NONE_BAD_ARGS);
        break;
      }
      // Mode 2: the bridge's clock (needs a reference); mode 3: the board's own (hub #124).
      uint8_t clock = mode == 3 ? SNAPSHOT_CLOCK_LOCAL : SNAPSHOT_CLOCK_BRIDGE;
      if (clock == SNAPSHOT_CLOCK_BRIDGE && !timesyncHasReference()) {
        queueReply(R_NONE, R_NONE_NOT_SYNCED);
        break;
      }
      ringcmdInit();
      uint8_t running = snapshotMode();
      bool same = (running == SNAPSHOT_MODE_RING && mode == 2) || (running == SNAPSHOT_MODE_RING_LOCAL && mode == 3);
      if (!same) {
        ringReset();  // a new start empties the ring (also 2 <-> 3: one ring never mixes clocks)
        m_ring_generation = timesyncGeneration();
      }
      m_period_ms = period;
      snapshotRingStart(period, clock, mode == 3 ? le64(d + 4) : 0);
      queueReply(R_STATUS, 0);
      break;
    }
    case RINGCMD_STATUS:
      queueReply(R_STATUS, 0);
      break;
    case RINGCMD_FETCH:
      fetchCommand(d, cmd->len);
      break;
  }
}

/* ---------------- ring sender thread ---------------- */

typedef struct __packed {
  uint8_t state;
  uint16_t period;
  uint8_t format;
  uint8_t quality;
  uint16_t frames;
  uint32_t oldest_seq;
  uint64_t oldest_us;
  uint32_t newest_seq;
  uint64_t newest_us;
  uint64_t now_us;
  uint16_t used_kb;
  uint16_t total_kb;
  uint16_t skipped;
  uint32_t overwritten;
  uint8_t psram;
  uint8_t synced;
  uint8_t camera;  // CAMERA_STATE_* (hub #92, added at the end: old hosts read the first 51 bytes)
  uint8_t generation;     // clock generation (hub #124, INTERFACES C2: byte 53)
  uint16_t grid_changes;  // new ring grids while it ran, since its start (hub #124: placed by fw-mac)
  uint16_t battery_mv;    // hub #145 / INTERFACES draft (hub PR #144): bytes 56-57, 0 = not read / no PMIC
  uint8_t battery_pct;    // byte 58: 0-100 estimated from the voltage, 255 = unknown
} status_t;
BUILD_ASSERT(sizeof(status_t) == 58, "R_STATUS content is 58 bytes (INTERFACES C2 + battery, hub PR #144)");

typedef struct __packed {
  uint32_t token;
  uint64_t rx_us;  // the 0xBB write arrived (controlWrite)
  uint64_t tx_us;  // this reply went to the BLE stack
  uint8_t clock;   // SNAPSHOT_CLOCK_LOCAL / _BRIDGE
  uint8_t generation;
} time_reply_t;
BUILD_ASSERT(sizeof(time_reply_t) == 22, "R_TIME content is 22 bytes (INTERFACES C2)");

typedef struct __packed {
  uint8_t reason;
  uint64_t oldest_us;
  uint64_t newest_us;
} none_t;

typedef struct __packed {
  uint32_t seq;
  uint64_t capture_us;
  uint32_t length;
} frame_reply_t;

static bool psramSettled(void)
{
  psram_state_t st = psramState();
  return st != PSRAM_STATE_UNCHECKED && st != PSRAM_STATE_WAITING;
}

static void sendStatus(void)
{
  // Within 2 s of boot the PSRAM check is still running: wait for it (and the ring set up after
  // it, main thread), so the PSRAM state is one of INTERFACES C2's values (at most ~2.5 s).
  for (int i = 0; i < 50 && (!psramSettled() || (psramState() == PSRAM_STATE_OK && ringCapacity() == 0)); i++) {
    k_sleep(K_MSEC(50));
  }
  status_t s = {0};
  s.state = snapshotMode();
  s.period = snapshotPeriodMs();
  uint8_t format, quality;
  imageFormat(&format, &quality);
  s.format = format;
  s.quality = quality;
  uint8_t clock = clockInUse();
  ringLock();
  s.frames = (uint16_t)ringCount();
  const ring_entry_t *o = ringAt(0), *n = ringNewest();
  if (o) {
    s.oldest_seq = o->seq;
    s.oldest_us = o->capture_us;  // the ring's clock = the clock in use once a ring was started
    s.newest_seq = n->seq;
    s.newest_us = n->capture_us;
  }
  s.used_kb = (uint16_t)(ringStats()->used_bytes / 1024);
  s.total_kb = (uint16_t)(ringCapacity() / 1024);
  s.overwritten = ringStats()->evicted;
  ringUnlock();
  uint32_t skips = snapshotRingSkips();
  s.skipped = skips > UINT16_MAX ? UINT16_MAX : (uint16_t)skips;
  s.psram = psramCode();
  s.synced = timesyncHasReference();
  s.now_us = toClock(timesyncLocalUs(), clock);
  s.camera = cameraState();
  s.generation = timesyncGeneration();
  uint32_t grids = snapshotGridChanges();
  s.grid_changes = grids > UINT16_MAX ? UINT16_MAX : (uint16_t)grids;
  powerBattery(&s.battery_mv, &s.battery_pct);
  bleSendReply(R_STATUS, &s, sizeof(s));
  NRF_LOG_RAW_INFO("%08d [ringcmd] R_STATUS: state %u, period %u, %u frames (%u..%u), %u/%u KB, skipped %u, "
                   "overwritten %u, psram %u, synced %u, camera %u, clock %u gen %u, grids %u\n", systemTimeGetMs(), s.state,
                   s.period, s.frames, s.oldest_seq, s.newest_seq, s.used_kb, s.total_kb, s.skipped, s.overwritten, s.psram,
                   s.synced, s.camera, clock, s.generation, s.grid_changes);
}

static void sendNone(uint8_t reason)
{
  none_t r = {.reason = reason};
  clockInUse();
  ringLock();
  if (ringCount()) {
    r.oldest_us = ringAt(0)->capture_us;
    r.newest_us = ringNewest()->capture_us;
  }
  ringUnlock();
  bleSendReply(R_NONE, &r, sizeof(r));
  NRF_LOG_RAW_INFO("%08d [ringcmd] R_NONE %u\n", systemTimeGetMs(), reason);
}

static void drainReplies(void)
{
  reply_t r;
  while (k_msgq_get(&ringcmdReplies, &r, K_NO_WAIT) == 0) {
    if (r.conn != bleConnection()) {
      continue;  // asked on a connection that has dropped
    }
    if (r.type == R_STATUS) {
      sendStatus();
    } else {
      sendNone(r.reason);
    }
  }
}

typedef struct {
  ring_entry_t e;
  uint32_t crc;
} send_ctx_t;

static size_t readEntry(void *ctx, uint32_t offset, uint8_t *dst, size_t n)
{
  send_ctx_t *c = ctx;
  if (!ringRead(&c->e, offset, dst, n)) {
    return 0;
  }
  c->crc = crc32_ieee_update(c->crc, dst, n);
  return n;
}

// R_FRAME + the frame with this number; false if it is gone or the link failed.
static bool sendSeq(uint32_t seq)
{
  send_ctx_t c = {0};
  ringLock();
  const ring_entry_t *e = ringFindSeq(seq);
  if (e) {
    c.e = *e;
    ringPin(seq);
  }
  ringUnlock();
  if (!e) {
    NRF_LOG_RAW_INFO("%08d [ringcmd] frame %u no longer in the ring\n", systemTimeGetMs(), seq);
    return false;
  }
  uint8_t clock = clockInUse();
  uint64_t t = c.e.capture_us;
  frame_reply_t fr = {.seq = c.e.seq, .capture_us = t, .length = c.e.len};
  ble_frame_header_t h = {
    .width = c.e.width, .height = c.e.height, .format = c.e.format, .quality = c.e.quality, .length = c.e.len,
    .capture_us = (uint32_t)t, .frame_id = (uint16_t)c.e.seq, .integration = c.e.integration,
    .analog_gain = c.e.analog_gain, .digital_gain = c.e.digital_gain,
    .flags = c.e.flags | BLE_HEADER_FROM_RING | (clock == SNAPSHOT_CLOCK_BRIDGE ? BLE_HEADER_COMMON_CLOCK : 0),
  };
  uint32_t t0 = systemTimeGetMs();
  bleLock();
  bool ok = bleSendReply(R_FRAME, &fr, sizeof(fr)) && bleSendImage(&h, readEntry, &c);
  bleUnlock();
  ringPin(0);
  NRF_LOG_RAW_INFO("%08d [ringcmd] sent %u (%u B) in %u ms: crc %08x %s\n", systemTimeGetMs(), seq, c.e.len,
                   systemTimeGetMs() - t0, c.crc, !ok ? "SEND FAILED" : (c.crc == c.e.crc ? "ok" : "CRC MISMATCH"));
  return ok;
}

static void fetch(const job_t *j)
{
  uint32_t seqs[RINGCMD_RANGE_MAX];
  uint32_t count = 0;
  int reason = -1;
  uint8_t clock = clockInUse();
  uint64_t now = toClock(timesyncLocalUs(), clock);
  uint8_t mode = snapshotMode();
  bool running = mode == SNAPSHOT_MODE_RING || mode == SNAPSHOT_MODE_RING_LOCAL;
  uint64_t half = (uint64_t)m_period_ms * 500;  // half a period, us

  ringLock();
  uint32_t n = ringCount();
  const ring_entry_t *o = ringAt(0), *nw = ringNewest();
  if (n == 0) {
    reason = R_NONE_EMPTY;
  } else {
    switch (j->mode) {
      case 0:  // nearest; a frame before the oldest / after the newest may be (have been) closer
        if (j->t1 + half < o->capture_us) {
          reason = R_NONE_OVERWRITTEN;
        } else if (running && j->t1 > nw->capture_us + half) {
          reason = R_NONE_NOT_YET;
        } else {
          seqs[count++] = ringFindNearest(j->t1)->seq;
        }
        break;
      case 1:  // at or before t; while the ring runs a t still to come may get a later frame
        if (j->t1 < o->capture_us) {
          reason = R_NONE_OVERWRITTEN;
        } else if (running && j->t1 > now) {
          reason = R_NONE_NOT_YET;
        } else {
          seqs[count++] = ringFindAtOrBefore(j->t1)->seq;
        }
        break;
      case 2:  // [t1, t2], oldest first, at most n
        for (uint32_t i = ringFirstAtOrAfter(j->t1); i < n && count < j->n && ringAt(i)->capture_us <= j->t2; i++) {
          seqs[count++] = ringAt(i)->seq;
        }
        if (count == 0) {
          reason = j->t2 < o->capture_us ? R_NONE_OVERWRITTEN : R_NONE_NOT_YET;  // inside: none taken in it
        }
        break;
      case 3:
        if (j->seq < o->seq) {
          reason = R_NONE_OVERWRITTEN;
        } else if (j->seq > nw->seq) {
          reason = R_NONE_NOT_YET;
        } else if (ringFindSeq(j->seq)) {
          seqs[count++] = j->seq;
        } else {
          reason = R_NONE_OVERWRITTEN;  // a number that was never stored (failed write)
        }
        break;
    }
  }
  ringUnlock();

  if (reason >= 0) {
    sendNone((uint8_t)reason);
    return;
  }
  uint8_t sent = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (j->conn != bleConnection()) {
      return;  // disconnected: the rest is dropped, the host asks again
    }
    if (i > 0) {
      drainReplies();  // other replies between two frames
    }
    if (sendSeq(seqs[i])) {
      sent++;
    }
  }
  if (j->mode == 2) {
    bleSendReply(R_DONE, &sent, 1);
    NRF_LOG_RAW_INFO("%08d [ringcmd] R_DONE %u\n", systemTimeGetMs(), sent);
  } else if (sent == 0) {
    sendNone(R_NONE_OVERWRITTEN);  // overwritten between the lookup and the send
  }
}

static void txThread(void *a, void *b, void *c)
{
  for (;;) {
    k_sem_take(&ringcmdWake, K_FOREVER);
    drainReplies();
    job_t j;
    if (k_msgq_get(&ringcmdJobs, &j, K_NO_WAIT) == 0) {
      if (j.conn != bleConnection()) {
        if (j.type == JOB_FETCH) {
          m_fetch_busy = false;
        }
        continue;  // queued on a connection that has dropped
      }
      if (j.type == JOB_SEND) {
        sendSeq(j.seq);
      } else {
        fetch(&j);
        m_fetch_busy = false;
      }
      drainReplies();
    }
  }
}
K_THREAD_DEFINE(ringcmdTx, TX_STACK, txThread, NULL, NULL, NULL, TX_PRIORITY, 0, 0);

/* ---------------- R_TIME (0xBB) ---------------- */

// BT RX thread: the write's arrival time is taken in controlWrite (ble.c) before anything else.
static void timeRequest(uint32_t token, uint64_t rx_us)
{
  time_req_t r = {token, rx_us, bleConnection()};
  if (k_msgq_put(&ringcmdTimeReqs, &r, K_NO_WAIT) == 0) {
    k_sem_give(&ringcmdTimeWake);
  }
}

static bool timePending(void)
{
  return k_msgq_num_used_get(&ringcmdTimeReqs) > 0;
}

static uint8_t m_time_clock;  // of the R_TIME being sent (the data channel is held meanwhile)

// Right before the reply goes to the stack: its send time.
static void timeFill(uint8_t *packet)
{
  uint64_t tx = toClock(timesyncLocalUs(), m_time_clock);
  sys_put_le64(tx, packet + 3 + offsetof(time_reply_t, tx_us));
}

// With the data channel held (time thread, or a frame sender between two packets).
static void timeSendAll(void)
{
  time_req_t r;
  while (k_msgq_get(&ringcmdTimeReqs, &r, K_NO_WAIT) == 0) {
    if (r.conn != bleConnection()) {
      continue;
    }
    m_time_clock = clockInUse();
    time_reply_t t = {.token = r.token, .rx_us = toClock(r.rx_us, m_time_clock), .clock = m_time_clock,
                      .generation = timesyncGeneration()};
    bleSendReplyFill(R_TIME, &t, sizeof(t), timeFill);
  }
}

static void timeThread(void *a, void *b, void *c)
{
  bleSetTimeRequestHandler(timeRequest);
  bleSetPriorityReply(timePending, timeSendAll);
  for (;;) {
    k_sem_take(&ringcmdTimeWake, K_FOREVER);
    bleLock();  // a frame going out sends it between its packets; then nothing is left here
    timeSendAll();
    bleUnlock();
  }
}
K_THREAD_DEFINE(ringcmdTime, TIME_STACK, timeThread, NULL, NULL, NULL, TIME_PRIORITY, 0, 0);
