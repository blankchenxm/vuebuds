"""One power setting on one V3 board, end to end (hub #113; Xiaomeng's notes "12.02 硬件讨论-2" §1.4):
  [flash] -> debugger off -> PPK2 off 2 s, on -> bridge reconnects -> setting commands -> settle ->
  record N s (no RTT) -> 0xB9: pictures taken / skipped in the window -> current curve + summary.

  python power_run.py --label M1 --setting idle
  python power_run.py --label M2 --setting ring --format jpeg85 --period 1000
  python power_run.py --label M5 --setting ring-fixed --period 1000     # exposure from a fresh frame
  python power_run.py --label M6 --setting ring --format raw
  python power_run.py --label M8-100 --setting idle --interval-ms 100
  python power_run.py --label M3 --setting ring-fetch --fetch-every 10
  python power_run.py --label M4a --setting ring --period 2000
  python power_run.py --label M4b --setting timed --period 2000
  python power_run.py --label N1 --setting ring --image ~/vuebuds-fw/v3/<128 MHz image>.hex
  python power_run.py --label M7-M2 --setting ring --period 500 --image ~/vuebuds-fw/v3/V3L_QVGA.hex
  python power_run.py --label resistor --no-bridge --seconds 10           # PPK2 only (no board)

Wiring (ppk2.py SAFETY): PPK2 VOUT -> BT1 +, GND -> BT1 - of the measured board (--measured, default
L); that board has no other supply (no battery, no XM3 battery, nothing on TP24). The J-Link stays on
its debug connector; the other board is powered as usual. Both boards connect to the bridge; the
setting commands go to both (--only-measured: the measured board only), like the real system.

Before the first real measurement (phase 3, hub #113): the current readings have not been checked yet
(the 12-02 check was voltage / power cycle / 4.3 V refusal on an open VOUT). Once a board is wired,
record one setting with this script and the same setting once in Nordic's Power Profiler app (close
this script first: one program per PPK2), and compare the mean current before trusting the numbers.

The debug session is closed by the power cycle (flashing leaves the chip's debug logic on until power
is removed). Nothing reads RTT here. Results: logs/ppk2/<time>_<label>/ (current_uA.f32,
summary.json with the setting, the commands, R_STATUS before / after and the frame counts).
"""
import argparse
import json
import pathlib
import subprocess
import sys
import time

import ppk2
import protocol

P = protocol
HERE = pathlib.Path(__file__).resolve().parent
FLASH = HERE.parent / "fw_nrf5340" / "tools" / "v3_flash.py"
SIDES = {"L": ("V3L", "v3-left"), "R": ("V3R", "v3-right")}
FORMATS = {"jpeg85": (P.FORMAT_JPEG, 85), "jpeg60": (P.FORMAT_JPEG, 60), "raw": (P.FORMAT_RAW, 0)}
SETTINGS = ("idle", "ring", "ring-fixed", "ring-fetch", "timed")


def say(msg):
    print(msg, flush=True)


def local():
    return json.loads(P.V3_LOCAL.read_text("utf-8")) if P.V3_LOCAL.exists() else {}


def flash(serial, image):
    """v3_flash.py (the same command sw-mac uses); returns (ok, last line, firmware commit or None)."""
    r = subprocess.run([sys.executable, str(FLASH), "--serial", serial, "--image", str(image)],
                       capture_output=True, text=True)
    last = (r.stdout.strip().splitlines() or [""])[-1]
    commit = None
    manifest = pathlib.Path(image).parent / "manifest.json"
    if manifest.exists():
        m = json.loads(manifest.read_text("utf-8"))
        commit = next((e.get("commit") for e in m.get("images", []) if e.get("file") == pathlib.Path(image).name),
                      m.get("commit"))
    return r.returncode == 0, last, commit


