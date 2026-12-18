"""Mac client for fw_alif on the SK-B1 (hub #300): BLE throughput (T2), a picture with frame header v2 (T4),
and the camera test commands. Same GATT service and packet format as the nRF boards (host/protocol.py).

    host/.venv/bin/python fw_alif/tools/alif_ble.py bench 20            # 0xB1 for 20 s, then 0xB0
    host/.venv/bin/python fw_alif/tools/alif_ble.py snap out.png        # 0xB2: last camera frame
    host/.venv/bin/python fw_alif/tools/alif_ble.py run 1 4 0x21 0 6 0  # 0xE0 w d p i n g (see main.c)
    ... reg 0x30A5 0x01 / clear / cpiw 644 / mclk 17
Several commands in one connection: separate them with "," (e.g. `run 0 8 0x21 0 4 0 , snap a.png`).
The board advertises as "mustardA" (the V3 tools look for mustardL / mustardR).
"""
import asyncio
import os
import pathlib
import struct
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "host"))
import protocol  # noqa: E402
from bleak import BleakClient, BleakScanner  # noqa: E402

NAME = os.environ.get("ALIF_NAME", "mustardA")  # hub #307 builds: mustardL / mustardR
RESULT = struct.Struct("<iIIIIIBBxxI")  # cam_result_t (fw_alif/src/cam.h)
RESULT_FIELDS = ("status", "frames_ok", "frames_err", "first_ms", "period_us", "bytes", "or_all", "and_all",
                 "pattern_errors")


class Session:
    def __init__(self):
        self.frames = []
        self.replies = asyncio.Queue()
        self.bytes = 0
        self.packets = 0
        self.asm = protocol.FrameAssembler(self.frames.append, on_event=lambda m: print("  [asm]", m),
                                           on_reply=lambda r: self.replies.put_nowait(r))

    def on_data(self, _char, data: bytearray):
        self.bytes += len(data)
        self.packets += 1
        self.asm.feed(bytes(data))


def num(s):
    return int(s, 0)


async def main(argv):
    cmds, cur = [], []
    for a in argv:
        if a == ",":
            cmds.append(cur)
            cur = []
        else:
            cur.append(a)
    if cur:
        cmds.append(cur)

    dev = await BleakScanner.find_device_by_filter(
        lambda d, adv: (adv.local_name or d.name or "") == NAME, timeout=15.0)
    if dev is None:
        sys.exit(f"{NAME} not found")
    s = Session()
    async with BleakClient(dev) as client:
        print(f"connected to {NAME}, MTU {client.mtu_size}")
        await client.start_notify(protocol.DATA_UUID, s.on_data)
        await asyncio.sleep(1.0)  # let the board ask for 2M PHY / MTU

        async def write(b):
            await client.write_gatt_char(protocol.CONTROL_UUID, bytes(b), response=False)

        for c in cmds:
            op, args = c[0], c[1:]
            if op == "bench":
                secs = float(args[0]) if args else 20
                s.frames.clear()
                b0, p0, t0 = s.bytes, s.packets, time.monotonic()
                await write([protocol.CMD_STREAM_START])
                await asyncio.sleep(secs)
                await write([0xB0])
                el = time.monotonic() - t0
                await asyncio.sleep(2.0)
                got = s.bytes - b0
                fr = [f for f in s.frames]
                print(f"bench: {len(fr)} frames, {s.packets - p0} packets, {got} bytes in {el:.1f} s = "
                      f"{got / el / 1000:.1f} kB/s ({got / el / 1024:.1f} KiB/s); lost packets "
                      f"{sum(f.lost_packets for f in fr)}")
                if fr:
                    d = [f.duration_s for f in fr]
                    print(f"  per frame {fr[0].width}x{fr[0].height}: {min(d):.2f}-{max(d):.2f} s, "
                          f"{sum(len(f.data) for f in fr) / sum(d) / 1000:.1f} kB/s while sending")
            elif op == "snap":
                out = pathlib.Path(args[0] if args else "alif_snap.png")
                s.frames.clear()
                t0 = time.monotonic()
                await write([protocol.CMD_SNAPSHOT])
                while not s.frames and time.monotonic() - t0 < 30:
                    await asyncio.sleep(0.1)
                if not s.frames:
                    print("snap: no frame in 30 s")
                    continue
                f = s.frames[0]
                print(f"snap: {f.width}x{f.height} v{f.version} format {f.format} {len(f.data)} bytes in "
                      f"{f.duration_s:.2f} s, frame_id {f.frame_id}, capture_us {f.capture_us}, exposure "
                      f"{f.exposure}, lost {f.lost_packets}")
                import cv2
                import numpy as np
                img = np.frombuffer(f.pixels, np.uint8).reshape(f.height, f.width)
                cv2.imwrite(str(out), img)
                print(f"  saved {out}")
            elif op == "run":
                v = [num(a) for a in args]
                await write([0xE0] + v)
                try:
                    r = await asyncio.wait_for(s.replies.get(), timeout=60)
                    raw = r.fields.get("raw", b"")
                    print("run", args, dict(zip(RESULT_FIELDS, RESULT.unpack_from(raw))) if
                          len(raw) >= RESULT.size else raw.hex())
                except asyncio.TimeoutError:
                    print("run: no reply in 60 s")
            elif op == "reg":
                reg, val = num(args[0]), num(args[1])
                await write([0xE2, reg >> 8, reg & 0xFF, val])
            elif op == "clear":
                await write([0xE3])
            elif op == "cpiw":
                w = num(args[0])
                await write([0xE4, w >> 8, w & 0xFF])
            elif op == "mclk":
                await write([0xE1, num(args[0])])
                await asyncio.sleep(0.5)
            elif op == "raw":  # any control command, e.g. raw 0xE5
                await write([num(a) for a in args])
            elif op == "sleep":
                await asyncio.sleep(float(args[0]))
            else:
                print("unknown command", op)
            await asyncio.sleep(0.3)


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1:]))
