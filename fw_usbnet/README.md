# fw_usbnet — can the bridge be a USB network adapter? (hub #268)

The experiment behind this folder: an iPhone app cannot open a plain USB serial port, so the bridge
would show up as a **USB network adapter** instead, and an app would talk to it by network address.
This firmware tests only that part, on an nRF5340 DK, with no Bluetooth and no camera.

The DK enumerates as a USB Ethernet adapter on its **nRF5340 USB** connector. Two images are built,
one per USB class:
- `build_ecm`: CDC-ECM;
- `build_ncm`: CDC-NCM.

On the board, both images serve the same things at `192.168.7.1/24`:

| What | Where | For |
|---|---|---|
| DHCPv4 server | pool from 192.168.7.10 | host gets an address by itself |
| Web page with a speed test | `http://192.168.7.1/` | download 256 KB / 1 MB, upload 256 KB / 1 MB, board counters (works in Safari, no app) |
| Download / upload | `GET /dl?kb=N`, `POST /ul` | `curl` from a Mac |
| Counters | `GET /stat` | bytes per service, uptime |
| TCP echo | port 7 | round trips |
| TCP sink | port 9 | upload speed (`nc`) |
| TCP source | port 19 | download speed (`nc`) |

Logs (one line per finished TCP transfer, with KB/s) go to the DK's J-Link virtual COM port at
115200 baud. RTT is not used.

## Build (only compile; already done 2026-12-10)

```sh
source ../fw_nrf5340/tools/ncs_env.sh          # from a path without spaces (symlink), see CLAUDE.md
cd /opt/nordic/ncs/v3.2.1
west build --no-sysbuild -p always -b nrf5340dk/nrf5340/cpuapp -d <src>/fw_usbnet/build_ecm <src>/fw_usbnet \
    -- -DDTC_OVERLAY_FILE=<src>/fw_usbnet/usbnet_ecm.overlay
# same with build_ncm / usbnet_ncm.overlay
```

Notes:
- `--no-sysbuild` is required. Under sysbuild, `-DDTC_OVERLAY_FILE` does not reach the
  application and the USB class is silently left out.
- The USB classes also need `CONFIG_NET_L2_ETHERNET=y`.
- Output: `build_ecm/zephyr/zephyr.hex` (app core only, 135 KB flash / 116 KB RAM), and the same
  under `build_ncm`.
- The network core is not touched.

## Which DK, and how to put it back

- **Use one of the two nRF5340 DKs, not the bridge.** The bridge (52840 DK, J-Link 1050221517) stays
  as it is, for the direct / bridge comparison on the same day.
- **Suggested DK:** `HM0360B`, J-Link 1050017384. The usbnet image does not use any camera, PSRAM or
  trigger pin; its logs go to UART0 on P0.20 / P0.22.
- **Before flashing, back up the application core** (read only). Run in a folder without spaces:

  ```
  JLinkExe -device nRF5340_xxAA_APP -if SWD -speed 4000 -USB 1050017384 -autoconnect 1 -CommandFile backup.jlink
  # backup.jlink:  h / savebin dk_app_flash.bin 0x0 0x100000 / savebin dk_app_uicr.bin 0x00FF8000 0x1000 / exit
  ```

  Then copy both files into `proactive-agent/backups/vuebuds-fw/backup/2026-12-11-dk5340b/` with
  `SHA256SUMS`.
- **Restore:** either load the backup back
  (`loadbin dk_app_flash.bin 0x0`, then reset), or flash the camera firmware again with
  `python3 fw_nrf5340/tools/dk5340.py flash --board HM0360B`.

## Steps for the day (Xiaomeng says "start" in the firmware session first)

**T-A: Mac**
1. Plug the DK's J-Link USB connector (the one by the power switch) into the MacBook.
2. Back up the app core (above), then flash:

   ```
   nrfutil device program --serial-number 1050017384 --firmware build_ecm/zephyr/zephyr.hex \
       --options chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,verify=VERIFY_READ
   nrfutil device reset --serial-number 1050017384
   ```
3. Plug a second cable from the DK's **nRF5340 USB** connector into the MacBook.
4. Expect a new network interface:
   - `networksetup -listallhardwareports`, or `ifconfig`, shows a new `enN`;
   - `ifconfig enN` shows `192.168.7.1x` from DHCP.

   If there is no address, set one by hand. This needs `sudo`, so Xiaomeng types it:
   `sudo ipconfig set enN MANUAL 192.168.7.2 255.255.255.0`.
5. Open `http://192.168.7.1/` in Safari and press the four speed buttons. From the terminal:

   ```
   curl -o /dev/null -w '%{speed_download} B/s\n' 'http://192.168.7.1/dl?kb=4096'
   python3 host/usbnet_speed.py          # upload (port 9), download (port 19), echo round trips (port 7)
   ```
6. Repeat with `build_ncm`. NCM is the class newer Apple systems prefer; whether macOS takes it is
   not verified.

**T-B: iPhone (USB-C, so no Lightning adapter is needed)**
1. Keep the DK's J-Link connector in the MacBook. That powers the DK and keeps the logs.
2. Connect the DK's **nRF5340 USB** connector to the iPhone. The DK connectors are micro-USB (per
   the DK documentation; not checked on this board), so use a USB-C to micro-USB cable (or a USB-C
   OTG adapter plus a micro-USB cable).
3. Check:
   - Does Settings show **Ethernet**?
   - Does Safari open `http://192.168.7.1/`?
   - Run the four speed buttons.

   Try ECM first, then NCM.
4. Lock the phone for 1 minute, unlock it, and press "Board counters". Is the page still reachable,
   and is the board uptime unbroken (the DK was not reset)? Note: iOS USB Restricted Mode blocks
   new USB data accessories after the phone has been locked for an hour or more; not tested.

**After the tests:** restore the DK (above). Never connect a V3 board in this experiment.

## Results (2026-12-11, HM0360B DK, hub #268)

- Mac (macOS 26.6): the adapter appears by itself ("vuebuds usbnet test") and gets 192.168.7.10 from the board.
- ECM: Mac 387 KB/s down / 441 up, echo 2.05 ms; iPhone (Safari page) 389-397 down / 450-453 up,
  but **after the phone was locked for 1 minute the link was dead** until the cable was replugged (the board kept running).
- NCM: iPhone 365-371 down / 428-436 up and **still working after a 1-minute lock**; Mac 364 down / 422 up, echo 2.1 ms.
- So for an iPhone use NCM.

## What this does not answer

- Speed with Bluetooth running at the same time on the same chip. The real bridge is a BLE
  central plus USB.
- Whether an iOS app (not Safari) can open sockets to the adapter while in the background.
