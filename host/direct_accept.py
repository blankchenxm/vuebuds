"""Acceptance tests for the direct connection without the bridge (hub #124, INTERFACES C2 / D2).

Needs the hub #124 firmware (0xBB R_TIME, 0xB8 3, 0xBC, no reboot on a disconnect). Direct BLE from
this computer, no bridge; board UUIDs as for direct_test.py (boards.local.json).

  python direct_accept.py time --board v3-left [v3-right] --seconds 300 --state one|two|two+xm3 \\
                               [--ring 1000] [--fetch]
      0xBB -> R_TIME for --seconds per board (all boards at once). --ring: 0xB8 3 first (ring on the
      board's clock, JPEG q85); --fetch: meanwhile fetch the newest frame over and over, so some
      round trips overlap a frame going out. rtt.jsonl: side, m1, m2 (time.monotonic()), b_us (=
      rx_us, when the write arrived), tx_us (reply handed to the stack), clock, generation, state,
      fetching (a fetched frame was going out between m1 and m2), wall. For scripts/rtt_jitter.py
      (pipeline repo); rtt_quiet.jsonl has only the rows without a frame going out.
  python direct_accept.py reconnect --board v3-left --cycles 10 [--period 1000] [--mid-fetch 2 5 8]
      Ring on the board's clock, then disconnect (no 0xBC) / wait 3-30 s / reconnect, --cycles times;
      in the --mid-fetch cycles the disconnect comes while a fetched frame is going out. Each time:
      clock generation unchanged, board clock continuous (offset to this computer's clock moves by
      drift only), frames stored while away, skipped count, and the frame from the middle of the gap
      fetched by time.
  python direct_accept.py ring3 --board v3-left v3-right [--period 1000] [--seconds 300] [--pairs 10]
                                [--check 30] [--rtt]
      Both boards get a T0 for the same moment of this computer's clock (from R_TIME), ring on the
      board's clock for --seconds; offsets sampled every 30 s (drift per board, how soon the two
      grids drift 10 ms apart); then --pairs times a pair "nearest to 5 s ago" (--pair-ago) from the ring (time
      to both frames, left / right capture difference on this computer's clock) and --check frames
      per board by time (nearest frame within half a period; with --rtt, CRC against the board's
      "[ring] stored" log line read over J-Link without a reset).

Results: logs/direct/<time>-<label>/ (result.json, events.jsonl, rtt.jsonl); no pictures saved.
"""
import argparse
import asyncio
import datetime
import json
import pathlib
import random
import re
import sys
import time
import zlib

import direct_test as dt
import protocol
from direct_test import Link, close_all, connect_all, event, wall, dist

HERE = pathlib.Path(__file__).resolve().parent
JPEG85 = protocol.set_format_command(protocol.FORMAT_JPEG, 85)
RAW = protocol.set_format_command(protocol.FORMAT_RAW, 0)
STORE_FORMAT = [RAW]  # what the ring stores (--format; raw by default, Xiaomeng 12-05, hub #163)
FETCH_RAW = [False]  # --fetch-raw: 0xBD 0, fetched raw frames as stored


async def offset(link: Link, n: int = 20, gap: float = 0.02):
    """Board clock minus this computer's clock (us) from the R_TIME with the shortest round trip."""
    best = None
    gen = None
    for i in range(n):
        m1, r = await link.rtime(random.getrandbits(32))
        if r:
            m2 = r.received_at
            rtt = m2 - m1
            off = r.fields["rx_us"] - (m1 + m2) / 2 * 1e6
            gen = r.fields.get("generation")
            if best is None or rtt < best[1]:
                best = (off, rtt, (m1 + m2) / 2)
        await asyncio.sleep(gap)
    if best is None:
        return None
    return {"off_us": best[0], "rtt_ms": round(best[1] * 1000, 2), "at": best[2], "generation": gen}


async def fresh(names):
    """Connect, reboot (0xBC), connect again: boards in a known state."""
    links, _ = await connect_all(names)
    await close_all(links, reboot=True)
    links, mtus = await connect_all(names)
    await asyncio.sleep(3.0)  # PSRAM check (R_STATUS waits for it within ~2.5 s of boot)
    return links, mtus


