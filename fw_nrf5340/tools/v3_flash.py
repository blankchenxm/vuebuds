#!/usr/bin/env python3
"""Flash one V3 board (balsamic3) with a prebuilt application-core image, no prompts (hub #104).

  python3 v3_flash.py --serial 53001962 --image "$FW/V3L_VGA.hex"
  # FW = ~/Documents/Research Projects/proactive-agent/backups/vuebuds-fw/v3 (or v3-<commit>), hub #257

For the sw-mac settings page: camera.flash.command =
  python3 "$FW/v3_flash.py" --serial {serial} --image {image}

- Only the two V3 J-Links are accepted (53001962, 53001982). Anything else (the bridge, a DK) is
  refused before anything is touched. Which board a J-Link is plugged into is read from the chip
  (Bluetooth address in the network-core FICR, read only) and checked against KNOWN_BOARDS: the image
  must be for that side (V3L / V3R), an unknown board is refused, and --expect desk|xm3 also checks
  which pair it is (hub #195, 12-06: the probes get moved between the desk and the earbud boards).
- The image must be for that board: the manifest.json next to it (written by v3_images.py) names
  the board of each file; an image of the other side is refused.
- Programs the application core only (the four images share the same network core), erasing just
  the ranges the image covers, reads back to verify, then resets. If the network core is empty or
  holds another program than net_ipc_radio.hex (first 16 bytes compared; hub #119: new boards came
  with a factory program), it is programmed first. The ring is in PSRAM and is lost
  on any reset anyway.
- If the network core is locked or not running (a new chip, or after a full erase elsewhere) or the
  application core is protected, it stops and says so (exit 3). Only with --allow-recover does it
  recover the chip (full erase of both cores, UICR included), program the network core
  (net_ipc_radio.hex next to the image) and then the application core (about +30 s). Until 12-06 it
  recovered on its own (Xiaomeng agreed for the two desk boards on 2026-11-22, hub #83); hub 12-06:
  never on its own, a failed read (a J-Link held by another program) looked like a locked core.
- A J-Link that another program holds (RTT viewer / logger, "maximum number of connections") is
  reported as such (exit 4), nothing is touched.
- Two boards can be flashed at the same time (one process per serial number).

Exit codes: 0 flashed + verified + reset; 2 refused (serial / image / board mismatch); 3
programming failed; 4 J-Link not on USB, or no target voltage (board off / FPC not plugged in). The last line is "OK ..." or "FAIL ..." with the reason.
Standard library only; it runs from the folder the images are in (no repo needed).
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time

BOARDS = {"53001962": "V3L", "53001982": "V3R"}  # the two V3 J-Links (which board each is plugged into can change)
# Which board a J-Link is plugged into is read from the chip, not assumed from the J-Link (hub #195,
# 12-06: the two probes were swapped between the desk boards and the XM3 earbud boards). Bluetooth
# identity address = network-core FICR DEVICEADDR (what the firmware logs as "[ble] address -> ...").
KNOWN_BOARDS = {
    "DD:C9:F2:D9:59:42": ("V3L", "desk"),
    "EC:43:66:7E:29:1E": ("V3R", "desk"),
    "E0:A5:65:DB:66:DF": ("V3L", "xm3"),  # left earbud, on the XM3 battery
    "EE:B8:92:D7:D1:92": ("V3R", "xm3"),  # right earbud, on the XM3 battery
}
NET_IMAGE = "net_ipc_radio.hex"


def say(msg):
    print(f"[v3_flash] {msg}", flush=True)


def fail(code, msg):
    print(f"FAIL {msg}", flush=True)
    sys.exit(code)


def nrfutil():
    exe = shutil.which("nrfutil") or str(pathlib.Path.home() / ".local" / "bin" / "nrfutil")
    if not os.path.exists(exe):
        fail(3, "nrfutil not found (PATH or ~/.local/bin)")
    return exe


def run(args, timeout=180):
    try:
        r = subprocess.run([nrfutil(), "device", *args], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return 1, "timed out"
    return r.returncode, (r.stdout + r.stderr).strip()


def image_board(image):
    """Board of an image: manifest.json next to it (by sha256), else the file name (V3L_... / V3R_...)."""
    manifest = image.parent / "manifest.json"
    if manifest.exists():
        digest = hashlib.sha256(image.read_bytes()).hexdigest()
        for entry in json.loads(manifest.read_text("utf-8")).get("images", []):
            if entry.get("sha256") == digest:
                return entry.get("board"), entry
    name = image.name.upper()
    for board in BOARDS.values():
        if name.startswith(board + "_"):
            return board, None
    return None, None


def board_address(serial):
    """The board's Bluetooth identity address from its network-core FICR (read only, no halt): (addr, error)."""
    code, out = run(["read", "--serial-number", serial, "--core", "Network", "--address", "0x01FF02A4",
                     "--bytes", "8"], timeout=60)
    m = re.search(r"0x01FF02A4:\s*([0-9A-Fa-f]{8})\s+([0-9A-Fa-f]{8})", out)
    if code or not m:
        return None, out[-300:]
    lo, hi = int(m.group(1), 16), int(m.group(2), 16)
    value = ((hi & 0xFFFF) | 0xC000) << 32 | lo  # random static: the two top bits set
    return ":".join(f"{(value >> (8 * i)) & 0xFF:02X}" for i in range(5, -1, -1)), None


