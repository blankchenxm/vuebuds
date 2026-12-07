"""hub #134 C3: exposure ceiling test with on-screen prompts (Xiaomeng operates, fw-mac prepared, 12-05).

Both V3 boards, VGA, a picture every second into the ring as raw (0xB3 0), camera asleep between pictures.
For each light (normal / dim) and each auto exposure ceiling (default 0xB6 0, then 0xB6 2 with 43 / 22 / 11
lines; flicker step = the same number of lines, as in #134 C2) three segments:
  hand   a hand waved in front of the lenses, ~1 back-and-forth per second, --seconds s
  card   a text card swung in front of the lenses, --seconds s
  still  the card held still, 3 pictures (reference)
After each segment the ring stops and every picture of it is fetched as JPEG q95 (0xBD 2 95), plus --raw
raw pictures per board (0xBD 0) for later denoising tests. Pictures and a CSV stay on this computer:
  host/captures/exposure_c3/<time>/<light>/<ceiling>/<segment>/<L|R>_<seq>_<ceiling>.jpg | .png (raw)
  host/captures/exposure_c3/<time>/pictures.csv
At the end the exposure ceiling goes back to what the board had at the start (R_STATUS; hub #184) and the fetch
format to JPEG 85 (0xBD 2 85).

  VUEBUDS_BY_UUID=1 .venv/bin/python exposure_test.py               # the real test (prompts)
  VUEBUDS_BY_UUID=1 .venv/bin/python exposure_test.py --dry-run     # no prompts, short segments
"""
import argparse
import asyncio
import csv
import datetime
import os
import pathlib
import sys
import time

import cv2
import numpy as np

import direct_accept as da
import direct_test as dt
import protocol as P

HERE = pathlib.Path(__file__).resolve().parent
LEVELS = {"default": None, "43": 43, "22": 22, "11": 11}  # lines (12-05 firmware, VGA line 768 us: 33 / 17 / 8.4 ms;
# from hub #184 the VGA line is 688 us: 48 / 24 / 12 lines for the same times, and "default" sends 0xB6 0 = no ceiling)
LIGHTS = {"normal": "正常室内光（平时的灯，都开着）", "dim": "偏暗（关掉大部分灯，只留一盏远一点的，或者拉上窗帘）"}
CARD_HINT = ("卡片：一张 A4 纸，上面三行字，字高分别约 4 cm、1.5 cm、6 mm（粗一点的黑色马克笔或打印的粗体）。"
             "拿在镜头前约 35 cm（两块板都能拍到的地方）。")


def now_board(offs, name):
    return int(time.monotonic() * 1e6 + offs[name]["off_us"])


async def ask(text, dry):
    print("\n" + "=" * 70 + "\n" + text, flush=True)
    if dry:
        print("(dry run: no wait)")
        return
    await asyncio.get_running_loop().run_in_executor(None, input, ">>> 准备好了按回车 ")


async def set_level(links, lines):
    for l in links:
        await l.write(P.set_exposure_command(None) if lines is None else P.set_ae_limit_command(lines, lines))


async def ring_segment(links, seconds):
    """Ring on both boards from a common T0 (2 s ahead) for `seconds`, then stopped. Returns {name: [seq...]}."""
    first = {}
    for l in links:
        _, st = await l.status()
        first[l.name] = st.fields["newest_seq"] + 1
    offs = {l.name: await da.offset(l, n=8) for l in links}
    m0 = time.monotonic() + 2.0
    for l in links:
        await l.request(P.ring_local_command(1000, int(m0 * 1e6 + offs[l.name]["off_us"])), P.R_STATUS)
    await asyncio.sleep(max(0.0, m0 - time.monotonic()))
    print(f"   拍摄中 {seconds:.0f} s …", flush=True)
    await asyncio.sleep(seconds + 0.7)  # the last picture is stored ~0.55 s after its wake time
    seqs = {}
    for l in links:
        await l.request(P.ring_command(0), P.R_STATUS)
        _, st = await l.status()
        seqs[l.name] = list(range(first[l.name], st.fields["newest_seq"] + 1))
    return seqs


def save(frame, rf, path_base, raw):
    if raw or frame.format == P.FORMAT_RAW:
        img = np.frombuffer(frame.data, np.uint8).reshape(frame.height, frame.width)
        path = path_base.with_suffix(".png")
        cv2.imwrite(str(path), img)
    else:
        path = path_base.with_suffix(".jpg")
        path.write_bytes(frame.data)
        img = cv2.imdecode(np.frombuffer(frame.data, np.uint8), cv2.IMREAD_GRAYSCALE)
    return path, (float(img.mean()) if img is not None else None)


async def fetch_board(l, seqs, raw_seqs, folder, tag, light, level, segment, rows):
    side = "L" if l.name == "v3-left" else "R"
    for raw in (False, True):
        todo = raw_seqs if raw else seqs
        if not todo:
            continue
        await l.write(P.fetch_format_command(P.FORMAT_RAW) if raw else P.fetch_format_command(P.FORMAT_JPEG, 95))
        for seq in todo:
            t = time.monotonic()
            _, rf, fr, why = await da.fetch_one(l, P.fetch_seq_command(seq), timeout=40 if raw else 20)
            if fr is None:
                rows.append({"light": light, "ceiling": level, "segment": segment, "side": side, "seq": seq,
                             "missing": why})
                continue
            path, mean = save(fr, rf, folder / f"{side}_{seq}_{tag}", raw)
            rows.append({"light": light, "ceiling": level, "segment": segment, "side": side, "seq": seq,
                         "capture_us": rf["capture_us"], "format": "raw" if raw else f"jpeg q{fr.quality}",
                         "integration_lines": fr.integration, "analog_gain_reg": fr.analog_gain,
                         "digital_gain_reg": fr.digital_gain, "mean": round(mean, 1) if mean is not None else None,
                         "bytes": len(fr.data), "fetch_s": round(time.monotonic() - t, 2),
                         "file": str(path.relative_to(folder.parents[2]))})
    await l.write(P.fetch_format_command(P.FORMAT_JPEG, 95))


