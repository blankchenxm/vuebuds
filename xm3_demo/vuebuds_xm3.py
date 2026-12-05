"""Talk to the two V3 camera boards ("mustardL" / "mustardR") over Bluetooth LE from a Mac.

Only needs `bleak` (pip install bleak). See README.md for the protocol. Main entry points:

    boards = await find_boards()                 # {"L": BLEDevice, "R": BLEDevice}
    left, right = Board(boards["L"]), Board(boards["R"])
    await left.connect(); await right.connect()
    await left.set_jpeg(); await right.set_jpeg()
    pair = await snap_pair(left, right)          # one VGA JPEG from each board, taken right away
    pair = await capture_pair(left, right)       # or: same instant to within 1 ms, ~0.8 s later
    pair.left.jpeg, pair.right.jpeg, pair.skew_ms

No encryption, no pairing: anyone in radio range can connect. Lab use only.
"""
import asyncio
import random
import struct
import time
from dataclasses import dataclass, field
from typing import Optional

from bleak import BleakClient, BleakScanner

NAME_PREFIX = "mustard"
_BASE = "47ea{:04x}-a0e4-554e-5282-0afcd3246970"
SERVICE_UUID = _BASE.format(0x1400)
DATA_UUID = _BASE.format(0x1402)     # notify: pictures and replies
CONTROL_UUID = _BASE.format(0x1403)  # write: commands

# commands (first byte written to CONTROL_UUID)
CMD_SNAPSHOT = 0xB2   # take one picture now and send it
CMD_FORMAT = 0xB3     # <format u8> <quality u8>: 0 raw, 2 JPEG
CMD_RING = 0xB8       # 0 = stop; 3 <period u16 ms> <T0 u64 us>: a picture at T0 + k*period (board clock), kept on the board
CMD_STATUS = 0xB9     # -> R_STATUS
CMD_FETCH = 0xBA      # 3 <frame number u32>: send that stored picture (R_FRAME, then the picture)
CMD_TIME = 0xBB       # <token u32> -> R_TIME (board clock when the command arrived)
FORMAT_JPEG = 2

# notification = [sequence u8, flags u8, payload...]
FLAG_START = 0x01      # first packet of a picture
FLAG_HEADER_V2 = 0x02  # ... and it starts with the 22-byte header below
FLAG_REPLY = 0x04      # a reply to 0xB8 / 0xB9 / 0xBA / 0xBB, not part of a picture
HEADER = struct.Struct("<HHBBIIHHBHB")  # width, height, format, quality, length, capture_us (low 32 bits),
#                                         frame id, integration, analog gain, digital gain, flags
R_STATUS, R_FRAME, R_NONE, R_DONE, R_TIME = 1, 2, 3, 4, 5
STATUS = struct.Struct("<BHBBHIQIQQHHHIBBBBH")  # 55 bytes, then battery mV u16 + % u8 (58)
STATUS_NAMES = ("state", "period", "format", "quality", "frames", "oldest_seq", "oldest_us", "newest_seq",
                "newest_us", "now_us", "used_kb", "total_kb", "skipped", "overwritten", "psram", "synced",
                "camera", "generation", "grid_changes")


@dataclass
class Picture:
    jpeg: bytes
    width: int
    height: int
    capture_us: int            # board clock (from R_FRAME when fetched from the ring, else the header's low 32 bits)
    packets: int
    lost_packets: int
    transfer_s: float          # first to last packet
    received_at: float         # time.monotonic() of the last packet
    exposure: dict = field(default_factory=dict)


async def find_boards(seconds: float = 8.0) -> dict:
    """Scan for "mustardL" / "mustardR" by the name in the advertisement itself. Returns {"L": dev, "R": dev}
    (a side is missing if not seen). Two boards on the same side raise an error."""
    seen, dup, done = {}, [], asyncio.Event()

    def cb(dev, adv):
        name = adv.local_name or ""
        if name in (NAME_PREFIX + "L", NAME_PREFIX + "R"):
            side = name[-1]
            if side in seen and seen[side].address != dev.address:
                dup.append(side)
            seen[side] = dev
            if len(seen) == 2:
                done.set()

    async with BleakScanner(cb):
        try:
            await asyncio.wait_for(done.wait(), seconds)
        except asyncio.TimeoutError:
            pass
    if dup:
        raise RuntimeError(f"two boards advertise as {NAME_PREFIX}{dup[0]}")
    return seen


