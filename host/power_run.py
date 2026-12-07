"""One power setting on one V3 board, end to end (hub #113; Xiaomeng's notes "12.02 硬件讨论-2" §1.4;
direct connection since hub #134):
  [flash] -> debugger off -> PPK2 off 2 s, on -> this computer connects to both boards directly
  (direct_power.py; the bridge is released) -> setting commands (ring = 0xB8 3, the board's own clock)
  -> settle -> record N s (no RTT) -> 0xB9: pictures taken / skipped in the window -> curve + summary.
  After the power cycle the measured board must show a short uptime (R_STATUS now) and a new clock
  generation: that the voltage really dropped (summary "after_power_on").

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
its debug connector; the other board is powered as usual. Both boards are connected to this computer;
the setting commands go to both (--only-measured: the measured board only), like the real system.

Before the first real measurement (phase 3, hub #113): the current readings have not been checked yet
(the 12-02 check was voltage / power cycle / 4.3 V refusal on an open VOUT). Once a board is wired,
record one setting with this script and the same setting once in Nordic's Power Profiler app (close
this script first: one program per PPK2), and compare the mean current before trusting the numbers.

The debug session is closed by the power cycle (flashing leaves the chip's debug logic on until power
is removed). Nothing reads RTT here. Results: logs/ppk2/<time>_<label>/ (current_uA.f32,
summary.json with the setting, the commands, R_STATUS before / after and the frame counts).

Note (hub #184): the ring settings send 0xB6 0 (auto exposure, NO ceiling) or 0xB6 1, so they are measured
without the boot ceiling (~8.3 ms); at the end the ceiling the board had after power-on is put back (R_STATUS).
"""
import argparse
import json
import pathlib
import shlex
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


NM = "/opt/nordic/ncs/toolchains/322ac893fe/opt/zephyr-sdk/arm-zephyr-eabi/bin/arm-zephyr-eabi-nm"