def hex_bytes(path, address, n):
    """n bytes of an Intel HEX file at address (0xFF where the file has none)."""
    out, base = bytearray(b"\xff" * n), 0
    for line in pathlib.Path(path).read_text().split():
        count, addr, kind = int(line[1:3], 16), int(line[3:7], 16), int(line[7:9], 16)
        if kind == 4:
            base = int(line[9:13], 16) << 16
        elif kind == 0:
            data = bytes.fromhex(line[9:9 + 2 * count])
            for i, b in enumerate(data):
                if 0 <= base + addr + i - address < n:
                    out[base + addr + i - address] = b
    return bytes(out)


def program(serial, image, core):
    return run(["program", "--serial-number", serial, "--firmware", str(image), "--core", core, "--family", "nrf53",
                "--options", "chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,verify=VERIFY_READ"])


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--serial", required=True, help="J-Link serial number: 53001962 or 53001982 (the board it is "
                                                    "plugged into is read from the chip)")
    ap.add_argument("--expect", choices=["desk", "xm3"],
                    help="also refuse unless the board is a desk board / an XM3 earbud board")
    ap.add_argument("--image", required=True, help="application-core .hex (V3L_VGA.hex ...)")
    ap.add_argument("--allow-recover", action="store_true",
                    help="if the cores are locked / protected: full erase (recover), then network + application core")
    a = ap.parse_args()

    serial = a.serial.strip().lstrip("0")
    if serial not in BOARDS:
        fail(2, f"serial {a.serial} is not a V3 board (only {', '.join(f'{s} {b}' for s, b in BOARDS.items())})")
    image = pathlib.Path(os.path.expanduser(a.image)).resolve()
    if not image.is_file():
        fail(2, f"no image {image}")
    board, entry = image_board(image)
    if board is None:
        fail(2, f"{image.name}: unknown board (not in manifest.json, name not V3L_ / V3R_)")
    if entry:
        say(f"{image.name}: {entry.get('board')} {entry.get('mode')}, commit {entry.get('commit')}")

    t0 = time.monotonic()
    code, out = run(["list"], timeout=30)  # this nrfutil's "device list" has no --serial-number
    if code or serial not in out:
        fail(4, f"J-Link {serial} not found on USB")

    # A network core that is locked or not running (new chip, or after a full erase elsewhere) needs the
    # full path: with only the application core flashed, the board would boot without its BLE radio.
    code, out = run(["protection-get", "--serial-number", serial, "--core", "Network"], timeout=60)
    if code and "LOW_VOLTAGE" in out:
        fail(4, f"J-Link {serial} sees no target voltage (LOW_VOLTAGE): board not powered or debug FPC not plugged in")
    if code and ("maximum number of connections" in out or "Cannot connect to the probe" in out):
        fail(4, f"J-Link {serial} is held by another program (RTT viewer / logger, JLinkExe ...): close it and "
                f"try again. Nothing was changed. ({out.splitlines()[-1].strip() if out else ''})")
    net_ok = code == 0 and "access is enabled" in out

    # Which board is this? (read only) The image must be for it; unknown boards are refused.
    addr, err = board_address(serial)
    if addr is None:
        fail(3, f"could not read the board's Bluetooth address over J-Link {serial} (FICR); nothing was changed. "
                f"nrfutil said: {err}")
    known = KNOWN_BOARDS.get(addr)
    if known is None:
        fail(2, f"J-Link {serial} is plugged into an unknown board ({addr}); nothing was changed")
    if known[0] != board:
        fail(2, f"J-Link {serial} is plugged into {known[0]} ({known[1]}, {addr}), but {image.name} is for {board}; "
                "nothing was changed")
    if a.expect and known[1] != a.expect:
        fail(2, f"J-Link {serial} is plugged into the {known[1]} board {known[0]} ({addr}), not a {a.expect} board; "
                "nothing was changed")
    say(f"J-Link {serial} -> {known[0]} ({known[1]} board, {addr})")
    if net_ok:
        # Empty, or another program than our net_ipc_radio.hex (hub #119: new boards came with a
        # factory program on both cores): program the network core first. Compared: its first 16 bytes
        # (vector table).
        code, out = run(["read", "--serial-number", serial, "--core", "Network", "--address", "0x01000000",
                         "--bytes", "16"], timeout=60)
        words = re.findall(r"0x01000000:\s*((?:[0-9A-Fa-f]{8}\s*){4})", out)
        have = bytes.fromhex("".join(w[6:8] + w[4:6] + w[2:4] + w[0:2] for w in words[0].split())) if words else b""
        net_image = image.parent / NET_IMAGE
        want = hex_bytes(net_image, 0x01000000, 16) if net_image.is_file() else None
        if code == 0 and have and (have == b"\xff" * 16 or (want is not None and have != want)):
            say("network core is empty or runs another program: programming it first")
            code, out = program(serial, net_image, "network")
            if code:
                fail(3, f"network core failed: {out[-400:]}")
    if net_ok:
        say(f"programming the application core of {known[0]} ({known[1]} board, J-Link {serial})")
        code, out = program(serial, image, "application")
    if not net_ok or (code and "protect" in out.lower()):
        if not a.allow_recover:
            fail(3, "network core locked / not running, or access port protected; not recovering (full erase "
                    f"of both cores, UICR included) without --allow-recover. nrfutil said: {out[-300:]}")
        say("network core locked / not running, or access port protected: recover (full erase of both cores), "
            "then network + application core")
        net = image.parent / NET_IMAGE
        if not net.is_file():
            fail(3, f"recover needs {net} for the network core")
        code, out = run(["recover", "--serial-number", serial])
        if code:
            fail(3, f"recover failed: {out[-400:]}")
        code, out = program(serial, net, "network")
        if code:
            fail(3, f"network core failed after recover: {out[-400:]}")
        code, out = program(serial, image, "application")
    if code and "LOW_VOLTAGE" in out:
        fail(4, f"J-Link {serial} sees no target voltage (LOW_VOLTAGE): board not powered or debug FPC not plugged in")
    if code:
        fail(3, f"programming failed: {out[-400:]}")
    code, out = run(["reset", "--serial-number", serial], timeout=30)
    if code:
        fail(3, f"programmed and verified, but the reset failed: {out[-400:]}")
    print(f"OK {serial} {known[0]} {image.name} {time.monotonic() - t0:.1f} s ({known[1]} board, {addr})", flush=True)


if __name__ == "__main__":
    main()