class Board:
    """One connection: commands, replies and pictures. All times in time.monotonic() seconds."""

    def __init__(self, device, name: Optional[str] = None):
        self.device = device
        self.name = name or getattr(device, "name", None) or str(device)
        self.client: Optional[BleakClient] = None
        self.offset_us: Optional[float] = None  # board clock - this computer's clock (us), from sync_clock()
        self.offset_err_us: Optional[float] = None
        self._replies = []
        self._pictures = []
        self._event = asyncio.Event()
        self._buf = None
        self._hdr = None
        self._t0 = 0.0
        self._packets = 0
        self._lost = 0
        self._last_seq = None

    # ---- connection ----

    async def connect(self, timeout: float = 20.0):
        self.client = BleakClient(self.device, timeout=timeout)
        await self.client.connect()
        await self.client.start_notify(DATA_UUID, self._notify)
        await asyncio.sleep(0.3)

    async def disconnect(self):
        if self.client and self.client.is_connected:
            await self.client.disconnect()

    async def write(self, data: bytes):
        await self.client.write_gatt_char(CONTROL_UUID, data, response=False)  # write without response (the control characteristic)

    # ---- notifications ----

    def _notify(self, _, data: bytearray):
        now = time.monotonic()
        if len(data) < 2:
            return
        seq, flags, payload = data[0], data[1], bytes(data[2:])
        if self._last_seq is not None and (seq - self._last_seq - 1) & 0xFF:
            self._lost += (seq - self._last_seq - 1) & 0xFF
        self._last_seq = seq
        if flags & FLAG_REPLY:
            if payload:
                self._replies.append((now, payload[0], payload[1:]))
                self._event.set()
            return
        if flags & FLAG_START:
            if len(payload) < HEADER.size or not flags & FLAG_HEADER_V2:
                self._buf = None
                return
            self._hdr = HEADER.unpack_from(payload)
            self._buf = bytearray(payload[HEADER.size:])
            self._t0, self._packets, self._lost = now, 1, 0
        elif self._buf is not None:
            self._buf += payload
            self._packets += 1
        else:
            return
        w, h, fmt, q, length, cap32, fid, integ, again, dgain, hflags = self._hdr
        if len(self._buf) >= length:
            self._pictures.append(Picture(bytes(self._buf[:length]), w, h, cap32, self._packets, self._lost,
                                          now - self._t0, now,
                                          {"integration": integ, "analog_gain": again, "digital_gain": dgain}))
            self._buf = None
            self._event.set()

    async def _wait(self, predicate, timeout: float):
        t_end = time.monotonic() + timeout
        while True:
            r = predicate()
            if r is not None:
                return r
            left = t_end - time.monotonic()
            if left <= 0:
                return None
            self._event.clear()
            try:
                await asyncio.wait_for(self._event.wait(), left)
            except asyncio.TimeoutError:
                pass

    async def request(self, data: bytes, kind: int, timeout: float = 5.0, match=None):
        n = len(self._replies)
        t_sent = time.monotonic()
        await self.write(data)
        r = await self._wait(lambda: next((x for x in self._replies[n:] if x[1] == kind and (match is None or match(x[2])))
                                          , None), timeout)
        return t_sent, r

    # ---- commands ----

    async def status(self) -> Optional[dict]:
        _, r = await self.request(bytes([CMD_STATUS]), R_STATUS)
        if not r:
            return None
        body = r[2]
        f = dict(zip(STATUS_NAMES, STATUS.unpack_from(body)))
        if len(body) >= STATUS.size + 3:
            mv, pct = struct.unpack_from("<HB", body, STATUS.size)
            f["battery_mv"], f["battery_pct"] = (mv or None), (None if pct == 255 else pct)
        return f

    async def set_jpeg(self, quality: int = 85):
        await self.write(bytes([CMD_FORMAT, FORMAT_JPEG, quality]))

    async def snapshot(self, timeout: float = 15.0) -> Optional[Picture]:
        """0xB2: the board takes one picture now and sends it (about 1-3 s for VGA JPEG)."""
        n = len(self._pictures)
        await self.write(bytes([CMD_SNAPSHOT]))
        return await self._wait(lambda: self._pictures[n] if len(self._pictures) > n else None, timeout)

    async def board_time(self):
        """0xBB: returns (sent, received, board_us): the board's clock when the command arrived."""
        token = random.getrandbits(32)
        t1, r = await self.request(bytes([CMD_TIME]) + struct.pack("<I", token), R_TIME, 2.0,
                                   lambda b: struct.unpack_from("<I", b)[0] == token)
        if not r:
            return None
        rx_us = struct.unpack_from("<Q", r[2], 4)[0]
        return t1, r[0], rx_us

    async def sync_clock(self, rounds: int = 8):
        """Offset between the board's clock and time.monotonic(): the round trip with the shortest
        reply time wins; the command arrives somewhere inside it (error = half of it)."""
        best = None
        for _ in range(rounds):
            r = await self.board_time()
            if r and (best is None or r[1] - r[0] < best[1] - best[0]):
                best = r
            await asyncio.sleep(0.02)
        if best is None:
            raise RuntimeError(f"{self.name}: no R_TIME reply")
        t1, t2, rx_us = best
        self.offset_us = rx_us - (t1 + t2) / 2 * 1e6
        self.offset_err_us = (t2 - t1) / 2 * 1e6
        return self.offset_us

    def to_board_us(self, t: float) -> int:
        return int(t * 1e6 + self.offset_us)

    def from_board_us(self, us: int) -> float:
        return (us - self.offset_us) / 1e6

    async def ring_at(self, t0_us: int, period_ms: int = 2000):
        """0xB8 3: pictures at t0 + k*period on the board's clock, kept on the board (not sent)."""
        await self.request(bytes([CMD_RING, 3]) + struct.pack("<HQ", period_ms, t0_us), R_STATUS)

    async def ring_stop(self):
        await self.request(bytes([CMD_RING, 0]), R_STATUS)

    async def fetch_first_after(self, t0_us: int, timeout: float = 10.0) -> Optional[Picture]:
        """Wait until a stored picture taken at or after t0 exists, then fetch it (0xBA 3)."""
        t_end = time.monotonic() + timeout
        while time.monotonic() < t_end:
            st = await self.status()
            if st and st["frames"] and st["newest_us"] >= t0_us - 20000:
                seq = st["newest_seq"]  # the first one at or after t0 (the next is a period later)
                n_pic = len(self._pictures)
                _, r = await self.request(bytes([CMD_FETCH, 3]) + struct.pack("<I", seq), R_FRAME, 5.0)
                if not r:
                    return None
                _, cap_us, length = struct.unpack_from("<IQI", r[2])
                pic = await self._wait(lambda: self._pictures[n_pic] if len(self._pictures) > n_pic else None, 15.0)
                if pic:
                    pic.capture_us = cap_us
                return pic
            await asyncio.sleep(0.15)
        return None