async def wait_frames(link: Link, n0: int, count: int = 1, timeout: float = 15.0) -> bool:
    t_end = time.monotonic() + timeout
    while len(link.frames) < n0 + count:
        left = t_end - time.monotonic()
        if left <= 0:
            return False
        link.new_frame.clear()
        try:
            await asyncio.wait_for(link.new_frame.wait(), left)
        except asyncio.TimeoutError:
            return False
    return True


async def fetch_one(link: Link, cmd: bytes, timeout: float = 15.0):
    """A fetch that returns one frame: (m1, R_FRAME fields or None, frame or None, R_NONE reason)."""
    n0 = len(link.frames)
    m1, r = await link.request(cmd, None, timeout, kinds=(protocol.R_FRAME, protocol.R_NONE))
    if r is None or r.kind == protocol.R_NONE:
        return m1, None, None, (r.fields["reason"] if r else None)
    ok = await wait_frames(link, n0, 1, timeout)
    return m1, r.fields, (link.frames[n0] if ok else None), None


# ---------------- time ----------------

async def run_time(names, seconds, state, ring_ms, fetch, out, gap):
    links, mtus = await fresh(names)
    rows = []
    try:
        for l in links:
            await l.write(STORE_FORMAT[0])
        if ring_ms:
            for l in links:
                await l.request(protocol.ring_local_command(ring_ms, 0), protocol.R_STATUS)
            await asyncio.sleep(3.0)  # a few frames in the ring
        t0 = time.monotonic()
        stop = t0 + seconds

        async def ask(l):
            side = dt.SIDE.get(l.name, l.name)
            i = 0
            while time.monotonic() < stop:
                m1, r = await l.rtime(i)
                if r:
                    f = r.fields
                    rows.append({"side": side, "i": i, "m1": m1, "m2": r.received_at, "b_us": f["rx_us"],
                                 "tx_us": f.get("tx_us"), "clock": f.get("clock"), "generation": f.get("generation"),
                                 "state": state, "wall": wall(m1)})
                else:
                    rows.append({"side": side, "i": i, "m1": m1, "timeout": True, "state": state})
                i += 1
                await asyncio.sleep(gap)

        async def fetcher(l):
            while time.monotonic() < stop:
                _, st = await l.status()
                if st and st.fields["newest_seq"]:
                    await fetch_one(l, protocol.fetch_seq_command(st.fields["newest_seq"]))
                await asyncio.sleep(0.3)

        tasks = [ask(l) for l in links] + ([fetcher(l) for l in links] if fetch else [])
        await asyncio.gather(*tasks)
        t_end = time.monotonic()
        final = {}
        for l in links:
            _, st = await l.status()
            final[l.name] = st.fields if st else None
    finally:
        await close_all(links, reboot=True)
    by_side = {dt.SIDE.get(l.name, l.name): l for l in links}
    for r in rows:
        if "m2" in r:
            tr = by_side[r["side"]].transfers
            r["fetching"] = any(a <= r["m2"] and (b is None or b >= r["m1"]) for a, b in tr)
    with open(out / "rtt.jsonl", "w") as fa, open(out / "rtt_quiet.jsonl", "w") as fq:
        for r in rows:
            fa.write(json.dumps(r) + "\n")
            if "m2" in r and not r["fetching"]:
                fq.write(json.dumps(r) + "\n")
    summ = {}
    for l in links:
        side = dt.SIDE.get(l.name, l.name)
        ok = [r for r in rows if r["side"] == side and "m2" in r]
        quiet = [r for r in ok if not r["fetching"]]
        busy = [r for r in ok if r["fetching"]]
        summ[l.name] = {
            "replies": len(ok), "timeouts": sum(1 for r in rows if r["side"] == side and r.get("timeout")),
            "round_trip_ms": dist([(r["m2"] - r["m1"]) * 1000 for r in ok]),
            "round_trip_ms_quiet": dist([(r["m2"] - r["m1"]) * 1000 for r in quiet]),
            "round_trip_ms_fetching": dist([(r["m2"] - r["m1"]) * 1000 for r in busy]),
            "tx_minus_rx_ms": dist([(r["tx_us"] - r["b_us"]) / 1000 for r in ok if r.get("tx_us") is not None]),
            "fetching_rows": len(busy), "clocks": sorted({r["clock"] for r in ok}),
            "generations": sorted({r["generation"] for r in ok}), "final_status": final.get(l.name)}
    return {"mtu": dict(zip(names, mtus)), "summary": summ, "seconds": round(t_end - t0, 1)}, \
        [{"what": f"time {state} {'+'.join(names)}", "start_wall": wall(t0), "end_wall": wall(t_end)}]


