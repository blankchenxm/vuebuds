"""hub #307 D0 (the part without camera boards): PC <-> bridge time over the bridge port. Once a second,
8 'Q' queries, the shortest round trip kept (as plan E, hub #39); the offset (bridge us - PC monotonic us)
must lie on a straight line (drift) for longer than one RTC0 wrap (512 s), with no jump.

    host/.venv/bin/python fw_bridge/tools/clock_pc_test.py [--port tcp:192.168.7.1:5000] [--seconds 600]

Prints round trip (min / median / p95 / max), drift (ppm), residual sd / max, and the largest step between
neighbouring samples; result JSON in host/logs/bridge/<time>-clock_pc.json.
"""
import argparse
import datetime
import json
import pathlib
import statistics as st
import sys
import time

HOST = pathlib.Path(__file__).resolve().parents[2] / "host"
sys.path.insert(0, str(HOST))
import bridge  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=bridge.NCM_PORT)
    ap.add_argument("--seconds", type=float, default=600)
    ap.add_argument("--samples", type=int, default=8)
    a = ap.parse_args()
    pts, misses = [], 0
    with bridge.Bridge(port=a.port, on_text=lambda s, t: None, on_event=lambda s, l: None) as br:
        t0 = time.monotonic()
        while time.monotonic() - t0 < a.seconds:
            c = br.bridge_clock(samples=a.samples)
            if c:
                pts.append((time.monotonic() - t0, c[0], c[1]))
            else:
                misses += 1
            time.sleep(max(0.0, 1.0 - (time.monotonic() - t0) % 1.0))
    if len(pts) < 10:
        sys.exit(f"only {len(pts)} answers ({misses} without a bridge time)")
    t = [p[0] for p in pts]
    o = [p[1] for p in pts]
    mt, mo = st.mean(t), st.mean(o)
    b = sum((x - mt) * (y - mo) for x, y in zip(t, o)) / sum((x - mt) ** 2 for x in t)
    resid = [y - (mo + b * (x - mt)) for x, y in zip(t, o)]
    rtt = sorted(p[2] for p in pts)
    steps = [abs((o[i] - o[i - 1]) - b * (t[i] - t[i - 1])) for i in range(1, len(o))]
    res = {"samples": len(pts), "misses": misses, "seconds": round(t[-1], 1), "drift_ppm": round(b, 2),
           "resid_sd_us": round(st.pstdev(resid), 1), "resid_max_us": round(max(abs(r) for r in resid), 1),
           "max_step_us": round(max(steps), 1),
           "rtt_us": {"min": round(rtt[0]), "median": round(rtt[len(rtt) // 2]),
                      "p95": round(rtt[int(0.95 * (len(rtt) - 1))]), "max": round(rtt[-1])}}
    print(json.dumps(res))
    out = HOST / "logs" / "bridge" / f"{datetime.datetime.now():%Y%m%d-%H%M%S}-clock_pc.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps({"result": res, "port": a.port, "points": pts}))
    print("saved", out)


if __name__ == "__main__":
    main()
