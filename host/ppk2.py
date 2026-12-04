"""Nordic PPK2 in Source meter mode: power one V3 board through its battery pads (BT1) and record
its current (hub #113; Xiaomeng's notes "12.02 硬件讨论-2" §1.4 / §5).

  python ppk2.py list                                   # PPK2s on USB (serial, port)
  python ppk2.py on --mv 3700 --seconds 60              # output on for 60 s, mean current every second, then off
  python ppk2.py off
  python ppk2.py cycle --mv 3700 --seconds 10           # off 2 s, on (the board reboots, debug state cleared), hold 10 s
  python ppk2.py record --mv 3700 --seconds 300 --label M1 --setting "idle, bridge 15 ms"
  python ppk2.py serve --mv 3700     # output on until "off"; power_run.py --serve records through it

SAFETY
- The output voltage is capped at MAX_MV = 4200 mV in this file (BT1 takes 3.0-4.2 V; the PPK2 can
  give 5 V). Anything above is refused before the PPK2 is touched; no option changes that.
- Order is fixed: output off -> Source meter mode -> voltage -> output on.
- The board under test must have NO other supply: no battery on BT1, no XM3 battery, nothing on
  TP24 (5 V; the charger would push current into BT1). The PPK2 is not protected against back-feed.
- The output is never left on: every command switches it off when it ends (also on Ctrl-C), and the
  PPK2 is reset when the port closes (ppk2-api). "on" / "cycle" hold it for --seconds.

Library: ppk2-api (IRNAS, https://github.com/IRNAS/ppk2-api-python), pinned to commit 6f5cdcc in
requirements.txt; Nordic publishes no Python API for the PPK2 and points to this one.

Recordings (record, and power_run.py) go to logs/ppk2/<time>_<label>/:
  current_uA.f32    every sample as float32 µA, 100 000 per second (numpy.fromfile(..., "<f4"))
  summary.json      voltage, seconds, label / setting, firmware commit, start time, PPK2 serial,
                    samples (expected / got / counter gaps), mean / min / max µA, mean per second
  raw.bin           the PPK2's 4-byte words as received (only with --keep-raw)
"""
import argparse
import datetime
import json
import pathlib
import subprocess
import sys
import threading
import time
from typing import Optional

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent

MAX_MV = 4200  # V3 BT1: 3.0-4.2 V. Hard limit, deliberately not an option.
MIN_MV = 800   # the PPK2's lowest output
DEFAULT_MV = 3700
SAMPLE_RATE = 100_000
PPK2_VID, PPK2_PID = 0x1915, 0xC00A
COUNTER_SHIFT, COUNTER_MASK = 18, 0x3F  # 6-bit sample counter in every 4-byte word (bits 18-23)
LIB_COMMIT = "6f5cdcc444643f18182022cb2550928aa92854aa"


class VoltageRefused(ValueError):
    pass


def check_mv(mv) -> int:
    """The only way a voltage reaches the PPK2. Raises VoltageRefused outside MIN_MV..MAX_MV."""
    mv = int(mv)
    if mv > MAX_MV:
        raise VoltageRefused(f"{mv} mV refused: above the {MAX_MV} mV limit for V3's BT1 (3.0-4.2 V)")
    if mv < MIN_MV:
        raise VoltageRefused(f"{mv} mV refused: the PPK2's lowest output is {MIN_MV} mV")
    return mv


def find_ppk2():
    """[(port, serial)] of the PPK2s' data ports (each PPK2 shows two CDC ports; the data one is first)."""
    from serial.tools import list_ports
    by_serial = {}
    for p in list_ports.comports():
        if (p.vid, p.pid) == (PPK2_VID, PPK2_PID) or (p.product or "") == "PPK2":
            by_serial.setdefault(p.serial_number or "?", []).append(p)
    out = []
    for sn, ports in by_serial.items():
        ports.sort(key=lambda p: ((p.location or "").endswith("1") is False, p.device))
        out.append((ports[0].device, sn))
    return out


def fw_commit() -> str:
    try:
        c = subprocess.run(["git", "-C", str(REPO), "rev-parse", "--short=7", "HEAD"], capture_output=True,
                           text=True, check=True).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(REPO), "status", "--porcelain", "--", "fw_nrf5340", "fw/sensors"],
                               capture_output=True, text=True).stdout.strip()
        return f"repo {c}{'-dirty' if dirty else ''} (not read from the board)"
    except (subprocess.CalledProcessError, FileNotFoundError):
        return "unknown"