async def main(a):
    out = HERE / "captures" / "exposure_c3" / datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=True)
    rows, log = [], []
    links = [dt.Link("v3-left"), dt.Link("v3-right")]
    restore = {}
    for l in links:
        await l.connect()
        _, st = await l.status()
        restore[l.name] = P.ae_restore_command(st.fields if st else None)  # the ceiling at the start (hub #184)
    t_start = time.monotonic()
    try:
        for l in links:
            await l.write(P.set_format_command(P.FORMAT_RAW))
            await l.write(P.fetch_format_command(P.FORMAT_JPEG, 95))
        await ask("开始。两块板放在桌上、镜头朝向你；接下来按屏幕提示做。\n" + CARD_HINT, a.dry_run)
        for light in a.lights:
            await ask(f"【光线：{light}】请把光调成：{LIGHTS[light]}。调好以后按回车。", a.dry_run)
            for level in a.levels:
                lines = LEVELS[level]
                tag = "AEdefault" if lines is None else f"AE{lines}"
                await set_level(links, lines)
                # the ceiling is written after a picture (before S2): 3 pictures to apply it and let AE settle
                print(f"\n-- 最长曝光 {level}{'' if lines is None else ' 行'}：先拍 3 张让自动曝光稳定（不用动）…", flush=True)
                await ring_segment(links, 3)
                for segment, text, secs in (
                        ("hand", "手在镜头前来回晃，大约一秒一个来回，一直晃到提示结束", a.seconds),
                        ("card", "拿着字卡在镜头前左右来回摆，大约一秒一个来回，一直摆到提示结束", a.seconds),
                        ("still", "字卡放在镜头前不动（约 35 cm），保持到提示结束", 3)):
                    await ask(f"[{light} / 最长曝光 {level} / {segment}] {text}。按回车后 2 秒开始，拍 {secs} s。",
                              a.dry_run)
                    t_seg = time.monotonic()
                    seqs = await ring_segment(links, secs)
                    print("   拍完了，可以停下。正在取图（不用动）…", flush=True)
                    folder = out / light / tag / segment
                    folder.mkdir(parents=True, exist_ok=True)
                    tasks = []
                    for l in links:
                        s = seqs[l.name]
                        # raw pictures (slow: ~5-10 s each) only from the still segment unless --raw-moving
                        mid = len(s) // 2
                        raw_seqs = s[-a.raw:] if segment == "still" else (s[mid:mid + a.raw] if a.raw_moving else [])
                        if a.dry_run:
                            s, raw_seqs = s[:a.dry_frames], raw_seqs[:1]
                        tasks.append(fetch_board(l, s, raw_seqs, folder, tag, light, level, segment, rows))
                    await asyncio.gather(*tasks)
                    log.append({"light": light, "ceiling": level, "segment": segment,
                                "seconds": round(time.monotonic() - t_seg, 1),
                                "pictures": {n: len(v) for n, v in seqs.items()}})
                    print(f"   这一段用了 {log[-1]['seconds']} s（拍 + 取）", flush=True)
    finally:
        for l in links:
            try:
                await l.request(P.ring_command(0), P.R_STATUS)
                if restore.get(l.name):
                    await l.write(restore[l.name])  # the exposure ceiling as it was at the start (hub #184)
                await l.write(P.fetch_format_command(P.FORMAT_JPEG, 85))
            except Exception:
                pass
            await l.close()
        keys = ["light", "ceiling", "segment", "side", "seq", "capture_us", "format", "integration_lines",
                "analog_gain_reg", "digital_gain_reg", "mean", "bytes", "fetch_s", "file", "missing"]
        with open(out / "pictures.csv", "w", newline="") as f:
            w = csv.DictWriter(f, keys)
            w.writeheader()
            w.writerows(rows)
        total = time.monotonic() - t_start
        print(f"\n结束。共 {total / 60:.1f} 分钟，{len(rows)} 张；图和表在 {out}")
        (out / "segments.txt").write_text("\n".join(str(x) for x in log) + f"\ntotal {total:.0f} s\n")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lights", nargs="+", default=list(LIGHTS), choices=list(LIGHTS))
    ap.add_argument("--levels", nargs="+", default=list(LEVELS), choices=list(LEVELS))
    ap.add_argument("--seconds", type=float, default=15.0, help="hand / card segment length")
    ap.add_argument("--raw", type=int, default=2, help="raw pictures per board per segment (0xBD 0, ~5 s each)")
    ap.add_argument("--raw-moving", action="store_true", help="also --raw raw pictures from the hand / card segments")
    ap.add_argument("--dry-run", action="store_true", help="no prompts; fetch only --dry-frames per segment")
    ap.add_argument("--dry-frames", type=int, default=2)
    a = ap.parse_args()
    if os.environ.get("VUEBUDS_BY_UUID") is None:
        print("note: set VUEBUDS_BY_UUID=1 while the XM3 boards (same names) are around")
    asyncio.run(main(a))
