"""Direct BLE (no bridge) from this computer to one or two V3 boards: speed and round trips (hub #119).

No firmware change, no J-Link: the boards run what is on them. Every connection starts a fresh
board (a disconnect reboots it), so a stream and pictures need two connections (one boot uses
either 0xB1 or 0xB2).

  python direct_test.py scan                       # list "mustard*" boards (macOS: per-Mac UUIDs; V3 names its side)
  python direct_test.py scan --save v3-left        # exactly one board on: store its UUID as v3-left
  python direct_test.py speed --board v3-left [--duration 30] [--pictures 10] [--label T1]
  python direct_test.py speed --board v3-left v3-right --label T3      # both at once
  python direct_test.py speed --board v3-left v3-right --pictures 0 --no-reboot   # stream only, no 0xBC (hub #268)
  python direct_test.py rtt --board v3-left [v3-right] --count 300 --state one|two|two+xm3

speed: (1) 0xB1 stream for --duration s: KB/s of notification payload per board, from the first
       notification to the end; packets per connection event and the event spacing (an estimate of
       the connection interval: macOS does not report it, and without J-Link there is no RTT log);
       (2) new connection: 0xB3 JPEG q85, one warm-up 0xB2, then --pictures times 0xB2 to all boards at
       once: command -> first packet -> picture complete, per board, and the left / right arrival gap.
       0xB2 needs no time reference (the ring buffer, 0xB8 2, does).
rtt:   0xB9 status --count times per board (all boards at once), ring buffer stopped (as after boot).
       One JSON line per reply: side, m1 (time.monotonic() before the write), m2 (reply received),
       b_us (R_STATUS now_us: the board's RTC0 in us since boot, no bridge reference), state, wall.
       The board reads its clock when it builds the reply, not when the command arrives.

Results: logs/direct/<time>-<label>/result.json (and rtt.jsonl); events.jsonl is written as the run goes
(connect, commands, first packet, bytes per second while streaming, disconnect; time.time()), so an
interrupted run still has exact times. Every transfer has a window
{what, start_wall, end_wall} (time.time()) to line it up with a recording made at the same time.
No pictures are saved.
"""
import argparse
import asyncio
import datetime
import json
import os
import pathlib
import statistics
import sys
import time

from bleak import BleakClient, BleakScanner

import protocol

HERE = pathlib.Path(__file__).resolve().parent
SIDE = {"v3-left": "left", "v3-right": "right", "alif-left": "left", "alif-right": "right"}
WALL0 = time.time() - time.monotonic()  # monotonic -> wall clock (time.time())
EVENTS = None  # events.jsonl of this run, written as things happen (survives an interrupted run)


def event(what: str, **kw):
    if EVENTS:
        EVENTS.write(json.dumps({"wall": round(time.time(), 4), "what": what, **kw}) + "\n")
        EVENTS.flush()


def wall(t_mono: float) -> float:
    return round(WALL0 + t_mono, 4)


def pct(xs, p):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(round(p / 100 * (len(xs) - 1))))] if xs else None