class PPK2:
    """One PPK2 in Source meter mode. Use as a context manager: the output is switched off on exit."""

    def __init__(self, port: Optional[str] = None, log=print):
        from ppk2_api.ppk2_api import PPK2_API
        self.log = log
        found = find_ppk2()
        if port is None:
            if not found:
                raise RuntimeError("no PPK2 on USB (macOS: plugged in and allowed as an accessory?)")
            if len(found) > 1:
                raise RuntimeError(f"several PPK2s ({found}); pick one with --port")
            port, self.serial = found[0]
        else:
            self.serial = next((sn for p, sn in found if p == port), "?")
        self.port = port
        self.mv = None     # voltage set in this session (None: output may not be switched on)
        self.is_on = False
        self._api = PPK2_API(port, timeout=1, write_timeout=1, exclusive=True)
        self._api.toggle_DUT_power("OFF")  # whatever state it was left in
        self._api.get_modifiers()          # calibration, needed to convert samples to current
        self._api.use_source_meter()
        self.calibrated = self._api.modifiers.get("Calibrated")
        self.hw = self._api.modifiers.get("HW")
        # calibration as read from the PPK2 (hub #134: compared with Nordic's app, which falls back to the
        # default for any value that is 0 or -nan; ppk2-api only does that for R)
        self.modifiers = {k: (dict(v) if isinstance(v, dict) else v) for k, v in self._api.modifiers.items()}
        log(f"[ppk2] {port} serial {self.serial}, HW {self.hw}, calibrated {self.calibrated}; output off, Source meter")

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        try:
            self.off()
        finally:
            api, self._api = self._api, None
            if api is not None:
                del api  # ppk2-api resets the PPK2 and closes the port

    def set_voltage(self, mv):
        mv = check_mv(mv)
        self._api.set_source_voltage(mv)
        self.mv = mv
        self.log(f"[ppk2] voltage {mv} mV")

    def on(self):
        if self.mv is None:
            raise RuntimeError("set the voltage first")  # order: voltage, then output
        check_mv(self.mv)
        self._api.toggle_DUT_power("ON")
        self.is_on = True
        self.log(f"[ppk2] output ON at {self.mv} mV")

    def off(self):
        if self._api is not None:
            self._api.toggle_DUT_power("OFF")
            if self.is_on:
                self.log("[ppk2] output off")
            self.is_on = False

    def power_cycle(self, off_s: float = 2.0):
        """Off for off_s, then on again: the board reboots and leaves debug mode."""
        self.off()
        time.sleep(off_s)
        self.on()

    # ---- measuring ----

    def stream(self, seconds: float, sink, stop: Optional[threading.Event] = None):
        """Measure for `seconds`, handing every chunk of raw bytes to sink(bytes). Returns the
        measured wall time."""
        api = self._api
        api.start_measuring()
        t0 = time.monotonic()
        try:
            while time.monotonic() - t0 < seconds and not (stop and stop.is_set()):
                chunk = api.ser.read(api.ser.in_waiting or 4096)
                if chunk:
                    sink(chunk)
        finally:
            api.stop_measuring()
            t1 = time.monotonic()
            time.sleep(0.05)
            api.ser.read(api.ser.in_waiting)  # drop what came after the stop
        return t1 - t0

    def converter(self):
        """A fresh sample converter (ppk2-api's own conversion, incl. its range-switch filter)."""
        return Converter(self._api)


class Converter:
    """Raw PPK2 words -> µA with ppk2-api's get_samples (keeps its state across chunks) and checks
    the 6-bit sample counter for lost samples."""

    def __init__(self, api):
        self.api = api
        api.rolling_avg = api.rolling_avg4 = api.prev_range = None
        api.consecutive_range_samples = api.after_spike = 0
        api.remainder = {"sequence": b"", "len": 0}
        self._tail = b""
        self._last_counter = None
        self.counter_gaps = 0
        self.lost_samples = 0

    def feed(self, chunk: bytes) -> np.ndarray:
        data = self._tail + chunk
        n = len(data) // 4 * 4
        self._tail = data[n:]
        if not n:
            return np.zeros(0, np.float32)
        words = np.frombuffer(data[:n], "<u4")
        c = (words >> COUNTER_SHIFT) & COUNTER_MASK
        if self._last_counter is not None:
            c = np.concatenate(([self._last_counter], c))
        step = (np.diff(c.astype(np.int16)) - 1) % 64
        self.counter_gaps += int(np.count_nonzero(step))
        self.lost_samples += int(step.sum())
        self._last_counter = int(c[-1])
        samples, _ = self.api.get_samples(data[:n])
        return np.asarray(samples, np.float32)