def status_of(ss, board):
    r = ss.status([board])[0]
    return r


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--label", required=True, help="M1, M2 ... (folder name)")
    ap.add_argument("--setting", choices=SETTINGS, default="idle",
                    help="idle: connected, ring stopped; ring: 0xB8 2; ring-fixed: ring with fixed exposure "
                         "(camera stays awake); ring-fetch: ring + a pair fetch every --fetch-every s; "
                         "timed: 0xB8 1 (a picture sent every period)")
    ap.add_argument("--format", choices=sorted(FORMATS), default="jpeg85", help="0xB3 before starting")
    ap.add_argument("--period", type=int, default=1000, help="ms")
    ap.add_argument("--interval-ms", type=float, default=15.0, help="bridge connection interval (both links)")
    ap.add_argument("--fetch-every", type=float, default=10.0, help="ring-fetch: s between pair fetches")
    ap.add_argument("--exposure", help="ring-fixed: INTEGRATION,AGAIN,DGAIN (default: from a fresh ring frame)")
    ap.add_argument("--measured", choices="LR", default="L", help="the board on the PPK2")
    ap.add_argument("--only-measured", action="store_true", help="send the setting commands to the measured board only")
    ap.add_argument("--image", help="flash this application-core image first (v3_flash.py)")
    ap.add_argument("--fw-commit", help="firmware commit on the board, if not flashed here")
    ap.add_argument("--mv", type=int, default=ppk2.DEFAULT_MV, help=f"PPK2 output, at most {ppk2.MAX_MV} mV")
    ap.add_argument("--seconds", type=float, default=300.0, help="recording length")
    ap.add_argument("--settle", type=float, default=5.0, help="s between the setting commands and the recording")
    ap.add_argument("--off-s", type=float, default=2.0, help="PPK2 off time of the power cycle")
    ap.add_argument("--ready-timeout", type=float, default=30.0, help="s to wait for the bridge to reconnect")
    ap.add_argument("--no-bridge", action="store_true", help="PPK2 only: power cycle and record (no board needed)")
    ap.add_argument("--port", help="PPK2 port")
    ap.add_argument("--out", help="base folder (default host/logs/ppk2)")
    ap.add_argument("--keep-raw", action="store_true")
    a = ap.parse_args()

    try:
        ppk2.check_mv(a.mv)
    except ppk2.VoltageRefused as e:
        say(f"REFUSED {e}")
        return 2
    name, host_name = SIDES[a.measured]
    boards = local()
    serial = boards.get(name, {}).get("snr")
    if a.image and not serial:
        say(f"FAIL no J-Link serial for {name} in {P.V3_LOCAL.name}")
        return 2
    meta = {"label": a.label, "setting": a.setting, "measured": f"{name} ({host_name})", "format": a.format,
            "period_ms": a.period, "interval_ms": a.interval_ms, "only_measured": a.only_measured,
            "fw_commit": a.fw_commit or ppk2.fw_commit(), "image": a.image, "commands": []}
    out = ppk2.out_dir_for(a.label, a.out)

    try:
        ppk = ppk2.PPK2(a.port)
    except (RuntimeError, OSError, ValueError) as e:
        say(f"FAIL PPK2: {e}")
        return 4
    with ppk:
        ppk.set_voltage(a.mv)
        ppk.on()
        # 1. flash (the board runs on the PPK2 meanwhile)
        if a.image:
            time.sleep(1.0)
            say(f"== flash {a.image} on {name} (J-Link {serial})")
            ok, last, commit = flash(serial, pathlib.Path(a.image).expanduser())
            say(f"   {last}")
            if not ok:
                return 3
            meta["fw_commit"] = commit or meta["fw_commit"]
        # 2./3. the flash tool has exited (debug session closed); power cycle clears the debug logic
        say(f"== PPK2 off {a.off_s} s, on")
        t_on = time.monotonic()
        ppk.power_cycle(a.off_s)

        if a.no_bridge:
            time.sleep(a.settle)
            ppk2.record(ppk, a.seconds, out, meta, a.keep_raw)
            return 0

        # 4. bridge
        import bridge
        from m2_test import Session
        names = [SIDES[s][1] for s in "LR"]
        missing = [n for n in names if not P.BOARDS[n].get("address")]
        if missing:
            say(f"FAIL no BLE address for {missing} ({P.V3_LOCAL.name})")
            return 2
        say(f"== waiting for the bridge to reconnect {name} (interval {a.interval_ms} ms)")
        try:
            br_ctx = bridge.Bridge(on_text=lambda s, t: None)
        except (RuntimeError, OSError) as e:
            say(f"FAIL bridge: {e}")
            return 4
        with br_ctx as br:
            ss = Session(br, names)
            br.configure([P.BOARDS[n]["address"] for n in names], a.interval_ms)
            slot = "LR".index(a.measured)
            if not br.wait_ready([slot], timeout=a.ready_timeout, after=t_on) or not br.wait_ready(range(2), timeout=10):
                say(f"FAIL boards not ready through the bridge within {a.ready_timeout} s: {br.links}")
                return 4
            say(f"   ready {time.monotonic() - t_on:.1f} s after power on; links "
                + ", ".join(f"{l.address} {l.interval_ms} ms" for l in br.links))
            time.sleep(1.0)
            ss.sync()
            board = ss.boards[slot]
            mask = (1 << slot) if a.only_measured else ss.mask

            def send(data, what):
                meta["commands"].append({"t": round(time.monotonic() - t_on, 3), "what": what, "bytes": data.hex()})
                br.write(mask, data)
                time.sleep(0.3)

            # 5. setting
            if a.setting != "idle":
                # the ring needs the bridge's reference point (0xB5, every 5 s)
                t_end = time.monotonic() + 12
                while time.monotonic() < t_end:
                    st = status_of(ss, board)
                    if st and st.get("synced"):
                        break
                    time.sleep(0.5)
                send(P.set_format_command(*FORMATS[a.format]), f"0xB3 {a.format}")
            if a.setting == "idle":
                send(P.ring_command(0), "0xB8 0 (ring stopped)")
            elif a.setting in ("ring", "ring-fetch"):
                send(P.set_exposure_command(None), "0xB6 auto")
                send(P.ring_command(a.period), f"0xB8 2 {a.period}")
            elif a.setting == "ring-fixed":
                if a.exposure:
                    integ, ag, dg = (int(x, 0) for x in a.exposure.split(","))
                else:
                    send(P.set_exposure_command(None), "0xB6 auto")
                    send(P.ring_command(a.period), f"0xB8 2 {a.period} (to read the exposure)")
                    time.sleep(max(3.0, 3 * a.period / 1000))
                    frames, _, _ = ss.fetch(board, P.fetch_nearest_command(ss.bridge_now()))
                    if not frames or frames[0][1].integration is None:
                        say("FAIL no frame to read the exposure from")
                        return 5
                    f = frames[0][1]
                    integ, ag, dg = f.integration, f.analog_gain, f.digital_gain
                    send(P.ring_command(0), "0xB8 0")
                meta["exposure"] = {"integration": integ, "analog_gain": ag, "digital_gain": dg}
                send(P.set_exposure_command(integ, ag, dg), f"0xB6 fixed {integ},{ag},{dg}")
                send(P.ring_command(a.period), f"0xB8 2 {a.period}")
            elif a.setting == "timed":
                send(P.set_exposure_command(None), "0xB6 auto")
                send(P.timed_command(a.period), f"0xB8 1 {a.period}")
            time.sleep(a.settle)

            # 6. record (bridge traffic keeps flowing in its thread; no RTT)
            before = status_of(ss, board)
            frames_rx0 = sum(1 for k, _ in board.events if k == "frame")
            say(f"== recording {a.seconds:.0f} s")
            fetches = []
            if a.setting == "ring-fetch":
                import threading
                stop = threading.Event()

                def fetcher():
                    while not stop.wait(a.fetch_every):
                        t = ss.bridge_now() - 2_000_000
                        marks = [b.mark() for b in ss.boards]
                        t0 = time.monotonic()
                        ss.send(P.fetch_nearest_command(t))
                        got = [b.wait(m, lambda k, o: k == "frame", 30.0)[1] for b, m in zip(ss.boards, marks)]
                        fetches.append({"t": round(t0 - t_on, 3), "ok": all(got),
                                        "s": round(max(g.completed_at for g in got) - t0, 3) if all(got) else None})
                th = threading.Thread(target=fetcher, daemon=True)
                th.start()
            try:
                summary_meta = dict(meta)
                rec = ppk2.record(ppk, a.seconds, out, summary_meta, a.keep_raw)
            finally:
                if a.setting == "ring-fetch":
                    stop.set()
                    th.join(timeout=35)

            # 7. what the board did in the window
            after = status_of(ss, board)
            frames_rx = sum(1 for k, _ in board.events if k == "frame") - frames_rx0
            board_info = {"status_before": before, "status_after": after, "frames_received_in_window": frames_rx,
                          "fetches": fetches}
            if before and after:
                board_info["stored_in_window"] = after["newest_seq"] - before["newest_seq"]
                board_info["skipped_in_window"] = after["skipped"] - before["skipped"]
                board_info["expected_in_window"] = round(a.seconds * 1000 / a.period) if a.setting != "idle" else 0
            rec["board"] = board_info
            rec["links"] = [{"address": l.address, "interval_ms": l.interval_ms, "mtu": l.mtu} for l in br.links]
            (out / "summary.json").write_text(json.dumps(rec, indent=1, ensure_ascii=False, default=str), "utf-8")
            say(f"== {a.label}: mean {rec['mean_uA']} µA ({rec['mean_mW']} mW); stored "
                f"{board_info.get('stored_in_window')} / skipped {board_info.get('skipped_in_window')} "
                f"(expected {board_info.get('expected_in_window')}), frames received {frames_rx} -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
