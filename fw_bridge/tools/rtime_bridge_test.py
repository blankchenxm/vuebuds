"""hub #307 D2 fallback: the board's time (0xBB -> R_TIME, INTERFACES C2 / D2 method A) asked through the bridge,
for boards whose controller cannot give connection event times (the Alif ROM controller: no anchor report, the
audio-sync vendor commands answer "unknown command", fw_alif 0xE6).

Once a second: 8 x 0xBB through the bridge and 8 x 'Q' (bridge time), the shortest round trip of each kept.
board - PC and bridge - PC offsets are fitted with straight lines; the residuals say how well the board's clock
can be put on the bridge's (or the PC's) clock this way. Plan E on the V3 (hub #39): board vs bridge sd 3-5 us.

    host/.venv/bin/python fw_bridge/tools/rtime_bridge_test.py --board alif-left [--seconds 300]
"""
import argparse
import datetime
import json
import pathlib
import random
import statistics as st
import sys
import threading
import time

HOST = pathlib.Path(__file__).resolve().parents[2] / "host"
sys.path.insert(0, str(HOST))
import bridge  # noqa: E402
import protocol as P  # noqa: E402


def fit(t, y):
    mt, my = st.mean(t), st.mean(y)
    b = sum((x - mt) * (v - my) for x, v in zip(t, y)) / sum((x - mt) ** 2 for x in t)
    r = [v - (my + b * (x - mt)) for x, v in zip(t, y)]
    return b, r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="alif-left", choices=sorted(P.BOARDS))
    ap.add_argument("--port", default=bridge.NCM_PORT)
    ap.add_argument("--seconds", type=float, default=300)
    ap.add_argument("--samples", type=int, default=8)
    a = ap.parse_args()
    replies, cond = {}, threading.Condition()

    def on_reply(r):
        if r.kind == P.R_TIME:
            with cond:
                replies[r.fields["token"]] = (time.monotonic(), r.fields)
                cond.notify_all()

    asm = P.FrameAssembler(lambda f: None, lambda e: None, on_reply)
    rows, misses = [], 0
    with bridge.Bridge(port=a.port, on_notify=lambda s, d: asm.feed(bytes(d)) if s == 0 else None,
                       on_text=lambda s, t: None) as br:
        br.configure([P.BOARDS[a.board]["address"]])
        if not br.wait_ready([0], timeout=30):
            sys.exit("board not ready through the bridge")
        time.sleep(2)
        t0 = time.monotonic()
        while time.monotonic() - t0 < a.seconds:
            best = None
            for _ in range(a.samples):
                tok = random.getrandbits(32)
                m1 = time.monotonic()
                br.write(1, P.time_command(tok))
                with cond:
                    cond.wait_for(lambda: tok in replies, timeout=1.0)
                got = replies.pop(tok, None)
                if got:
                    m2, f = got
                    if best is None or m2 - m1 < best[1]:
                        best = (f["rx_us"] - (m1 + m2) / 2 * 1e6, m2 - m1, (m1 + m2) / 2)
            c = br.bridge_clock(samples=a.samples)
            if best and c:
                rows.append({"at": best[2] - t0, "board_pc_us": best[0], "rtt_ms": best[1] * 1000,
                             "bridge_pc_us": c[0], "q_rtt_ms": c[1] / 1000})
            else:
                misses += 1
            time.sleep(max(0.0, 1.0 - (time.monotonic() - t0) % 1.0))
        br.configure([])
    t = [r["at"] for r in rows]
    b_pc, r_pc = fit(t, [r["board_pc_us"] for r in rows])
    b_br, r_br = fit(t, [r["board_pc_us"] - r["bridge_pc_us"] for r in rows])
    rtt = sorted(r["rtt_ms"] for r in rows)
    res = {"board": a.board, "samples": len(rows), "misses": misses,
           "board_vs_pc": {"drift_ppm": round(b_pc, 2), "sd_us": round(st.pstdev(r_pc)), "max_us": round(max(map(abs, r_pc)))},
           "board_vs_bridge": {"drift_ppm": round(b_br, 2), "sd_us": round(st.pstdev(r_br)),
                               "max_us": round(max(map(abs, r_br)))},
           "rtime_rtt_ms": {"min": round(rtt[0], 2), "median": round(rtt[len(rtt) // 2], 2),
                            "p95": round(rtt[int(0.95 * (len(rtt) - 1))], 2), "max": round(rtt[-1], 2)}}
    print(json.dumps(res))
    out = HOST / "logs" / "bridge" / f"{datetime.datetime.now():%Y%m%d-%H%M%S}-rtime_bridge.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps({"result": res, "rows": rows}))
    print("saved", out)


if __name__ == "__main__":
    main()
