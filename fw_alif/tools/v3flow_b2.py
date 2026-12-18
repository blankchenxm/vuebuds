"""hub #307 B2: the V3 ring commands on the Alif board, direct BLE (no bridge), one board.

    host/.venv/bin/python fw_alif/tools/v3flow_b2.py --board v3-left [--period 500]

Steps (each prints one line, all go to logs/alif/<time>-b2.json):
  status at boot (capacity, PSRAM state, camera); 0xB8 2 (bridge grid: the Alif has no bridge time);
  0xB3 2 85 + 0xB8 3 <P>: ring on the board's clock; 0xB9 after a few s; 0xBA 0 / 1 / 2 / 3, each frame
  checked against its R_FRAME (number, time, length) and decoded; 0xBD 0 / 0xBD 2 85 with a raw ring;
  0xB6 1 (fixed) / 0xB6 0 (auto) / 0xB6 2 (ceiling) -> R_STATUS; disconnect without 0xBC and reconnect
  (ring kept); 0xB8 0; 0xBC (reboot: ring empty after).
"""
import argparse
import asyncio
import datetime
import json
import pathlib
import sys
import time

HOST = pathlib.Path(__file__).resolve().parents[2] / "host"
sys.path.insert(0, str(HOST))
import direct_test as dt  # noqa: E402
import protocol as P  # noqa: E402

OUT = []


def log(step, ok, **kw):
    OUT.append({"step": step, "ok": ok, **kw})
    print(f"{'OK  ' if ok else 'FAIL'} {step}: " + ", ".join(f"{k}={v}" for k, v in kw.items()))


def short(st):
    keys = ("state", "period", "format", "quality", "frames", "newest_seq", "used_kb", "total_kb", "skipped",
            "overwritten", "psram", "synced", "camera", "generation", "ae_ceiling")
    return {k: st.fields.get(k) for k in keys} if st else None


async def status(link):
    _, r = await link.status()
    return r


async def fetch(link, cmd, label):
    """One fetch: R_FRAME then the frame (or R_NONE / R_DONE). Returns list of (R_FRAME fields, frame)."""
    nf = len(link.frames)
    nr = len(link.replies)
    await link.write(cmd)
    got, t_end = [], time.monotonic() + 30
    while time.monotonic() < t_end:
        await asyncio.sleep(0.1)
        reps = [r for r in link.replies[nr:] if r.kind in (P.R_FRAME, P.R_NONE, P.R_DONE)]
        frames = link.frames[nf:]
        rf = [r for r in reps if r.kind == P.R_FRAME]
        if any(r.kind == P.R_NONE for r in reps):
            return [], [r.fields for r in reps if r.kind == P.R_NONE]
        done = any(r.kind == P.R_DONE for r in reps) or (label != "range" and rf)
        if done and len(frames) >= len(rf):
            got = list(zip([r.fields for r in rf], frames))
            return got, []
    return got, ["timeout"]


def check_frame(rf, f):
    return (f.frame_id == (rf["seq"] & 0xFFFF) and (rf["capture_us"] & 0xFFFFFFFF) == f.capture_us
            and rf["length"] == len(f.data) and f.header_flags & P.HEADER_FROM_RING and f.lost_packets == 0
            and len(f.pixels) == f.width * f.height)


