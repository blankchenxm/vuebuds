"""Direct BLE links to both V3 boards kept up in a background thread, for power_run.py (hub #134).

power_run.py records the PPK2 in the main thread (blocking), so the BLE links (bleak, asyncio) run in
their own event loop thread; the calls here block until the board answered. Uses direct_test.Link
(hub #119 / #124 firmware: 0xB8 3, 0xBB, 0xBC; a disconnect does not reboot the board).
"""
import asyncio
import threading
import time

import protocol
from direct_test import Link

P = protocol


class DirectSession:
    def __init__(self, names, measured, log=print):
        self.names = list(names)
        self.measured = measured
        self.log = log
        self.links = {}
        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(target=self.loop.run_forever, daemon=True)
        self.thread.start()
        self._fetch_task = None
        self._fetches = []

    def _run(self, coro, timeout=60.0):
        return asyncio.run_coroutine_threadsafe(coro, self.loop).result(timeout)

    # ---- connection ----

    def connect(self, timeout=40.0, after=0.0) -> bool:
        """Release the bridge (it would hold a board's only connection), then connect to every board,
        retrying until timeout (a board that just powered up advertises after ~0.5 s)."""
        try:
            import bridge
            bridge.release()
        except Exception:
            pass
        t_end = time.monotonic() + timeout

        async def one(name):
            while time.monotonic() < t_end:
                l = Link(name)
                try:
                    await l.connect()
                    return l
                except Exception as e:
                    self.log(f"   {name}: not yet ({str(e)[:60]}), retrying")
                    await asyncio.sleep(1.0)
            return None

        async def all_():
            return await asyncio.gather(*(one(n) for n in self.names))

        got = self._run(all_(), timeout + 30)
        for n, l in zip(self.names, got):
            if l:
                self.links[n] = l
        if len(self.links) == len(self.names):
            time.sleep(2.5)  # the PSRAM check: R_STATUS waits for it within ~2.5 s of boot
            return True
        return False

    def close(self, stop_ring=False):
        async def c():
            for l in self.links.values():
                if stop_ring:
                    try:
                        await l.write(P.ring_command(0))
                    except Exception:
                        pass
                await l.close(reboot=False)
        try:
            self._run(c(), 30)
        except Exception:
            pass
        self.loop.call_soon_threadsafe(self.loop.stop)

    # ---- commands ----

    def send(self, names, data: bytes):
        async def s():
            for n in names:
                await self.links[n].write(data)
        self._run(s(), 10)

    def status(self, name):
        async def s():
            _, r = await self.links[name].status(8.0)
            return r.fields if r else None
        return self._run(s(), 15)

    def frames_received(self, name) -> int:
        return len(self.links[name].frames)

    def fetch_newest(self, name):
        """The newest frame in the ring (0xB9, then 0xBA 3 by its number); a Frame or None."""
        async def f():
            l = self.links[name]
            _, st = await l.status(8.0)
            if not st or not st.fields["newest_seq"]:
                return None
            n0 = len(l.frames)
            await l.write(P.fetch_seq_command(st.fields["newest_seq"]))
            t_end = time.monotonic() + 15
            while len(l.frames) <= n0 and time.monotonic() < t_end:
                await asyncio.sleep(0.05)
            return l.frames[n0] if len(l.frames) > n0 else None
        return self._run(f(), 30)

    def fetch_seq(self, name, seq):
        """Ring frame by number (0xBA 3); a Frame or None."""
        async def f():
            l = self.links[name]
            n0 = len(l.frames)
            await l.write(P.fetch_seq_command(seq))
            t_end = time.monotonic() + 15
            while len(l.frames) <= n0 and time.monotonic() < t_end:
                await asyncio.sleep(0.05)
            return l.frames[n0] if len(l.frames) > n0 else None
        return self._run(f(), 30)

    def frame_counts(self):
        return {n: len(l.frames) for n, l in self.links.items()}

    def frames_since(self, counts):
        """Every frame received on each link since `counts` (frame_counts()): how long it took on the air."""
        out = {}
        for n, l in self.links.items():
            out[n] = [{"frame_id": f.frame_id, "bytes": len(f.data), "packets": f.packets, "lost": f.lost_packets,
                       "transfer_s": round(f.duration_s, 3), "done": round(f.completed_at, 3)}
                      for f in l.frames[counts.get(n, 0):]]
        return out

    def link_info(self):
        return [{"board": n, "mtu": l.client.mtu_size if l.client else None,
                 "interval_ms": "chosen by this computer (not reported by macOS)"} for n, l in self.links.items()]

    # ---- M3: a pair fetch every N s while recording ----

    def start_pair_fetches(self, every_s):
        self._fetches = []
        self._fetch_task = None
        async def loop():
            while True:
                await asyncio.sleep(every_s)
                t0 = time.monotonic()
                n0 = {n: len(l.frames) for n, l in self.links.items()}
                # newest frame of each board (by number: no clock conversion needed)
                sts = {}
                for n, l in self.links.items():
                    _, st = await l.status(8.0)
                    sts[n] = st.fields if st else None
                for n, l in self.links.items():
                    if sts[n] and sts[n]["newest_seq"]:
                        await l.write(P.fetch_seq_command(sts[n]["newest_seq"]))
                t_end = time.monotonic() + 30
                while time.monotonic() < t_end and any(len(l.frames) <= n0[n] for n, l in self.links.items()):
                    await asyncio.sleep(0.05)
                ok = all(len(l.frames) > n0[n] for n, l in self.links.items())
                done = [l.frames[n0[n]].completed_at for n, l in self.links.items() if len(l.frames) > n0[n]]
                self._fetches.append({"t": round(t0, 3), "ok": ok, "s": round(max(done) - t0, 3) if ok else None})
        self._fetch_task = asyncio.run_coroutine_threadsafe(loop(), self.loop)

    def stop_pair_fetches(self):
        if self._fetch_task:
            self._fetch_task.cancel()
            time.sleep(0.5)
        return self._fetches
