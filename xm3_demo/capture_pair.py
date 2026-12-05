"""Both boards take one picture each, right away; the two JPEGs are saved in pictures/.

    python capture_pair.py            # one pair: "take one picture" (0xB2) to both boards at once
    python capture_pair.py --count 5  # five pairs, one every 3 s
    python capture_pair.py --sync     # same instant to within 1 ms (clock sync + scheduled shot, ~0.8 s later)
"""
import argparse
import asyncio
import pathlib
import time

from vuebuds_xm3 import Board, capture_pair, find_boards, prepare, snap_pair

HERE = pathlib.Path(__file__).resolve().parent


async def main(count: int, gap: float, out: pathlib.Path, sync: bool):
    print("scanning for mustardL / mustardR ...")
    found = await find_boards()
    missing = [s for s in "LR" if s not in found]
    if missing:
        raise SystemExit(f"not found: {', '.join('mustard' + s for s in missing)} (powered on? another app connected?)")
    left, right = Board(found["L"], "left"), Board(found["R"], "right")
    await asyncio.gather(left.connect(), right.connect())
    try:
        for b in (left, right):
            st = await b.status()
            mv, pct = st.get("battery_mv"), st.get("battery_pct")
            print(f"{b.name}: battery {mv} mV ~{pct} %" if mv else f"{b.name}: battery unknown (not read yet, or this board cannot read it)")
        if sync:
            print("warming the cameras up (first picture after power-on) ...")
            await prepare(left, right)
        else:
            await asyncio.gather(left.set_jpeg(85), right.set_jpeg(85))
            await asyncio.gather(left.sync_clock(), right.sync_clock())  # only to report the skew afterwards
        out.mkdir(parents=True, exist_ok=True)
        for i in range(count):
            pair = await (capture_pair(left, right) if sync else snap_pair(left, right))
            stamp = time.strftime("%Y%m%d-%H%M%S")
            for side, pic in (("left", pair.left), ("right", pair.right)):
                (out / f"{stamp}_{i:02d}_{side}.jpg").write_bytes(pic.jpeg)
            skew = f"left/right shutter {pair.skew_ms:+.0f} ms apart, " if pair.skew_ms is not None else ""
            print(f"pair {i + 1}: {len(pair.left.jpeg) // 1024} KB + {len(pair.right.jpeg) // 1024} KB, "
                  f"{skew}{pair.latency_s:.2f} s from request to both pictures")
            if i + 1 < count:
                await asyncio.sleep(gap)
    finally:
        await asyncio.gather(left.disconnect(), right.disconnect())


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--count", type=int, default=1)
    ap.add_argument("--gap", type=float, default=3.0, help="seconds between pairs")
    ap.add_argument("--out", type=pathlib.Path, default=HERE / "pictures")
    ap.add_argument("--sync", action="store_true", help="same instant to within 1 ms (slower), instead of 0xB2 to both")
    a = ap.parse_args()
    asyncio.run(main(a.count, a.gap, a.out, a.sync))