class Link:
    """One direct connection: notifications timed on arrival, frames and replies reassembled."""

    def __init__(self, name: str):
        self.name = name
        self.target = None  # resolved in connect(): by the advertised side first, else the saved UUID
        self.client = None
        self.arrivals = []  # (monotonic, payload bytes)
        self.frames = []
        self.replies = []
        self.events = []
        self.new_frame = asyncio.Event()
        self.new_reply = asyncio.Event()
        self.transfers = []  # [R_FRAME arrived, frame complete] (monotonic): a fetched frame going out
        self.asm = protocol.FrameAssembler(self._frame, self.events.append, self._reply)

    def _frame(self, f):
        self.frames.append(f)
        if self.transfers and self.transfers[-1][1] is None:
            self.transfers[-1][1] = f.completed_at
        self.new_frame.set()

    def _reply(self, r):
        self.replies.append(r)
        if r.kind == protocol.R_FRAME:
            self.transfers.append([r.received_at, None])
        self.new_reply.set()

    async def request(self, cmd: bytes, kind, timeout: float = 5.0, match=None, kinds=()):
        """Write cmd, wait for the first reply of this kind after it (match(reply) -> bool narrows it).
        Returns (time.monotonic() just before the write, reply or None)."""
        n = len(self.replies)
        m1 = time.monotonic()
        await self.write(cmd)
        t_end = m1 + timeout
        while True:
            for r in self.replies[n:]:
                if (r.kind == kind or r.kind in kinds) and (match is None or match(r)):
                    return m1, r
            n = len(self.replies)
            left = t_end - time.monotonic()
            if left <= 0:
                return m1, None
            self.new_reply.clear()
            try:
                await asyncio.wait_for(self.new_reply.wait(), left)
            except asyncio.TimeoutError:
                pass

    async def rtime(self, token: int, timeout: float = 2.0):
        """0xBB -> R_TIME. Returns (m1, reply); reply.received_at is m2."""
        return await self.request(protocol.time_command(token), protocol.R_TIME, timeout,
                                  lambda r: r.fields.get("token") == token & 0xFFFFFFFF)

    async def status(self, timeout: float = 5.0):
        return await self.request(protocol.status_command(), protocol.R_STATUS, timeout)

    def _notify(self, _, data: bytearray):
        if not self.arrivals:
            event("first packet", board=self.name)
        self.arrivals.append((time.monotonic(), max(0, len(data) - 2)))
        self.asm.feed(bytes(data))

    async def connect(self):
        dev = None
        side = protocol.SIDE_OF_HOST_NAME.get(self.name)
        if os.environ.get("VUEBUDS_BY_UUID"):  # two pairs of boards with the same names in range (hub #142)
            side = None
        if side:  # V3 firmware that names its side (mustardL / mustardR): no saved UUID needed
            dev = (await protocol.scan_sides(8.0, want=[side])).get(side)
        if dev is None:  # plain "mustard" (older firmware, DK): the UUID / address saved for this board
            self.target = protocol.ble_target(self.name)
            dev = await BleakScanner.find_device_by_address(self.target, timeout=20.0)
        if dev is None:
            raise RuntimeError(f"{self.name}: not advertising ({self.target or 'no mustard' + side})")
        self.target = dev.address
        self.client = BleakClient(dev, timeout=20.0,
                                  disconnected_callback=lambda _: event("disconnected", board=self.name))
        await self.client.connect()
        await self.client.start_notify(protocol.DATA_UUID, self._notify)
        event("connected", board=self.name, mtu=self.client.mtu_size)
        return self.client.mtu_size

    async def write(self, cmd: bytes):
        if cmd[0] != protocol.CMD_STATUS:
            event("command", board=self.name, cmd=cmd.hex())
        await self.client.write_gatt_char(protocol.CONTROL_UUID, cmd, response=False)

    async def close(self, reboot: bool = False):
        """Disconnect. Since hub #124 the board keeps running after a disconnect; reboot=True sends 0xBC
        first (a fresh board for the next connection, as a disconnect did before)."""
        if self.client and self.client.is_connected:
            if reboot:
                try:
                    await self.write(protocol.reboot_command())
                    await asyncio.sleep(0.3)
                except Exception:
                    pass
            try:
                await self.client.disconnect()
            except Exception:
                pass


async def connect_all(names):
    links = [Link(n) for n in names]
    mtus = await asyncio.gather(*(l.connect() for l in links))
    return links, list(mtus)


REBOOT = True  # --no-reboot: disconnect without 0xBC (boards keep running, hub #268)


async def close_all(links, reboot: bool | None = None):
    reboot = REBOOT if reboot is None else reboot
    await asyncio.gather(*(l.close(reboot) for l in links), return_exceptions=True)
    await asyncio.sleep(3.0 if reboot else 1.0)  # after 0xBC the boards reboot and advertise again


def bursts(times, gap_s=0.002):
    """Group arrivals closer than gap_s: one group ~ one connection event. -> (sizes, group start times)."""
    sizes, starts, n, last = [], [], 0, None
    for t in times:
        if last is None or t - last > gap_s:
            if n:
                sizes.append(n)
            starts.append(t)
            n = 0
        n += 1
        last = t
    if n:
        sizes.append(n)
    return sizes, starts


