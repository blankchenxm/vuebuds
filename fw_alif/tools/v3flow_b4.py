"""hub #307 B4: ring on the board's clock (0xB8 3, JPEG q85 by default) for --seconds, fetching the newest frame
every --fetch-every s meanwhile (pictures keep being taken while one goes out); then R_STATUS, and the board's
frame counters (cameraFramesTaken / cameraFramesBad, camera_alif.c) read over J-Link without a reset.

    host/.venv/bin/python fw_alif/tools/v3flow_b4.py --board alif-left [--period 500] [--seconds 300]
"""
import argparse
import asyncio
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

HOST = pathlib.Path(__file__).resolve().parents[2] / "host"
sys.path.insert(0, str(HOST))
import direct_test as dt  # noqa: E402
import protocol as P  # noqa: E402

NM = "/opt/nordic/ncs/toolchains/322ac893fe/opt/zephyr-sdk/arm-zephyr-eabi/bin/arm-zephyr-eabi-nm"
JLINK = os.path.join(os.environ.get("JLINK_DIR", "/Applications/SEGGER/JLink"), "JLinkExe")


def counters(snr, elf):
    syms = {}
    for line in subprocess.run([NM, elf], capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if len(p) == 3 and p[2] in ("cameraFramesTaken", "cameraFramesBad"):
            syms[p[2]] = int(p[0], 16)
    with tempfile.NamedTemporaryFile("w", suffix=".jlink", delete=False) as f:
        f.write("".join(f"mem32 0x{a:08x} 1\n" for a in syms.values()) + "qc\n")
    out = subprocess.run([JLINK, "-USB", snr, "-device", "AB1C1F4M51820PH", "-if", "SWD", "-speed", "4000",
                          "-autoconnect", "1", "-CommandFile", f.name], capture_output=True, text=True,
                         stdin=subprocess.DEVNULL, timeout=60).stdout
    vals = {int(m[1], 16): int(m[2], 16) for m in re.finditer(r"^([0-9A-F]{8}) = ([0-9A-F]{8})", out, re.M)}
    return {k: vals.get(a) for k, a in syms.items()}


async def main(a):
    link = dt.Link(a.board)
    await link.connect()
    await link.write(P.set_format_command(P.FORMAT_JPEG, 85) if a.format == "jpeg85"
                     else P.set_format_command(P.FORMAT_RAW, 0))
    await link.write(P.ring_local_command(a.period, 0))
    t0 = time.monotonic()
    fetched, fetch_s = 0, []
    while time.monotonic() - t0 < a.seconds:
        await asyncio.sleep(a.fetch_every)
        _, st = await link.status()
        if not st or not st.fields["frames"]:
            continue
        n = len(link.frames)
        m1 = time.monotonic()
        await link.write(P.fetch_seq_command(st.fields["newest_seq"]))
        while len(link.frames) == n and time.monotonic() - m1 < 20:
            await asyncio.sleep(0.05)
        if len(link.frames) > n:
            fetched += 1
            fetch_s.append(round(link.frames[-1].completed_at - m1, 2))
    _, st = await link.status()
    await link.close(reboot=False)
    elapsed = time.monotonic() - t0
    c = counters(P.BOARDS[a.board]["snr"], a.elf)
    res = {"seconds": round(elapsed, 1), "period_ms": a.period, "expected_about": int(elapsed * 1000 / a.period),
           "status": {k: st.fields.get(k) for k in ("newest_seq", "frames", "skipped", "overwritten", "used_kb")}
           if st else None, "fetched": fetched, "fetch_s": fetch_s, "board_counters": c}
    print(json.dumps(res))
    out = HOST / "logs" / "alif" / f"{time.strftime('%Y%m%d-%H%M%S')}-b4.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(res, indent=1))
    print("saved", out)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="alif-left", choices=sorted(dt.SIDE))
    ap.add_argument("--period", type=int, default=500)
    ap.add_argument("--seconds", type=float, default=300)
    ap.add_argument("--fetch-every", type=float, default=10)
    ap.add_argument("--format", choices=["jpeg85", "raw"], default="jpeg85")
    ap.add_argument("--elf", default=os.path.expanduser("~/alif/build/fw_alif_v3L/zephyr/zephyr.elf"))
    asyncio.run(main(ap.parse_args()))
