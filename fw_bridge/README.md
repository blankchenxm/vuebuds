# fw_bridge: BLE-USB bridge

An nRF52840 DK (later an nRF5340 DK, same code) is the BLE central for the two camera boards
(`fw_nrf5340/`) and forwards their notifications to the PC over USB, like the VueBuds paper's
bridge (§3.3.1). The bridge, not Windows, sets the link, so both boards get the same, steady speed.

```
 left 5340 (hm0360-5340)  ── BLE link, slot 0 ──┐
                                                ├── 52840 DK bridge ── USB CDC ACM ("nRF USB" port) ── PC
 right 5340 (hm0360b-5340) ── BLE link, slot 1 ──┘
```

## Hardware

- 52840 DK, J-Link SN `1050221517` (was the HM01B0 board until 2026-10-10; `fw/` and the
  SoftDevice are erased, `fw/tools/dk.ps1 flash-sd` + `flash` bring them back).
- Two USB cables: the J-Link port (flash, RTT) and the **nRF USB** port on the side (data).
  The PC sees a COM port with Zephyr's VID `0x2FE3` (`host/bridge.py` finds it by VID).

## Build / flash (from `fw_bridge/`; macOS / Windows / Linux)

```bash
python3 tools/bridge_fw.py flash               # build + program + reset
python3 tools/bridge_fw.py rtt --seconds 20    # RTT log without a reset (links stay up)
python3 tools/bridge_fw.py flash --usb-test    # USB link test build; then python host/usb_test.py
```

NCS v3.2.1 and J-Link found as in `fw_nrf5340/` (`../tools/devtools.py`); replaces `bridge.ps1`
since 2026-11-18. Flashing goes through `west flash` (bridge.ps1 called `nrfjprog --program
merged.hex --sectorerase --verify --reset`). Sysbuild passes image options as
`-Dfw_bridge_<NAME>=...` (e.g. `-Dfw_bridge_CONFIG_...`).

## Link setup (src/central.c, prj.conf)

- Connection interval from the PC (`bridge.Bridge.configure`, default **15 ms**), the same for
  both links; the boards' own requests (fw_nrf5340 asks for 7.5–15 ms after 5 s) are refused.
- 2M PHY, data length 251, ATT MTU 498 (fw_nrf5340 also 498 since 10-11; the smaller side decides).
- Connection event: default 7.5 ms reservation, extended while the radio is free.
- Connects one board at a time, reconnects after a drop (the boards reboot on disconnect).
- PHY / data length / MTU / discovery run on the system work queue: called from the connected
  callback (BT RX thread) they deadlock (`Controller unresponsive, opcode 0x2032`).
- **Ready** (`E` event state 2) is sent once the data CCC write is done (2026-11-21, hub #68; was:
  when it was sent, ~60 ms earlier, so a board's reply to a command written right at "ready" could
  be lost).
- **Time sync** (plan E, hub INTERFACES C1 / D): the bridge's time = its controller RTC0 in µs, wraps
  counted on the bridge, from boot. Every 5 s and with each `T` it sends `0xB5 [anchor u64][counter
  u16]` to the boards; `T [mask][delay ms u16][cmd]` sends `0xB7 … [T u64]` (T = newest anchor +
  delay) and answers `T [cmd][T u64]` (slot 0xFF); `Q [token u32]` answers `Q [token][now u64][ok]`.
  Restarts at 0 when the bridge reboots. `host/bridge_clock_test.py`, `host/timesync_test.py`.

## USB protocol

See `host/bridge.py` (PC side) and `src/main.c`. Frames are `[A5 5A][type][slot][len u16][payload]`
to the PC (`N` notification, `E` link event, `S` text, `W` write result) and
`[A5 5A][cmd][len u16][payload]` from the PC (`I`, `C` configure, `W` control write to a slot mask,
`X` disconnect, `Q` time query, `T` timed write; replies `Q` / `T` with slot 0xFF). Slot numbers replace the paper's MAC prefix; the `E` event carries the address.

## Measured (2026-10-11, QVGA unless noted, 0 lost packets in every run)

| | Windows direct | bridge |
|---|---|---|
| one board, MTU 247 | 1.00–1.05 fps (75–79 KB/s) | 1.37–1.40 fps (103–105 KB/s) |
| one board, MTU 498 | 1.07–1.08 fps (81 KB/s) | **1.56 fps (117 KB/s)** |
| two boards streaming | 65 KB/s together, left 2× slower (10-08) | ~55 KB/s each, equal |
| two boards, one VGA pair (`stereo.py`) | 9.2 s, left/right 3.7 s apart (10-08) | **5.6–5.9 s, ~0.1 s apart** |