def stream_stats(link: Link, t_end: float):
    arr = [a for a in link.arrivals if a[0] <= t_end]
    if len(arr) < 2:
        return {"packets": len(arr), "kb_per_s": 0.0}
    t_first = arr[0][0]
    span = t_end - t_first
    nbytes = sum(b for _, b in arr)
    sizes, starts = bursts([t for t, _ in arr])
    spacing = [b - a for a, b in zip(starts, starts[1:])]
    return {"packets": len(arr), "bytes": nbytes, "span_s": round(span, 3),
            "kb_per_s": round(nbytes / span / 1024, 2), "packets_per_s": round(len(arr) / span, 1),
            "payload_per_packet": round(nbytes / len(arr), 1),
            "pkts_per_event": {"median": statistics.median(sizes), "mean": round(statistics.mean(sizes), 2),
                               "max": max(sizes)},
            "event_spacing_ms": {"min": round(min(spacing) * 1000, 2), "p10": round(pct(spacing, 10) * 1000, 2),
                                 "median": round(statistics.median(spacing) * 1000, 2)} if spacing else None,
            "frames_completed": len(link.frames), "lost_packets": link.asm.total_lost,
            "first_packet_s": None, "start_wall": wall(t_first), "end_wall": wall(t_end)}


async def run_stream(names, duration):
    links, mtus = await connect_all(names)
    try:
        await asyncio.sleep(1.0)  # MTU / PHY / connection parameters settle
        t0 = time.monotonic()
        await asyncio.gather(*(l.write(bytes([protocol.CMD_STREAM_START])) for l in links))
        await ticker(links, duration)
        t_end = time.monotonic()
        out = {}
        for l, mtu in zip(links, mtus):
            s = stream_stats(l, t_end)
            s["mtu"] = mtu
            s["first_packet_s"] = round(l.arrivals[0][0] - t0, 3) if l.arrivals else None
            if l.frames:
                f = l.frames[-1]
                s["frame"] = f"{f.width}x{f.height} {protocol.FORMAT_NAMES.get(f.format, f.format)}"
            out[l.name] = s
        window = {"what": f"stream {'+'.join(names)}", "start_wall": wall(t0), "end_wall": wall(t_end)}
        return out, window
    finally:
        await close_all(links)


async def ticker(links, duration):
    """Sleep duration s; every second write the bytes each board sent in that second (events.jsonl)."""
    t_end = time.monotonic() + duration
    seen = [len(l.arrivals) for l in links]
    while (left := t_end - time.monotonic()) > 0:
        await asyncio.sleep(min(1.0, left))
        now = [len(l.arrivals) for l in links]
        event("second", **{l.name: sum(b for _, b in l.arrivals[a:n]) for l, a, n in zip(links, seen, now)})
        seen = now


async def snapshot(links, timeout=20.0):
    for l in links:
        l.new_frame.clear()
    n0 = [len(l.frames) for l in links]
    t_cmd = time.monotonic()
    await asyncio.gather(*(l.write(bytes([protocol.CMD_SNAPSHOT])) for l in links))
    try:
        await asyncio.wait_for(asyncio.gather(*(waitframe(l, n) for l, n in zip(links, n0))), timeout)
    except asyncio.TimeoutError:
        pass
    res = {}
    for l, n in zip(links, n0):
        if len(l.frames) > n:
            f = l.frames[n]
            start = f.completed_at - f.duration_s
            res[l.name] = {"bytes": len(f.data), "size": f"{f.width}x{f.height}",
                           "format": protocol.FORMAT_NAMES.get(f.format, f.format), "quality": f.quality,
                           "cmd_to_first_s": round(start - t_cmd, 3), "transfer_s": round(f.duration_s, 3),
                           "cmd_to_done_s": round(f.completed_at - t_cmd, 3), "packets": f.packets,
                           "lost": f.lost_packets, "done": f.completed_at}
        else:
            res[l.name] = {"timeout": True}
    return t_cmd, res


async def waitframe(link, n):
    while len(link.frames) <= n:
        link.new_frame.clear()
        await link.new_frame.wait()


