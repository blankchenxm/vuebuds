"""Simplest test: connect to one board, take one picture (0xB2), save it as a JPEG.

    python snapshot_one.py          # the left board (mustardL)
    python snapshot_one.py --side R
"""
import argparse
import asyncio
import pathlib

from vuebuds_xm3 import Board, find_boards


async def main(side: str):
    found = await find_boards()
    if side not in found:
        raise SystemExit(f"mustard{side} not found")
    board = Board(found[side], "mustard" + side)
    await board.connect()
    try:
        await board.set_jpeg(85)
        pic = await board.snapshot()
        if pic is None:
            raise SystemExit("no picture within 15 s")
        out = pathlib.Path(__file__).resolve().parent / f"snapshot_{side}.jpg"
        out.write_bytes(pic.jpeg)
        print(f"{pic.width}x{pic.height}, {len(pic.jpeg)} bytes, {pic.transfer_s:.2f} s on the air -> {out.name}")
    finally:
        await board.disconnect()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--side", choices=["L", "R"], default="L")
    asyncio.run(main(ap.parse_args().side))