- Two boards together stay at ~110–116 KB/s in total: that is the bridge's limit (it does not
  change without USB forwarding, nor with unlimited event length).
- 30 ms (and 10 ms) intervals make two links unequal; 7.5 and 15 ms keep them equal.
- USB CDC ACM: ~212 KB/s to the PC (Zephyr sends one 64-byte transfer at a time), above what
  the radio delivers.

## nRF5340 + USB network adapter (hub #277, 2026-12-12; test build, not the default)

The same central code on an nRF5340 DK. Here the nRF5340 USB port is a CDC-NCM network adapter, not a serial port.
This is a test for the USB-stick bridge.

- Build: sysbuild with the `ipc_radio` net core, from `/opt/nordic/ncs/v3.2.1` after `source fw_nrf5340/tools/ncs_env.sh`.
  `<src>` is a space-free path to `fw_bridge/`:
  ```
  west build -p always -b nrf5340dk/nrf5340/cpuapp -d <src>/build_5340_ncm <src> -- \
    -DSB_CONF_FILE=<src>/sysbuild_5340.conf -Dfw_bridge_CONF_FILE=<src>/prj_5340_ncm.conf \
    -Dfw_bridge_DTC_OVERLAY_FILE=<src>/ncm.overlay
  ```
  Then flash `merged.hex` (app core) and `merged_CPUNET.hex` (net core) with `nrfutil device program`.
- Net core (`sysbuild/ipc_radio/prj.conf`): 2 central links. `BT_PERIPHERAL=n` and `SDC_PERIPHERAL_COUNT=0` are required.
  With the default peripheral link, the second board fails with `connect failed to start (-12)`.
- Network:
  - The board is 192.168.7.1/24 and runs a DHCP server (the host gets .10).
  - The bridge protocol is unchanged, carried over TCP port 5000.
  - On the PC, use `--bridge tcp:192.168.7.1:5000` (`host/bridge.py`), e.g.
    `ble_bench.py --bridge tcp:192.168.7.1:5000 --board v3-left v3-right --no-reset --no-reboot`.
- Test page on port 80, for a phone:
  - `http://192.168.7.1/` has a "Stream both boards" button.
  - The button fetches `/stream?s=<seconds>&a=<addr>,<addr>`. The bridge connects the boards, sends `0xB1`,
    streams the usual bridge frames as the response, then releases the boards (no `0xBC`).
  - The page counts KB/s and lost packets for each slot.
  - The two V3 addresses are written into the page.
- Logs go to UART0 (J-Link VCOM, 115200), not RTT.
- Known issues:
  - With the RTT console and no debugger attached, the Mac never saw the NCM link come up (3 of 3 resets).
    With UART logs it came up on 2 of 3 resets.
  - On a failed boot the host switches the data interface to alternate 1 and back to 0 within 4 ms, and the
    "connected" notification is never sent. The cause is not known. A reset fixes it.
  - The iPhone came up the first time.
  - ~~`Q` / `T` time sync is not valid on this port: `central.c` reads `NRF_RTC0`, which on the 5340 app core is not the
    controller clock.~~ Fixed for hub #307 D0 (`src/clock_5340.c`: the network core clears the app core's RTC0 through
    IPC channel 4 when it starts its controller RTC, as the camera boards do). Not yet checked on the board.

## Alif boards (INTERFACES D3, hub #307)

- `0xBE <anchor u64>` once a second to each ready board, as the bridge's first packet of the connection event at
  that anchor (sent >= 1 ms after the previous anchor, >= 3 ms before this one, no other write since), and only
  when the board sent no notification for 200 ms: writes arriving while an Alif board sends notifications
  sometimes stop its ROM controller (see `fw_alif/README.md`). nRF boards ignore `0xBE`.
- `0xB5` is not sent to public addresses (the Alif boards); the nRF boards use random static addresses.
- PC -> bridge `A [slot][token u32]`: `0xBB <token>` in a known event; answer `A [token u32][anchor u64][ok u8]`
  (`host/bridge.py` `anchored_time()`, `fw_bridge/tools/anchored_test.py`).
- After flashing the bridge the Mac sometimes keeps the NCM data interface off ("USB configuration is not
  enabled" on VCOM1); resetting the DK again fixes it, 12-17 once only after 4 resets 30 s apart.

## Known

- RTT shows `udc: Failed to allocate net_buf 4095` while Windows enumerates the port; the port works.
