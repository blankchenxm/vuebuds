"""hub #307 E5 / INTERFACES D3: how well an Alif board's clock maps onto the bridge's, from 'A' requests.

The bridge sends 0xBB <token> as its first packet of a known connection event and answers with that event's
anchor (bridge time); the board answers R_TIME with the time it received the write (its own clock). Each pair
is a sample of board clock - bridge clock + L (L: air -> controlWrite() latency, constant). Samples one or more
connection intervals late (retransmissions) are dropped; a straight line is fitted per board and its residuals
are what the board-side 0xBE fit (D3 steps 1-3) can reach at best.

    host/.venv/bin/python fw_bridge/tools/anchored_test.py --boards alif-left [alif-right] [--seconds 120]
        [--stream]   (the boards stream meanwhile: the anchored 0xBB competes with a busy link)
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
    return b, my - b * mt, [v - (my + b * (x - mt)) for x, v in zip(t, y)]


def analyse(samples, interval_us):
    """samples: (anchor_us, rx_us). Drop the ones late by >= half an interval against a running minimum."""
    t = [a / 1e6 for a, _ in samples]
    y = [r - a for a, r in samples]
    b, a0, res = fit(t, y)
    keep = [i for i, r in enumerate(res) if r < min(res) + interval_us / 2]
    if len({t[i] for i in keep}) < 3:
        return {"samples": len(samples), "kept": len(keep), "error": "too few kept"}, None
    b, a0, res = fit([t[i] for i in keep], [y[i] for i in keep])
    return {"samples": len(samples), "kept": len(keep), "drift_ppm": round(b, 2), "sd_us": round(st.pstdev(res), 1),
            "max_us": round(max(map(abs, res)), 1), "p95_us": round(sorted(map(abs, res))[int(0.95 * (len(res) - 1))], 1),
            "late": len(samples) - len(keep)}, (b, a0, keep, t, y)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--boards", nargs="+", default=["alif-left"], choices=sorted(P.BOARDS))
    ap.add_argument("--port", default=bridge.NCM_PORT)
    ap.add_argument("--seconds", type=float, default=120)
    ap.add_argument("--settle", type=float, default=10, help="s idle first (the boards' 0xBE fit needs 4 samples)")
    ap.add_argument("--per-second", type=int, default=8)
    ap.add_argument("--stream", action="store_true")
    a = ap.parse_args()
    n = len(a.boards)
    replies, cond = {}, threading.Condition()

    def make_reply(slot):
        def on_reply(r):
            if r.kind == P.R_TIME:
                with cond:
                    replies[r.fields["token"]] = (slot, r.fields)
                    cond.notify_all()
        return on_reply

    asms = [P.FrameAssembler(lambda f: None, lambda e: None, make_reply(i)) for i in range(n)]
    samples = {i: [] for i in range(n)}
    misses = {i: 0 for i in range(n)}
    with bridge.Bridge(port=a.port, on_notify=lambda s, d: asms[s].feed(bytes(d)) if s < n else None,
                       on_text=lambda s, t: None) as br:
        br.configure([P.BOARDS[b]["address"] for b in a.boards])
        if not br.wait_ready(list(range(n)), timeout=40):
            sys.exit("boards not ready through the bridge")
        # the bridge sends 0xBE only while a board is quiet (hub #307 E6), and the 'A' answers below keep it
        # busy: let the boards fit the bridge time first (R_TIME is on their own clock until then)
        time.sleep(a.settle)
        if a.stream:
            br.write((1 << n) - 1, bytes([P.CMD_STREAM_START]))
        interval_us = br.links[0].interval_ms * 1000
        t0 = time.monotonic()
        while time.monotonic() - t0 < a.seconds:
            for _ in range(a.per_second):
                for i in range(n):
                    tok = random.getrandbits(32)
                    br.anchored_time(i, tok)
                    with cond:
                        cond.wait_for(lambda: tok in replies, timeout=1.0)
                    got = replies.pop(tok, None)
                    t_end = time.monotonic() + 0.5
                    while tok not in br.anchored and time.monotonic() < t_end:
                        time.sleep(0.005)
                    ans = br.anchored.pop(tok, None)
                    if got and ans and ans[3]:
                        samples[i].append((ans[2], got[1]["rx_us"]))
                    else:
                        misses[i] += 1
            time.sleep(max(0.0, 1.0 - (time.monotonic() - t0) % 1.0))
        br.configure([])
    res = {"boards": a.boards, "stream": a.stream, "interval_ms": interval_us / 1000, "seconds": a.seconds}
    fits = {}
    for i, b in enumerate(a.boards):
        if len({x for x, _ in samples[i]}) < 3:
            res[b] = {"samples": len(samples[i]), "misses": misses[i], "error": "too few samples"}
            continue
        res[b], fits[i] = analyse(samples[i], interval_us)
        res[b]["misses"] = misses[i]
    print(json.dumps(res))
    out = HOST / "logs" / "bridge" / f"{datetime.datetime.now():%Y%m%d-%H%M%S}-anchored.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps({"result": res, "samples": {b: samples[i] for i, b in enumerate(a.boards)}}))
    print("saved", out)


if __name__ == "__main__":
    main()