# ---------------- reconnect ----------------

async def run_reconnect(name, cycles, period, off_min, off_max, mid_fetch, out):
    links, _ = await fresh([name])
    l = links[0]
    await l.write(STORE_FORMAT[0])
    _, st = await l.request(protocol.ring_local_command(period, 0), protocol.R_STATUS)
    await asyncio.sleep(5.0)
    o0 = await offset(l)
    _, s0 = await l.status()
    gen0 = s0.fields["generation"]
    rows = []
    windows = []
    for c in range(cycles):
        mid = c in mid_fetch
        row = {"cycle": c, "mid_fetch": mid}
        if mid:
            _, st = await l.status()
            newest = st.fields["newest_us"]
            n0 = len(l.transfers)
            await l.write(protocol.fetch_range_command(newest - 10 * period * 1000, newest, 10))
            t_end = time.monotonic() + 5
            while len(l.transfers) == n0 and time.monotonic() < t_end:
                await asyncio.sleep(0.01)
            await asyncio.sleep(0.15)  # part of the frame is out
            row["frame_in_flight"] = len(l.transfers) > n0 and l.transfers[-1][1] is None
        t_off = time.monotonic()
        await l.close(reboot=False)
        off_s = random.uniform(off_min, off_max)
        row["off_s"] = round(off_s, 1)
        await asyncio.sleep(off_s)
        l = Link(name)
        t_try = time.monotonic()
        try:
            await l.connect()
        except Exception as e:
            row["reconnect_error"] = str(e)
            rows.append(row)
            event("reconnect failed", cycle=c, error=str(e))
            break
        t_on = time.monotonic()
        row["reconnect_s"] = round(t_on - t_try, 2)
        windows.append({"what": f"reconnect cycle {c} away", "start_wall": wall(t_off), "end_wall": wall(t_on)})
        _, st = await l.status()
        f = st.fields if st else {}
        o = await offset(l)
        row.update({"state": f.get("state"), "generation": f.get("generation"), "generation_same": f.get("generation") == gen0,
                    "frames": f.get("frames"), "newest_seq": f.get("newest_seq"), "skipped": f.get("skipped"),
                    "offset_change_ms": round((o["off_us"] - o0["off_us"]) / 1000, 3) if o else None,
                    "offset_rtt_ms": o["rtt_ms"] if o else None})
        # the frame nearest to the middle of the time away
        t_mid = ((t_off + t_on) / 2) * 1e6 + (o["off_us"] if o else 0)
        _, rf, frame, reason = await fetch_one(l, protocol.fetch_nearest_command(int(t_mid)))
        if rf:
            row["gap_frame"] = {"seq": rf["seq"], "error_ms": round((rf["capture_us"] - t_mid) / 1000, 1),
                                "bytes": rf["length"], "received": frame is not None,
                                "decoded": bool(frame is not None and frame.pixels and len(frame.pixels) == frame.width * frame.height)}
        else:
            row["gap_frame"] = {"none_reason": reason}
        rows.append(row)
        event("cycle", **row)
        print(json.dumps(row), flush=True)
    _, sz = await l.status()
    await l.write(protocol.ring_command(0))
    await asyncio.sleep(0.5)
    await l.close(reboot=True)
    return {"period_ms": period, "generation_at_start": gen0, "offset_at_start": o0, "cycles": rows,
            "final_status": sz.fields if sz else None}, windows


# ---------------- ring3 ----------------

STORED = re.compile(r"\[ring\] stored (\d+) t \S+ ms: \S+ (\d+) B crc ([0-9a-f]{8})")
# fetch-time JPEG (0xBD 2, hub #163): the board checks the raw frame it read back against the stored CRC
SENT_FROM_RAW = re.compile(r"\[ringcmd\] sent (\d+) \(\d+ B JPEG q\d+ from raw[^)]*\) in \d+ ms: raw crc (ok)")