def record(ppk: PPK2, seconds: float, out_dir: pathlib.Path, meta: dict, keep_raw=False, log=print,
           stop: Optional[threading.Event] = None) -> dict:
    """Record `seconds` of current with the output already on; write current_uA.f32 + summary.json."""
    out_dir.mkdir(parents=True, exist_ok=True)
    raw_path = out_dir / "raw.bin"
    started = datetime.datetime.now().astimezone()
    with open(raw_path, "wb") as raw:
        wall = ppk.stream(seconds, raw.write, stop)
    conv = ppk.converter()
    total, n, lo, hi = 0.0, 0, float("inf"), float("-inf")
    per_s, acc, acc_n = [], 0.0, 0
    with open(raw_path, "rb") as raw, open(out_dir / "current_uA.f32", "wb") as cur:
        while True:
            chunk = raw.read(4 * SAMPLE_RATE)
            if not chunk:
                break
            s = conv.feed(chunk)
            if not s.size:
                continue
            s.tofile(cur)
            total += float(s.sum(dtype=np.float64))
            n += s.size
            lo, hi = min(lo, float(s.min())), max(hi, float(s.max()))
            # mean per second (by sample count)
            i = 0
            while i < s.size:
                take = min(SAMPLE_RATE - acc_n, s.size - i)
                acc += float(s[i:i + take].sum(dtype=np.float64))
                acc_n += take
                i += take
                if acc_n == SAMPLE_RATE:
                    per_s.append(round(acc / acc_n, 2))
                    acc, acc_n = 0.0, 0
    if not keep_raw:
        raw_path.unlink()
    summary = {
        **meta,
        "voltage_mV": ppk.mv,
        "seconds": seconds,
        "wall_seconds": round(wall, 3),
        "start": started.isoformat(timespec="seconds"),
        "ppk2": {"serial": ppk.serial, "port": ppk.port, "hw": ppk.hw, "calibrated": ppk.calibrated,
                 "library": f"ppk2-api @ {LIB_COMMIT[:7]}", "modifiers": ppk.modifiers},
        "samples": {"got": n, "expected": int(round(wall * SAMPLE_RATE)), "counter_gaps": conv.counter_gaps,
                    "lost_by_counter": conv.lost_samples},
        "mean_uA": round(total / n, 3) if n else None,
        "min_uA": round(lo, 3) if n else None,
        "max_uA": round(hi, 3) if n else None,
        "mean_mW": round(total / n * ppk.mv / 1e6, 4) if n else None,
        "mean_per_second_uA": per_s,
        "files": {"current": "current_uA.f32 (float32 µA, 100 kHz)", "raw": "raw.bin" if keep_raw else None},
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=1, ensure_ascii=False), "utf-8")
    log(f"[ppk2] {n} samples ({summary['samples']['expected']} expected, {conv.counter_gaps} counter gaps), "
        f"mean {summary['mean_uA']} µA = {summary['mean_mW']} mW -> {out_dir}")
    return summary


def hold(ppk: PPK2, seconds: float, log=print):
    """Keep the output on for `seconds`, printing the mean current of every second."""
    conv = ppk.converter()
    state = {"acc": 0.0, "n": 0, "t": time.monotonic()}

    def sink(chunk):
        s = conv.feed(chunk)
        state["acc"] += float(s.sum(dtype=np.float64))
        state["n"] += s.size
        if time.monotonic() - state["t"] >= 1.0:
            mean = state["acc"] / state["n"] if state["n"] else float("nan")
            log(f"[ppk2] {ppk.mv} mV  mean {mean:10.2f} µA  ({state['n']} samples)")
            state.update(acc=0.0, n=0, t=time.monotonic())

    ppk.stream(seconds, sink)


SERVE_PORT = 47913  # localhost only