async def main(a):
    link = dt.Link(a.board)
    await link.connect()
    st = await status(link)
    log("status at boot", st is not None and st.fields.get("psram") is not None, **(short(st) or {}))

    _, r = await link.request(P.ring_command(1000), P.R_STATUS, 3.0, kinds=(P.R_NONE,))
    st = await status(link)
    log("0xB8 2 (bridge grid, no bridge)", True, reply=r and (r.kind, r.fields), status=short(st))
    await link.write(P.ring_command(0)[:2] if False else bytes([P.CMD_TIMED, 0, 0, 0]))

    await link.write(P.set_format_command(P.FORMAT_JPEG, 85))
    await link.write(P.ring_local_command(a.period, 0))
    await asyncio.sleep(a.fill)
    st = await status(link)
    n_exp = int(a.fill * 1000 / a.period)
    log("0xB3 2 85 + 0xB8 3: ring running", st and st.fields["state"] == 3 and st.fields["frames"] >= n_exp - 2,
        expected_about=n_exp, **(short(st) or {}))
    newest, oldest = st.fields["newest_us"], st.fields["oldest_us"]

    for label, cmd in (("nearest", P.fetch_nearest_command(newest - a.period * 1500)),
                       ("at or before", P.fetch_before_command(newest - a.period * 500)),
                       ("range", P.fetch_range_command(oldest, newest, 3)),
                       ("frame number", P.fetch_seq_command(st.fields["newest_seq"] - 1))):
        got, none = await fetch(link, cmd, "range" if label == "range" else label)
        ok = bool(got) and all(check_frame(rf, f) for rf, f in got) and not none
        log(f"0xBA {label}", ok, frames=[(rf["seq"], rf["capture_us"], rf["length"], f.format) for rf, f in got],
            none=none)
    got, none = await fetch(link, P.fetch_seq_command(0xFFFFFFF0), "seq")
    log("0xBA frame number not in ring -> R_NONE", not got and bool(none), none=none)

    # raw ring, fetched raw (0xBD 0) and as JPEG (0xBD 2 85)
    await link.write(bytes([P.CMD_TIMED, 0, 0, 0]))
    await link.write(P.set_format_command(P.FORMAT_RAW, 0))
    await link.write(P.ring_local_command(a.period, 0))
    await asyncio.sleep(3)
    st = await status(link)
    for fmt, q, want in ((0, 0, P.FORMAT_RAW), (2, 85, P.FORMAT_JPEG)):
        await link.write(P.fetch_format_command(fmt, q))
        got, none = await fetch(link, P.fetch_seq_command(st.fields["newest_seq"]), "seq")
        ok = bool(got) and got[0][1].format == want and got[0][1].lost_packets == 0
        log(f"raw ring, 0xBD {fmt} {q}", ok, frames=[(rf["seq"], rf["length"], f.format, hex(f.header_flags))
                                                     for rf, f in got], none=none)

    for label, cmd in (("0xB6 1 fixed", P.set_exposure_command(200, 0x20, 0x100)),
                       ("0xB6 0 auto", P.set_exposure_command(None)),
                       ("0xB6 2 ceiling 400/277", P.set_ae_limit_command(400, 277)),
                       ("0xB6 2 back to 277/277", P.set_ae_limit_command(277, 277))):
        _, r = await link.request(cmd, P.R_STATUS, 3.0)
        await asyncio.sleep(1.5)
        st = await status(link)
        log(label, st is not None, reply=r and short(r), status_ae=st and st.fields.get("ae_ceiling"))

    # disconnect without 0xBC: ring keeps running, nothing lost
    st1 = await status(link)
    await link.close(reboot=False)
    await asyncio.sleep(a.away)
    link = dt.Link(a.board)
    await link.connect()
    st2 = await status(link)
    grew = st2 and st1 and st2.fields["newest_seq"] - st1.fields["newest_seq"]
    log("disconnect, wait, reconnect (no 0xBC)", st2 is not None and st2.fields["state"] == st1.fields["state"]
        and grew >= int(a.away * 1000 / a.period) - 2 and st2.fields["generation"] == st1.fields["generation"],
        before=short(st1), after=short(st2), new_frames=grew)

    _, r = await link.request(bytes([P.CMD_TIMED, 0, 0, 0]), P.R_STATUS, 3.0)
    st = await status(link)
    log("0xB8 0 stop", st and st.fields["state"] == 0, **(short(st) or {}))

    await link.write(P.reboot_command())
    await asyncio.sleep(1)
    await link.close(reboot=False)
    await asyncio.sleep(4)
    link = dt.Link(a.board)
    await link.connect()
    st = await status(link)
    log("0xBC reboot", st and st.fields["frames"] == 0, **(short(st) or {}))
    await link.close(reboot=False)

    out = HOST / "logs" / "alif" / f"{datetime.datetime.now():%Y%m%d-%H%M%S}-b2.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(OUT, indent=1, default=str))
    print("result:", out, f"{sum(o['ok'] for o in OUT)} / {len(OUT)} OK")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="v3-left", choices=sorted(dt.SIDE))
    ap.add_argument("--period", type=int, default=500)
    ap.add_argument("--fill", type=float, default=8.0, help="seconds of ring before fetching")
    ap.add_argument("--away", type=float, default=8.0, help="seconds disconnected")
    asyncio.run(main(ap.parse_args()))