@dataclass
class Pair:
    left: Picture
    right: Picture
    skew_ms: Optional[float]  # right capture - left capture, on this computer's clock (None: clocks not synced)
    latency_s: float      # from the call to both pictures received
    t_target: float       # time.monotonic(): when the pictures were requested (snap_pair) / scheduled for (capture_pair)


async def snap_pair(left: Board, right: Board, timeout: float = 15.0) -> Pair:
    """The simple way (default): send "take one picture" (0xB2) to both boards at once; each takes one
    picture right away and sends it back. The two shutters can differ by up to about one connection
    interval (tens of ms), because each board gets the command on its own Bluetooth link.
    skew_ms is filled in if both clocks were synced before (sync_clock()), else None."""
    t_call = time.monotonic()
    pics = await asyncio.gather(left.snapshot(timeout), right.snapshot(timeout))
    if not all(pics):
        raise RuntimeError("a picture did not arrive: " + ", ".join(b.name for b, p in zip((left, right), pics) if not p))
    skew = None
    if left.offset_us is not None and right.offset_us is not None:
        def full_us(b, pic):  # the header carries the low 32 bits of the board's clock
            now = b.to_board_us(pic.received_at)
            return now - ((now - pic.capture_us) % (1 << 32))
        skew = (right.from_board_us(full_us(right, pics[1])) - left.from_board_us(full_us(left, pics[0]))) * 1000
    return Pair(pics[0], pics[1], skew, max(p.received_at for p in pics) - t_call, t_call)


async def capture_pair(left: Board, right: Board, lead_s: float = 0.6, resync: bool = True) -> Pair:
    """Both boards take one VGA JPEG at the same instant: sync both clocks (0xBB), pick a moment
    lead_s ahead, start each board's ring at that moment on its own clock (0xB8 3), fetch the stored
    pictures (0xBA 3), stop the rings (0xB8 0). The boards stay idle otherwise."""
    t_call = time.monotonic()
    if resync or left.offset_us is None or right.offset_us is None:
        await asyncio.gather(left.sync_clock(), right.sync_clock())
    t_target = time.monotonic() + lead_s
    t0 = {b: b.to_board_us(t_target) for b in (left, right)}
    await asyncio.gather(*(b.ring_at(t0[b]) for b in (left, right)))
    pics = await asyncio.gather(*(b.fetch_first_after(t0[b]) for b in (left, right)))
    await asyncio.gather(left.ring_stop(), right.ring_stop())
    if not all(pics):
        raise RuntimeError("a picture did not arrive: " + ", ".join(b.name for b, p in zip((left, right), pics) if not p))
    skew = (right.from_board_us(pics[1].capture_us) - left.from_board_us(pics[0].capture_us)) * 1000
    return Pair(pics[0], pics[1], skew, max(p.received_at for p in pics) - t_call, t_target)


async def prepare(left: Board, right: Board):
    """First picture after power-on starts the camera (~1 s, not stored): do it once up front so the
    first capture_pair() is as fast as the rest. JPEG quality 85."""
    for b in (left, right):
        await b.set_jpeg(85)
    await asyncio.gather(left.sync_clock(), right.sync_clock())
    far = time.monotonic() + 30
    await asyncio.gather(*(b.ring_at(b.to_board_us(far), 60000) for b in (left, right)))
    await asyncio.sleep(2.5)
    await asyncio.gather(left.ring_stop(), right.ring_stop())