def serve(ppk: PPK2, log_path: pathlib.Path, log=print):
    """Keep the output on and serve requests from other processes on 127.0.0.1:SERVE_PORT, one JSON
    line each (hub #134: a V3 board on BT1 only starts with its power key S1, so the output must stay
    on across runs; opening / closing the PPK2 in each run would switch the board off).
      {"cmd": "status"}                         -> {"ok", "mv", "on", "last_uA", "t"}
      {"cmd": "record", "seconds", "out", "meta", "keep_raw"} -> the record() summary
      {"cmd": "cycle", "off_s"}                 -> output off off_s, on (the board will need S1)
      {"cmd": "off"}                            -> output off, the server exits
    Between requests the mean current of every second goes to log_path."""
    import queue
    import socketserver
    reqs = queue.Queue()
    state = {"last_uA": None, "t": None, "stop": False}

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            try:
                req = json.loads(self.rfile.readline().decode("utf-8"))
            except ValueError:
                self.wfile.write(b'{"ok": false, "error": "bad json"}\n')
                return
            reply = queue.Queue()
            reqs.put((req, reply))
            self.wfile.write((json.dumps(reply.get(), default=str) + "\n").encode("utf-8"))

    class Server(socketserver.ThreadingTCPServer):
        allow_reuse_address = True
        daemon_threads = True

    srv = Server(("127.0.0.1", SERVE_PORT), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    logf = open(log_path, "a")

    def to_log(line):
        state["t"] = datetime.datetime.now().isoformat(timespec="seconds")
        try:
            state["last_uA"] = float(line.split("mean")[1].split("µA")[0])
        except (IndexError, ValueError):
            pass
        logf.write(f"{state['t']} {line}\n")
        logf.flush()

    log(f"[ppk2] serving on 127.0.0.1:{SERVE_PORT}, output ON at {ppk.mv} mV; per-second log {log_path}")
    try:
        while not state["stop"]:
            try:
                req, reply = reqs.get_nowait()
            except queue.Empty:
                hold(ppk, 1.0, log=to_log)
                continue
            cmd = req.get("cmd")
            try:
                if cmd == "status":
                    reply.put({"ok": True, "mv": ppk.mv, "on": True, "last_uA": state["last_uA"], "t": state["t"]})
                elif cmd == "record":
                    summ = record(ppk, float(req["seconds"]), pathlib.Path(req["out"]), req.get("meta", {}),
                                  bool(req.get("keep_raw")), log=to_log)
                    reply.put({"ok": True, "summary": summ})
                elif cmd == "cycle":
                    ppk.power_cycle(float(req.get("off_s", 2.0)))
                    reply.put({"ok": True})
                elif cmd == "off":
                    state["stop"] = True
                    reply.put({"ok": True})
                else:
                    reply.put({"ok": False, "error": f"unknown command {cmd}"})
            except Exception as e:  # keep serving; the output stays as it is
                reply.put({"ok": False, "error": repr(e)})
    finally:
        srv.shutdown()
        logf.close()


def serve_request(req: dict, timeout: float = 900.0) -> dict:
    """One request to a running `ppk2.py serve` (raises OSError if none is running)."""
    import socket
    with socket.create_connection(("127.0.0.1", SERVE_PORT), timeout=timeout) as sock:
        sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
        data = b""
        while not data.endswith(b"\n"):
            chunk = sock.recv(65536)
            if not chunk:
                break
            data += chunk
    return json.loads(data.decode("utf-8"))


def out_dir_for(label: str, base: Optional[str]) -> pathlib.Path:
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    safe = "".join(ch if ch.isalnum() or ch in "-_." else "_" for ch in label) or "run"
    return pathlib.Path(base or HERE / "logs" / "ppk2") / f"{stamp}_{safe}"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["list", "on", "off", "cycle", "record", "serve"])
    ap.add_argument("--port", help="PPK2 serial port (default: the only PPK2)")
    ap.add_argument("--mv", type=int, default=DEFAULT_MV, help=f"output voltage in mV, at most {MAX_MV}")
    ap.add_argument("--seconds", type=float, default=10.0, help="on / cycle: hold time; record: length")
    ap.add_argument("--off-s", type=float, default=2.0, help="cycle: off time")
    ap.add_argument("--label", default="run", help="record: short name (M1, M2 ...), used in the folder name")
    ap.add_argument("--setting", default="", help="record: what the board is doing")
    ap.add_argument("--fw-commit", help="record: firmware commit on the board (default: repo HEAD, marked as such)")
    ap.add_argument("--out", help="record: base folder (default host/logs/ppk2)")
    ap.add_argument("--keep-raw", action="store_true", help="record: also keep raw.bin")
    a = ap.parse_args()

    if a.command == "list":
        found = find_ppk2()
        for port, sn in found:
            print(f"{sn}  {port}")
        if not found:
            print("no PPK2 found")
        return 0 if found else 1
    if a.command != "off":
        try:
            check_mv(a.mv)  # before the PPK2 is opened
        except VoltageRefused as e:
            print(f"REFUSED {e}")
            return 2
    try:
        ppk = PPK2(a.port)
    except (RuntimeError, OSError, ValueError) as e:
        print(f"FAIL {e}")
        return 4
    with ppk:
        if a.command == "off":
            return 0
        ppk.set_voltage(a.mv)
        try:
            if a.command == "on":
                ppk.on()
                hold(ppk, a.seconds)
            elif a.command == "cycle":
                ppk.on()
                time.sleep(0.5)
                ppk.log(f"[ppk2] power cycle: off {a.off_s} s")
                ppk.power_cycle(a.off_s)
                hold(ppk, a.seconds)
            elif a.command == "serve":
                ppk.on()
                serve(ppk, pathlib.Path(a.out or HERE / "logs" / "ppk2") / "serve.log")
            elif a.command == "record":
                ppk.on()
                meta = {"label": a.label, "setting": a.setting, "fw_commit": a.fw_commit or fw_commit()}
                record(ppk, a.seconds, out_dir_for(a.label, a.out), meta, a.keep_raw)
        except KeyboardInterrupt:
            ppk.log("[ppk2] interrupted")
    return 0


if __name__ == "__main__":
    sys.exit(main())