def fit(points):
    """Least squares y = a + b x; returns (a, b)."""
    n = len(points)
    if n < 2:
        return (points[0][1], 0.0) if points else (0.0, 0.0)
    mx = sum(p[0] for p in points) / n
    my = sum(p[1] for p in points) / n
    sxx = sum((p[0] - mx) ** 2 for p in points)
    b = sum((p[0] - mx) * (p[1] - my) for p in points) / sxx if sxx else 0.0
    return my - b * mx, b


async def run_ring3(names, period, seconds, pairs, checks, out, use_rtt, pair_ago=5.0, pair_jitter=2.0):
    rtts = []
    if use_rtt:
        import devtools
        for n in names:
            b = protocol.BOARDS[n]
            rtts.append(devtools.RttLogger(b["snr"], b.get("device", protocol.DEFAULT_DEVICE), out / f"rtt_{n}.log"))
        await asyncio.sleep(2.0)
    links, mtus = await fresh(names)
    res = {"period_ms": period, "mtu": dict(zip(names, mtus))}
    windows = []
    try:
        for l in links:
            await l.write(STORE_FORMAT[0])
            if FETCH_RAW[0]:
                await l.write(protocol.fetch_format_command(protocol.FORMAT_RAW))
        offs = {}
        for l in links:
            offs[l.name] = [await offset(l)]
        M0 = time.monotonic() + 3.0
        t0s = {}
        for l in links:
            t0 = int(M0 * 1e6 + offs[l.name][0]["off_us"])
            t0s[l.name] = t0
            await l.request(protocol.ring_local_command(period, t0), protocol.R_STATUS)
        res["T0"] = {"mac_monotonic": M0, "board_us": t0s}
        t_end = M0 + seconds
        windows.append({"what": f"ring3 {seconds:.0f} s", "start_wall": wall(M0), "end_wall": wall(t_end)})
        while time.monotonic() < t_end:
            await asyncio.sleep(min(30.0, max(0.0, t_end - time.monotonic())))
            for l in links:
                o = await offset(l, n=10)
                if o:
                    offs[l.name].append(o)
        status = {}
        for l in links:
            _, st = await l.status()
            status[l.name] = st.fields if st else None
        res["status_after"] = status
        # drift per board: off(at) = a + b * at; b in us per s = ppm
        drift = {}
        for n in names:
            pts = [(o["at"], o["off_us"]) for o in offs[n] if o]
            a, b = fit(pts)
            resid = [p[1] - (a + b * p[0]) for p in pts]
            drift[n] = {"ppm": round(b, 2), "samples": len(pts), "residual_ms_max": round(max(abs(x) for x in resid) / 1000, 3),
                        "fit": (a, b)}
        res["drift"] = {n: {k: v for k, v in d.items() if k != "fit"} for n, d in drift.items()}
        if len(names) == 2:
            dppm = drift[names[0]]["ppm"] - drift[names[1]]["ppm"]
            res["relative_drift_ppm"] = round(dppm, 2)
            res["minutes_to_10ms"] = round(10000 / abs(dppm) / 60, 1) if dppm else None

        def to_mac(n, board_us):
            a, b = drift[n]["fit"]
            # board = mac*1e6 + a + b*mac  ->  mac = (board - a) / (1e6 + b)
            return (board_us - a) / (1e6 + b)

        # the two grids on this computer's clock, at the start and at the end
        if len(names) == 2:
            k_end = int(seconds * 1000 / period)
            g = [[to_mac(n, t0s[n] + k * period * 1000) for n in names] for k in (0, k_end)]
            res["grid_left_minus_right_ms"] = {"start": round((g[0][0] - g[0][1]) * 1000, 3),
                                               "end": round((g[1][0] - g[1][1]) * 1000, 3)}
        # pairs out of the ring
        pr = []
        for i in range(pairs):
            tm = time.monotonic() - pair_ago - random.uniform(0, pair_jitter)
            m1 = time.monotonic()
            got = await asyncio.gather(*(fetch_one(l, protocol.fetch_nearest_command(
                int(tm * 1e6 + drift[l.name]["fit"][0] + drift[l.name]["fit"][1] * tm))) for l in links))
            done = [g[2].completed_at for g in got if g[2] is not None]
            row = {"i": i, "start_wall": wall(m1)}
            if len(done) == len(links):
                row["pair_s"] = round(max(done) - m1, 3)
                row["each_s"] = [round(d - m1, 3) for d in done]
                caps = [to_mac(l.name, g[1]["capture_us"]) for l, g in zip(links, got)]
                row["capture_error_ms"] = [round((c - tm) * 1000, 1) for c in caps]
                if len(links) == 2:
                    row["left_minus_right_capture_ms"] = round((caps[0] - caps[1]) * 1000, 1)
                    row["left_minus_right_arrival_s"] = round(done[0] - done[1], 3)
            else:
                row["missing"] = [g[3] for g in got if g[2] is None]
            row["end_wall"] = wall(time.monotonic())
            pr.append(row)
            windows.append({"what": f"pair {i}", "start_wall": row["start_wall"], "end_wall": row["end_wall"]})
            await asyncio.sleep(0.5)
        res["pairs"] = pr
        # stop: the frames stay (0xB8 0); check only frames still in the ring (VGA JPEG ~34 KB: ~220 fit)
        for l in links:
            await l.request(protocol.ring_command(0), protocol.R_STATUS)
        in_ring = {}
        for l in links:
            _, st = await l.status()
            in_ring[l.name] = (st.fields["oldest_us"], st.fields["newest_us"]) if st else (0, 0)
        res["in_ring_after_stop"] = {n: {"oldest_s": round(a / 1e6, 3), "newest_s": round(b / 1e6, 3)} for n, (a, b) in in_ring.items()}
        res["pairs_summary"] = {"pair_s": dist([r.get("pair_s") for r in pr]),
                                "left_minus_right_capture_ms": dist([r.get("left_minus_right_capture_ms") for r in pr]),
                                "left_minus_right_arrival_s": dist([r.get("left_minus_right_arrival_s") for r in pr])}
        # frames by time across the run
        checked = {}
        for l in links:
            rows = []
            lo, hi = in_ring[l.name]
            # grid points still in the ring (a raw ring keeps only ~25 frames, possibly all after the run)
            k_hi = max(0, int((hi - t0s[l.name]) / (period * 1000)))
            ks = [k for k in range(k_hi + 1)
                  if lo + period * 1000 <= t0s[l.name] + k * period * 1000 <= hi - period * 1000]
            for k in sorted(random.sample(ks, min(checks, len(ks)))):
                t_board = t0s[l.name] + k * period * 1000 + random.randint(-period * 300, period * 300)
                _, rf, frame, reason = await fetch_one(l, protocol.fetch_nearest_command(t_board))
                if rf and frame is not None:
                    rows.append({"k": k, "seq": rf["seq"], "error_ms": round((rf["capture_us"] - t_board) / 1000, 1),
                                 "grid_error_ms": round((rf["capture_us"] - (t0s[l.name] + k * period * 1000)) / 1000, 1),
                                 "crc": zlib.crc32(frame.data) & 0xFFFFFFFF, "bytes": len(frame.data),
                                 "fetch_encoded": bool(frame.header_flags & protocol.HEADER_FETCH_ENCODED),
                                 "decoded": len(frame.pixels) == frame.width * frame.height})
                else:
                    rows.append({"k": k, "missing": reason})
            checked[l.name] = rows
        res["checked"] = checked
    finally:
        await close_all(links, reboot=True)
        for r in rtts:
            r.kill()
    if use_rtt:
        for n in names:
            f = out / f"rtt_{n}.log"
            text = f.read_text(errors="replace") if f.exists() else ""
            stored = {int(m[1]): int(m[3], 16) for m in STORED.finditer(text)}
            raw_ok = {int(m[1]) for m in SENT_FROM_RAW.finditer(text)}
            rows = res["checked"].get(n, [])
            for r in rows:
                if "crc" in r and r.get("fetch_encoded"):
                    r["crc_ok"] = True if r["seq"] in raw_ok else None  # checked on the board (a bad one is not sent)
                elif "crc" in r:
                    r["crc_ok"] = stored.get(r["seq"]) == r["crc"] if r["seq"] in stored else None
            res.setdefault("crc", {})[n] = {"match": sum(1 for r in rows if r.get("crc_ok") is True),
                                            "mismatch": sum(1 for r in rows if r.get("crc_ok") is False),
                                            "not_in_log": sum(1 for r in rows if "crc" in r and r.get("crc_ok") is None)}
    for n, rows in res.get("checked", {}).items():
        good = [r for r in rows if "seq" in r]
        res.setdefault("checked_summary", {})[n] = {
            "fetched": len(good), "missing": len(rows) - len(good),
            "within_half_period": sum(1 for r in good if abs(r["error_ms"]) <= period / 2),
            "grid_error_ms": dist([r["grid_error_ms"] for r in good]),
            "decoded": sum(1 for r in good if r["decoded"])}
    return res, windows


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("time")
    p.add_argument("--board", nargs="+", choices=sorted(dt.SIDE), required=True)
    p.add_argument("--seconds", type=float, default=300.0)
    p.add_argument("--state", choices=["one", "two", "two+xm3"], required=True)
    p.add_argument("--ring", type=int, default=0, help="0xB8 3 with this period first (ms)")
    p.add_argument("--fetch", action="store_true", help="keep fetching the newest frame meanwhile")
    p.add_argument("--gap-ms", type=float, default=50.0)
    p.add_argument("--label", default="time")
    p = sub.add_parser("reconnect")
    p.add_argument("--board", choices=sorted(dt.SIDE), required=True)
    p.add_argument("--cycles", type=int, default=10)
    p.add_argument("--period", type=int, default=1000)
    p.add_argument("--off-min", type=float, default=3.0)
    p.add_argument("--off-max", type=float, default=30.0)
    p.add_argument("--mid-fetch", type=int, nargs="*", default=[2, 5, 8])
    p.add_argument("--label", default="reconnect")
    p = sub.add_parser("ring3")
    p.add_argument("--board", nargs="+", choices=sorted(dt.SIDE), required=True)
    p.add_argument("--period", type=int, default=1000)
    p.add_argument("--seconds", type=float, default=300.0)
    p.add_argument("--pairs", type=int, default=10)
    p.add_argument("--check", type=int, default=30)
    p.add_argument("--pair-ago", type=float, default=5.0, help="pairs: s before now (+ 0..--pair-jitter); a small "
                   "ring (Alif, 847 KB in RAM: ~3.5 s of VGA JPEG) needs ~1")
    p.add_argument("--pair-jitter", type=float, default=2.0)
    p.add_argument("--rtt", action="store_true", help="read the boards' RTT over J-Link (CRC check)")
    p.add_argument("--format", choices=["jpeg85", "raw"], default="raw", help="what the ring stores (0xB3); raw frames "
                   "are fetched as JPEG q85 (firmware default 0xBD 2 85) unless --fetch-raw")
    p.add_argument("--fetch-raw", action="store_true", help="0xBD 0: fetch raw frames as stored (300 KB, slow)")
    p.add_argument("--label", default="ring3")
    a = ap.parse_args()

    stamp = f"{datetime.datetime.now():%Y%m%d-%H%M%S}"
    out = HERE / "logs" / "direct" / f"{stamp}-{a.label}"
    out.mkdir(parents=True, exist_ok=True)
    dt.EVENTS = open(out / "events.jsonl", "a")
    event("start", argv=sys.argv[1:])
    result = {"test": a.cmd, "label": a.label, "started": stamp, "windows": []}
    if a.cmd == "time":
        result["time"], ws = asyncio.run(run_time(a.board, a.seconds, a.state, a.ring, a.fetch, out, a.gap_ms / 1000))
    elif a.cmd == "reconnect":
        result["reconnect"], ws = asyncio.run(run_reconnect(a.board, a.cycles, a.period, a.off_min, a.off_max,
                                                            set(a.mid_fetch), out))
    else:
        STORE_FORMAT[0] = RAW if a.format == "raw" else JPEG85
        FETCH_RAW[0] = a.fetch_raw
        result["ring3"], ws = asyncio.run(run_ring3(a.board, a.period, a.seconds, a.pairs, a.check, out, a.rtt,
                                                    a.pair_ago, a.pair_jitter))
    result["windows"] += ws
    (out / "result.json").write_text(json.dumps(result, indent=1, default=str), "utf-8")
    show = json.loads(json.dumps(result, default=str))
    show.pop("windows", None)
    for k in ("ring3",):
        if k in show:
            show[k].pop("checked", None)
            show[k].pop("pairs", None)
    print(json.dumps(show, indent=1))
    print(f"-> {out / 'result.json'}")


if __name__ == "__main__":
    main()