async def run_pictures(names, count, quality):
    links, mtus = await connect_all(names)
    try:
        await asyncio.sleep(1.0)
        await asyncio.gather(*(l.write(protocol.set_format_command(protocol.FORMAT_JPEG, quality)) for l in links))
        await asyncio.sleep(0.3)
        _, warm = await snapshot(links)  # first 0xB2 after boot starts the camera
        shots, windows = [], []
        for i in range(count):
            t_cmd, res = await snapshot(links)
            done = [r["done"] for r in res.values() if "done" in r]
            t_end = max(done) if done else time.monotonic()
            row = {"i": i, "start_wall": wall(t_cmd), "end_wall": wall(t_end), "boards": res}
            if len(names) == 2 and len(done) == 2:
                row["pair_s"] = round(max(done) - t_cmd, 3)
                row["left_minus_right_s"] = round(res[names[0]]["done"] - res[names[1]]["done"], 3)
            for r in res.values():
                r.pop("done", None)
            shots.append(row)
            windows.append({"what": f"picture {i} {'+'.join(names)}", "start_wall": row["start_wall"],
                            "end_wall": row["end_wall"]})
            await asyncio.sleep(0.5)
        for r in warm.values():
            r.pop("done", None)
        return {"mtu": dict(zip(names, mtus)), "warmup": warm, "shots": shots, "summary": picture_summary(names, shots)}, windows
    finally:
        await close_all(links)


