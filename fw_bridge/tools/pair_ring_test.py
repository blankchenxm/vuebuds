"""hub #307 E4 + E5: two boards through the bridge, ring on the bridge's clock (0xB8 2 <P>) for --seconds.

Every --fetch-every s both boards are asked at once (one 'W' to both) for the frame nearest "bridge now - 2 s";
per board: fetch time, bytes, and the frame's capture time (R_FRAME, bridge time). Left - right capture time of
each pair = how far apart "the same grid point" was taken (V3, plan E: wake -> FVLD differences only). At the
end R_STATUS (frames, skipped) and the boards' frame counters over J-Link (taken / bad, cameraFramesBad).
Needs fw_bridge with 0xBE (INTERFACES D3) for Alif boards; the V3 works through plan E.

    host/.venv/bin/python fw_bridge/tools/pair_ring_test.py --boards alif-left alif-right [--seconds 300]
"""
import argparse
import datetime
import json
import os
import pathlib
import statistics as st
import sys
import threading
import time

HOST = pathlib.Path(__file__).resolve().parents[2] / "host"
sys.path.insert(0, str(HOST))
sys.path.insert(0, str(HOST.parent / "fw_alif" / "tools"))
import bridge  # noqa: E402
import protocol as P  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--boards", nargs=2, default=["alif-left", "alif-right"], choices=sorted(P.BOARDS))
    ap.add_argument("--port", default=bridge.NCM_PORT)
    ap.add_argument("--period", type=int, default=500)
    ap.add_argument("--seconds", type=float, default=300)
    ap.add_argument("--fetch-every", type=float, default=10)
    ap.add_argument("--settle", type=float, default=35, help="s for the boards' 0xBE fit before the ring starts")
    ap.add_argument("--elfs", nargs=2, default=[os.path.expanduser("~/alif/build/fw_alif_v3Ld3/zephyr/zephyr.elf"),
                                               os.path.expanduser("~/alif/build/fw_alif_v3Rd3/zephyr/zephyr.elf")])
    a = ap.parse_args()
    lock = threading.Lock()
    state = [{"replies": [], "frames": []} for _ in range(2)]

    def make(i):
        def on_frame(f):
            with lock:
                state[i]["frames"].append((time.monotonic(), f))

        def on_reply(r):
            with lock:
                state[i]["replies"].append(r)
        return P.FrameAssembler(on_frame, lambda e: None, on_reply)

    asms = [make(0), make(1)]
    texts = []
    with bridge.Bridge(port=a.port, on_notify=lambda s, d: asms[s].feed(bytes(d)) if s < 2 else None,
                       on_text=lambda s, t: texts.append((time.monotonic(), s, t))) as br:
        br.configure([P.BOARDS[b]["address"] for b in a.boards])
        if not br.wait_ready([0, 1], timeout=40):
            sys.exit("boards not ready through the bridge")
        time.sleep(a.settle)

        def status(i):
            n = len(state[i]["replies"])
            br.write(1 << i, P.status_command())
            t_end = time.monotonic() + 3
            while time.monotonic() < t_end:
                with lock:
                    got = [r for r in state[i]["replies"][n:] if r.kind == P.R_STATUS]
                if got:
                    return got[-1].fields
                time.sleep(0.05)
            return None

        st0 = [status(0), status(1)]
        br.write(3, P.ring_command(a.period))
        t0 = time.monotonic()
        pairs = []
        while time.monotonic() - t0 < a.seconds:
            time.sleep(a.fetch_every)
            c = br.bridge_clock(samples=8)
            if not c:
                continue
            t_want = int(time.monotonic() * 1e6 + c[0]) - 2_000_000
            n_rep = [len(state[i]["replies"]) for i in range(2)]
            n_fr = [len(state[i]["frames"]) for i in range(2)]
            m1 = time.monotonic()
            br.write(3, P.fetch_nearest_command(t_want))
            t_end = m1 + 25
            done = [None, None]
            while time.monotonic() < t_end and None in done:
                for i in range(2):
                    with lock:
                        if done[i] is None and len(state[i]["frames"]) > n_fr[i]:
                            done[i] = state[i]["frames"][n_fr[i]]
                        none = [r for r in state[i]["replies"][n_rep[i]:] if r.kind == P.R_NONE]
                    if done[i] is None and none:
                        done[i] = ("none", none[0].fields)
                time.sleep(0.02)
            row = {"t_want": t_want}
            for i, b in enumerate(a.boards):
                with lock:
                    fr = [r for r in state[i]["replies"][n_rep[i]:] if r.kind == P.R_FRAME]
                d = done[i]
                if d and d[0] != "none" and fr:
                    row[b] = {"capture_us": fr[0].fields["capture_us"], "seq": fr[0].fields["seq"],
                              "bytes": len(d[1].data), "fetch_s": round(d[0] - m1, 3)}
                else:
                    row[b] = {"missing": str(d[1]) if d else "timeout"}
            pairs.append(row)
            print(json.dumps(row), flush=True)
        st1 = [status(0), status(1)]
        br.write(3, P.ring_command(0))
        time.sleep(0.5)
        br.configure([])
    elapsed = time.monotonic() - t0
    res = {"boards": a.boards, "period_ms": a.period, "seconds": round(elapsed, 1),
           "expected_about": int(elapsed * 1000 / a.period)}
    ok = [p for p in pairs if all("capture_us" in p[b] for b in a.boards)]
    diffs = [(p[a.boards[0]]["capture_us"] - p[a.boards[1]]["capture_us"]) / 1000 for p in ok]
    res["pairs"] = {"asked": len(pairs), "both": len(ok),
                    "left_minus_right_ms": [round(x, 3) for x in diffs],
                    "abs_max_ms": round(max(map(abs, diffs)), 3) if diffs else None}
    for i, b in enumerate(a.boards):
        f = [p[b] for p in pairs if "capture_us" in p[b]]
        res[b] = {"status_start": {k: (st0[i] or {}).get(k) for k in ("synced", "frames", "skipped", "state")},
                  "status_end": {k: (st1[i] or {}).get(k) for k in ("synced", "newest_seq", "frames", "skipped",
                                                                    "overwritten", "state")},
                  "fetch_s_median": round(st.median([x["fetch_s"] for x in f]), 2) if f else None,
                  "kb_per_s_median": round(st.median([x["bytes"] / 1024 / x["fetch_s"] for x in f]), 1) if f else None,
                  "bytes_median": int(st.median([x["bytes"] for x in f])) if f else None}
        try:
            from v3flow_b4 import counters
            res[b]["board_counters"] = counters(P.BOARDS[b]["snr"], a.elfs[i])
        except Exception as e:  # noqa: BLE001
            res[b]["board_counters"] = f"not read: {e}"
    res["bridge_disconnects"] = [t for _, _, t in texts if t.startswith("disconnected")]
    print(json.dumps(res))
    out = HOST / "logs" / "bridge" / f"{datetime.datetime.now():%Y%m%d-%H%M%S}-pair_ring.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps({"result": res, "pairs": pairs}, indent=1))
    print("saved", out)


if __name__ == "__main__":
    main()
