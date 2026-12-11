"""Speed and round trips to the fw_usbnet board (hub #268): the DK as a USB network adapter.

  python3 usbnet_speed.py [--host 192.168.7.1] [--mb 4] [--echo 200]

Standard library only. Upload = TCP sink (port 9), download = TCP source (port 19), round trips =
TCP echo (port 7, 64-byte messages). Prints KB/s and round-trip percentiles.
"""
import argparse
import socket
import statistics
import time


def upload(host, nbytes):
    s = socket.create_connection((host, 9), timeout=10)
    block, sent, t0 = b"x" * 4096, 0, time.monotonic()
    while sent < nbytes:
        s.sendall(block)
        sent += len(block)
    s.shutdown(socket.SHUT_WR)
    s.recv(1)  # wait for the board to close: all data has arrived
    s.close()
    return sent / 1024 / (time.monotonic() - t0)


def download(host, nbytes):
    s = socket.create_connection((host, 19), timeout=10)
    got, t0 = 0, time.monotonic()
    while got < nbytes:
        b = s.recv(65536)
        if not b:
            break
        got += len(b)
    dt = time.monotonic() - t0
    s.close()
    return got / 1024 / dt


def echo(host, count):
    s = socket.create_connection((host, 7), timeout=5)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    msg, rtt = b"r" * 64, []
    for _ in range(count):
        t0 = time.monotonic()
        s.sendall(msg)
        got = b""
        while len(got) < len(msg):
            got += s.recv(64 - len(got))
        rtt.append((time.monotonic() - t0) * 1000)
    s.close()
    q = statistics.quantiles(rtt, n=100)
    return {"median_ms": round(statistics.median(rtt), 2), "p90_ms": round(q[89], 2),
            "max_ms": round(max(rtt), 2)}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default="192.168.7.1")
    ap.add_argument("--mb", type=float, default=4.0)
    ap.add_argument("--echo", type=int, default=200)
    a = ap.parse_args()
    n = int(a.mb * 1024 * 1024)
    print(f"upload   {upload(a.host, n):8.1f} KB/s ({a.mb} MB to port 9)")
    print(f"download {download(a.host, n):8.1f} KB/s ({a.mb} MB from port 19)")
    print(f"echo     {echo(a.host, a.echo)} ({a.echo} x 64 B on port 7)")


if __name__ == "__main__":
    main()