def dist(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return None
    return {"n": len(xs), "median": round(statistics.median(xs), 3), "min": round(min(xs), 3),
            "max": round(max(xs), 3), "p95": round(pct(xs, 95), 3)}


def picture_summary(names, shots):
    s = {}
    for n in names:
        ok = [r["boards"][n] for r in shots if "bytes" in r["boards"][n]]
        s[n] = {"ok": len(ok), "timeouts": len(shots) - len(ok),
                "bytes": dist([r["bytes"] for r in ok]),
                "cmd_to_done_s": dist([r["cmd_to_done_s"] for r in ok]),
                "cmd_to_first_s": dist([r["cmd_to_first_s"] for r in ok]),
                "transfer_s": dist([r["transfer_s"] for r in ok]),
                "transfer_kb_per_s": dist([r["bytes"] / 1024 / r["transfer_s"] for r in ok if r["transfer_s"] > 0])}
    if len(names) == 2:
        s["pair_s"] = dist([r.get("pair_s") for r in shots])
        s["left_minus_right_s"] = dist([r.get("left_minus_right_s") for r in shots])
    return s


async def run_rtt(names, count, state, jsonl: pathlib.Path, gap_s):
    links, mtus = await connect_all(names)
    rows = []
    try:
        await asyncio.sleep(3.0)  # within ~2.5 s of boot the board waits for its PSRAM check before replying

        async def ask(l):
            side = SIDE.get(l.name, l.name)
            for i in range(count):
                l.new_reply.clear()
                n = len(l.replies)
                m1 = time.monotonic()
                await l.write(protocol.status_command())
                try:
                    while len(l.replies) <= n:
                        await asyncio.wait_for(l.new_reply.wait(), 2.0)
                        l.new_reply.clear()
                except asyncio.TimeoutError:
                    rows.append({"side": side, "i": i, "m1": m1, "timeout": True, "state": state})
                    continue
                r = l.replies[n]
                if r.kind != protocol.R_STATUS:
                    continue
                f = r.fields
                rows.append({"side": side, "i": i, "m1": m1, "m2": r.received_at, "b_us": f["now_us"],
                             "state": state, "wall": wall(m1), "ring_state": f["state"], "synced": f["synced"]})
                await asyncio.sleep(gap_s)

        t0 = time.monotonic()
        await asyncio.gather(*(ask(l) for l in links))
        t_end = time.monotonic()
    finally:
        await close_all(links)
    with open(jsonl, "w") as fh:
        for r in rows:
            fh.write(json.dumps(r) + "\n")
    summ = {}
    for l in links:
        side = SIDE.get(l.name, l.name)
        ok = [r for r in rows if r["side"] == side and "m2" in r]
        rt = [(r["m2"] - r["m1"]) * 1000 for r in ok]
        summ[l.name] = {"replies": len(ok), "timeouts": sum(1 for r in rows if r["side"] == side and "timeout" in r),
                        "round_trip_ms": dist(rt), "ring_states": sorted({r["ring_state"] for r in ok}),
                        "synced": sorted({r["synced"] for r in ok})}
    return {"mtu": dict(zip(names, mtus)), "summary": summ, "jsonl": str(jsonl)}, \
        [{"what": f"rtt {state} {'+'.join(names)}", "start_wall": wall(t0), "end_wall": wall(t_end)}]


async def scan(seconds):
    seen = {}

    def cb(d, adv):
        side = protocol.name_side(adv.local_name or d.name)
        if side is not None:
            seen[d.address] = (adv.rssi, adv.local_name or d.name)
    async with BleakScanner(cb):
        await asyncio.sleep(seconds)
    return seen


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("scan")
    p.add_argument("--seconds", type=float, default=8.0)
    p.add_argument("--save", choices=sorted(SIDE), help="store the one board seen under this name")
    p = sub.add_parser("speed")
    p.add_argument("--board", nargs="+", choices=sorted(SIDE), required=True)
    p.add_argument("--duration", type=float, default=30.0)
    p.add_argument("--pictures", type=int, default=10)
    p.add_argument("--quality", type=int, default=85)
    p.add_argument("--skip-stream", action="store_true")
    p.add_argument("--label", default="speed")
    p.add_argument("--no-reboot", action="store_true", help="disconnect without sending 0xBC")
    p = sub.add_parser("rtt")
    p.add_argument("--board", nargs="+", choices=sorted(SIDE), required=True)
    p.add_argument("--count", type=int, default=300)
    p.add_argument("--gap-ms", type=float, default=30.0, help="pause after each reply")
    p.add_argument("--state", choices=["one", "two", "two+xm3"], required=True)
    p.add_argument("--label", default="rtt")
    p.add_argument("--no-reboot", action="store_true", help="disconnect without sending 0xBC")
    a = ap.parse_args()

    if a.cmd == "scan":
        seen = asyncio.run(scan(a.seconds))
        known = json.loads(protocol.LOCAL_BOARDS.read_text("utf-8")) if protocol.LOCAL_BOARDS.exists() else {}
        names = {v: k for k, v in known.items()}
        for addr, (rssi, name) in seen.items():
            print(f"{addr}  RSSI {rssi}  {name:9s} {names.get(addr, '')}")
        print(f"{len(seen)} board(s)")
        if a.save:
            if len(seen) != 1:
                sys.exit(f"--save needs exactly one board advertising, saw {len(seen)}")
            known[a.save] = next(iter(seen))
            protocol.LOCAL_BOARDS.write_text(json.dumps(known, indent=2) + "\n", "utf-8")
            print(f"{a.save} = {known[a.save]} -> {protocol.LOCAL_BOARDS.name}")
        return

    global REBOOT
    REBOOT = not a.no_reboot
    stamp = f"{datetime.datetime.now():%Y%m%d-%H%M%S}"
    out = HERE / "logs" / "direct" / f"{stamp}-{a.label}"
    out.mkdir(parents=True, exist_ok=True)
    global EVENTS
    EVENTS = open(out / "events.jsonl", "a")
    event("start", argv=sys.argv[1:])
    result = {"test": a.cmd, "label": a.label, "boards": a.board, "started": stamp, "windows": [],
              "notes": "direct BLE from this computer, no bridge; connection interval and PHY are not "
                       "reported by macOS (event spacing below is an estimate from arrival times)"}
    if a.cmd == "speed":
        if not a.skip_stream:
            result["stream"], w = asyncio.run(run_stream(a.board, a.duration))
            result["windows"].append(w)
        if a.pictures:
            result["pictures"], ws = asyncio.run(run_pictures(a.board, a.pictures, a.quality))
            result["windows"] += ws
    else:
        result["rtt"], ws = asyncio.run(run_rtt(a.board, a.count, a.state, out / "rtt.jsonl", a.gap_ms / 1000))
        result["windows"] += ws
    (out / "result.json").write_text(json.dumps(result, indent=1), "utf-8")
    show = {k: v for k, v in result.items() if k not in ("windows",)}
    if "pictures" in show:
        show["pictures"] = {k: v for k, v in show["pictures"].items() if k != "shots"}
    print(json.dumps(show, indent=1))
    print(f"-> {out / 'result.json'}")


if __name__ == "__main__":
    main()