def read_interval(serial, elf):
    """bleConnIntervalUnits of the measured board over J-Link (read only, after the recording)."""
    try:
        out = subprocess.run([NM, str(elf)], capture_output=True, text=True).stdout
        addr = next(line.split()[0] for line in out.splitlines() if line.endswith(" bleConnIntervalUnits"))
        r = subprocess.run([str(pathlib.Path.home() / ".local" / "bin" / "nrfutil"), "device", "read", "--serial-number",
                            serial, "--address", "0x" + addr, "--bytes", "4"], capture_output=True, text=True, timeout=60)
        word = r.stdout.split(":")[1].split()[0]  # 32-bit little-endian word
        return int(word, 16) & 0xFFFF
    except (StopIteration, IndexError, ValueError, OSError, subprocess.SubprocessError):
        return None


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
    ap.add_argument("--format", choices=sorted(FORMATS), default="raw", help="0xB3 before starting (raw by default since "
                    "12-05, Xiaomeng; the #134 / #142 / #151 measurements used jpeg85); raw: frames "
                    "fetched from the ring come as JPEG q85 (firmware default 0xBD 2 85, hub #163) unless --fetch-raw")
    ap.add_argument("--fetch-raw", action="store_true", help="0xBD 0: fetch raw ring frames as stored (300 KB each)")
    ap.add_argument("--period", type=int, default=1000, help="ms")
    ap.add_argument("--interval-ms", type=float, default=None,
                    help="not used for the direct connection (the computer picks it); recorded only")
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
    ap.add_argument("--ready-timeout", type=float, default=40.0, help="s to wait for both boards to be connected")
    ap.add_argument("--no-bridge", "--no-board", dest="no_bridge", action="store_true",
                    help="PPK2 only: power cycle and record (no board needed)")
    ap.add_argument("--port", help="PPK2 port")
    ap.add_argument("--sample-frames", type=int, default=0, help="after recording: fetch the last N ring frames "
                    "(saved next to the curve), mean gray and exposure registers in the summary")
    ap.add_argument("--elf", help="zephyr.elf of the measured board's image: read its connection interval over J-Link after recording")
    ap.add_argument("--serve", action="store_true", help="record through a running `ppk2.py serve` (output held on, no power cycle)")
    ap.add_argument("--pin-reset", action="store_true", help="with --serve: reset the measured board by its J-Link reset pin first")
    ap.add_argument("--out", help="base folder (default host/logs/ppk2)")
    ap.add_argument("--then", action="append", metavar="ARGS",
                    help="another setting on the same links right after (no reconnect), e.g. "
                         "--then '--label M4a --setting ring --period 2000'; repeatable; other options are inherited")
    ap.add_argument("--xm3", help="state of XM3 during the recording (free text, into the summary), e.g. 'connected, mic recording'")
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
    meta = {"label": a.label, "setting": a.setting, "xm3": a.xm3, "measured": f"{name} ({host_name})", "format": a.format,
            "period_ms": a.period, "interval_ms": a.interval_ms, "only_measured": a.only_measured,
            "fw_commit": a.fw_commit or ppk2.fw_commit(), "image": a.image, "commands": []}
    out = ppk2.out_dir_for(a.label, a.out)

    if a.serve:
        # hub #134: a running `ppk2.py serve` holds the output on (a V3 on BT1 only starts with S1)
        try:
            st = ppk2.serve_request({"cmd": "status"}, 10)
        except OSError as e:
            say(f"FAIL no ppk2.py serve running: {e}")
            return 4
        if not st.get("ok") or st.get("mv") != a.mv:
            say(f"FAIL ppk2.py serve: {st} (want {a.mv} mV)")
            return 4

        class Served:
            mv = a.mv

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return False

        ppk_ctx = Served()
    else:
        try:
            ppk_ctx = ppk2.PPK2(a.port)
        except (RuntimeError, OSError, ValueError) as e:
            say(f"FAIL PPK2: {e}")
            return 4

    def do_record(seconds, out_dir, meta_):
        if a.serve:
            r = ppk2.serve_request({"cmd": "record", "seconds": seconds, "out": str(out_dir), "meta": meta_,
                                    "keep_raw": a.keep_raw}, seconds + 120)
            if not r.get("ok"):
                raise RuntimeError(f"ppk2.py serve record: {r}")
            return r["summary"]
        return ppk2.record(ppk_ctx, seconds, out_dir, meta_, a.keep_raw)

    with ppk_ctx as ppk:
        if not a.serve:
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
        # 2./3. the flash tool has exited (debug session closed); a power cycle clears the debug logic.
        # With --serve there is no power cycle (the board would wait for S1): --pin-reset resets the chip
        # through the J-Link reset pin instead (whether that clears the debug logic: measured, hub #134).
        t_on = time.monotonic()
        if a.serve:
            if a.pin_reset:
                r = subprocess.run([str(pathlib.Path.home() / ".local" / "bin" / "nrfutil"), "device", "reset",
                                    "--serial-number", serial or "", "--reset-kind", "RESET_PIN"],
                                   capture_output=True, text=True)
                say(f"== pin reset of {name}: {'ok' if r.returncode == 0 else r.stdout[-200:] + r.stderr[-200:]}")
                meta["reset"] = "pin (nrfutil RESET_PIN), no power cycle"
                t_on = time.monotonic()
            else:
                meta["reset"] = "none (board kept running; PPK2 output held by ppk2.py serve)"
        else:
            say(f"== PPK2 off {a.off_s} s, on")
            ppk.power_cycle(a.off_s)
            meta["reset"] = f"power cycle (PPK2 off {a.off_s} s)"

        if a.no_bridge:
            time.sleep(a.settle)
            do_record(a.seconds, out, meta)
            return 0

        # 4. direct (hub #134): this computer connects to both boards itself, as in real use
        import direct_power
        names = [SIDES[s][1] for s in "LR"]
        say(f"== connecting directly to both boards (measured {name})")
        ds = direct_power.DirectSession(names, measured=host_name, log=say)
        try:
            if not ds.connect(timeout=a.ready_timeout, after=t_on):
                say(f"FAIL boards not connected within {a.ready_timeout} s")
                return 4
            st0 = ds.status(host_name)
            restore = {n: P.ae_restore_command(ds.status(n)) for n in names}  # ceiling at the start (hub #184)
            say(f"   connected {time.monotonic() - t_on:.1f} s after power on; measured board up "
                f"{(st0 or {}).get('now_us', 0) / 1e6:.1f} s, clock generation {(st0 or {}).get('generation')}")
            meta["after_power_on"] = {"board_uptime_s": round((st0 or {}).get("now_us", 0) / 1e6, 2),
                                      "s_since_power_on": round(time.monotonic() - t_on, 2),
                                      "generation": (st0 or {}).get("generation"),
                                      "rebooted": bool(st0) and st0.get("now_us", 1e12) / 1e6 < time.monotonic() - t_on + 2}
            def run_step(a, out, meta):
                """Steps 5-7 for one setting on the links already up (`a`: this step's arguments)."""
                targets = [host_name] if a.only_measured else names

                def send(data, what):
                    meta["commands"].append({"t": round(time.monotonic() - t_on, 3), "what": what, "bytes": data.hex()})
                    ds.send(targets, data)
                    time.sleep(0.3)

                # 5. setting (mode 3: the board's own clock, no bridge reference needed)
                if a.setting != "idle":
                    send(P.set_format_command(*FORMATS[a.format]), f"0xB3 {a.format}")
                    if a.fetch_raw:
                        send(P.fetch_format_command(P.FORMAT_RAW), "0xBD 0")
                if a.setting == "idle":
                    send(P.ring_command(0), "0xB8 0 (ring stopped)")
                elif a.setting in ("ring", "ring-fetch"):
                    send(P.set_exposure_command(None), "0xB6 auto")
                    send(P.ring_local_command(a.period, 0), f"0xB8 3 {a.period}")
                elif a.setting == "ring-fixed":
                    if a.exposure:
                        integ, ag, dg = (int(x, 0) for x in a.exposure.split(","))
                    else:
                        send(P.set_exposure_command(None), "0xB6 auto")
                        send(P.ring_local_command(a.period, 0), f"0xB8 3 {a.period} (to read the exposure)")
                        time.sleep(max(3.0, 3 * a.period / 1000))
                        f = ds.fetch_newest(host_name)
                        if f is None or f.integration is None:
                            say("FAIL no frame to read the exposure from")
                            return 5
                        integ, ag, dg = f.integration, f.analog_gain, f.digital_gain
                        send(P.ring_command(0), "0xB8 0")
                    meta["exposure"] = {"integration": integ, "analog_gain": ag, "digital_gain": dg}
                    send(P.set_exposure_command(integ, ag, dg), f"0xB6 fixed {integ},{ag},{dg}")
                    send(P.ring_local_command(a.period, 0), f"0xB8 3 {a.period}")
                elif a.setting == "timed":
                    send(P.set_exposure_command(None), "0xB6 auto")
                    send(P.timed_command(a.period), f"0xB8 1 {a.period}")
                time.sleep(a.settle)

                # 6. record (the BLE links stay up in their own thread; no RTT, no debugger)
                before = ds.status(host_name)
                frames_rx0 = ds.frames_received(host_name)
                counts0 = ds.frame_counts()
                say(f"== recording {a.seconds:.0f} s")
                if a.setting == "ring-fetch":
                    ds.start_pair_fetches(a.fetch_every)
                try:
                    rec = do_record(a.seconds, out, dict(meta))
                finally:
                    fetches = ds.stop_pair_fetches() if a.setting == "ring-fetch" else []

                # 7. what the board did in the window
                after = ds.status(host_name)
                frames_rx = ds.frames_received(host_name) - frames_rx0
                board_info = {"status_before": before, "status_after": after, "frames_received_in_window": frames_rx,
                              "fetches": fetches}
                if before and after:
                    board_info["stored_in_window"] = after["newest_seq"] - before["newest_seq"]
                    board_info["skipped_in_window"] = after["skipped"] - before["skipped"]
                    board_info["expected_in_window"] = round(a.seconds * 1000 / a.period) if a.setting not in ("idle",) else 0
                rec["board"] = board_info
                rec["frames_in_window"] = ds.frames_since(counts0)
                for n, fl in rec["frames_in_window"].items():
                    if fl:
                        t = sorted(x["transfer_s"] for x in fl)
                        say(f"   {n}: {len(fl)} frames, transfer median {t[len(t) // 2]} s, max {t[-1]} s, "
                            f"lost packets {sum(x['lost'] for x in fl)}")
                rec["links"] = ds.link_info()
                rec["after_power_on"] = meta["after_power_on"]
                if a.elf and serial:
                    units = read_interval(serial, pathlib.Path(a.elf).expanduser())
                    rec["interval_ms_measured_board"] = units * 1.25 if units else None
                    say(f"   connection interval of {name} (J-Link, after the recording): "
                        f"{units * 1.25 if units else 'unknown'} ms")
                if a.sample_frames and after and after.get("newest_seq"):
                    # C2 (hub #134): brightness and exposure of the last frames; pictures stay on this computer
                    frames = []
                    for seq in range(after["newest_seq"] - a.sample_frames + 1, after["newest_seq"] + 1):
                        f = ds.fetch_seq(host_name, seq)
                        if f is None:
                            continue
                        (out / f"frame_{seq}.{'jpg' if f.format == P.FORMAT_JPEG else 'raw'}").write_bytes(f.data)
                        frames.append({"seq": seq, "mean_gray": round(sum(f.pixels) / len(f.pixels), 2),
                                       "integration": f.integration, "analog_gain": f.analog_gain,
                                       "digital_gain": f.digital_gain, "bytes": len(f.data)})
                    rec["sample_frames"] = frames
                    say("   frames: " + "; ".join(f"#{x['seq']} gray {x['mean_gray']} intg {x['integration']} "
                                                  f"again {x['analog_gain']} dgain {x['digital_gain']}" for x in frames))
                (out / "summary.json").write_text(json.dumps(rec, indent=1, ensure_ascii=False, default=str), "utf-8")
                say(f"== {a.label}: mean {rec['mean_uA']} µA ({rec['mean_mW']} mW); stored "
                    f"{board_info.get('stored_in_window')} / skipped {board_info.get('skipped_in_window')} "
                    f"(expected {board_info.get('expected_in_window')}), frames received {frames_rx} -> {out}")
                return 0

            rc = run_step(a, out, meta)
            # --then: further settings on the same links, no reconnect in between (hub #134 retest with XM3)
            for k, extra in enumerate(a.then or []):
                if rc:
                    return rc
                sa = ap.parse_args(shlex.split(extra), namespace=argparse.Namespace(**{**vars(a), "label": None}))
                if not sa.label:
                    say(f"FAIL --then {extra!r}: needs --label")
                    return 2
                ds.send([SIDES[x][1] for x in "LR"], P.ring_command(0))  # stop the ring / timed capture
                time.sleep(1.0)
                smeta = {**meta, "label": sa.label, "setting": sa.setting, "xm3": sa.xm3, "format": sa.format,
                         "period_ms": sa.period, "commands": [],
                         "same_links_as": a.label, "step": k + 2}
                say(f"== next setting on the same links: {sa.label} ({sa.setting})")
                rc = run_step(sa, ppk2.out_dir_for(sa.label, sa.out), smeta)
            return rc
        finally:
            for n, cmd in (locals().get("restore") or {}).items():
                if cmd:
                    try:
                        ds.send([n], cmd)  # the exposure ceiling as it was at the start (hub #184)
                    except Exception:
                        pass
            ds.close(stop_ring=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
