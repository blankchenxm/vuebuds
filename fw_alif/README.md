# fw_alif — Alif SK-B1 (Balletto B1, M55-HE) first tests (hub #300)

Test firmware for the SK-B1 dev kit with the HM0360 module (UC-806, IO at 1.8 V) wired straight to J6:
SCL P2_7, SDA P2_6, VSYNC P0_6, HSYNC P2_0, PCLK P2_1, MCLK = LP-CAM XVCLK P2_3, D0–D7 P4_0–P4_7.
XSLEEP / XSHUTDOWN are not wired (module pull-ups), CAM_ENBUF P3_2 is held low, LED0 (P4_5 = D5) is not used.

- Bluetooth: Zephyr host + Alif HCI, the same GATT service / packet format / frame header v2 as `fw_nrf5340`
  (`src/ble.c` is trimmed from it), name **`mustardA`**, ATT MTU 498, DLE 251, asks for the 2M PHY.
- Camera: Alif LP-CAM (CPI) driver, 8-bit parallel, snapshot mode; `src/hm0360_dvp.c` is a thin video endpoint,
  `src/cam.c` configures the sensor with `fw/sensors/hm0360` tables (base + mode) plus 8-bit output settings.

## Build, flash, logs

```sh
source ~/alif/env.sh                       # sdk-alif v2.4.0 workspace, see memory / hub #300
west build -b alif_b1_sk/ab1c1f4m51820ph0/rtss_he -d ~/alif/build/fw_alif fw_alif
fw_alif/tools/swd_flash.sh                 # SWD only (onboard J-Link): ATOC from SETOOLS, write MRAM, reset pin (~9 s)
# or over SE-UART: west flash -d ~/alif/build/fw_alif   (~16-19 s)
```
Logs are on RTT (control block `_SEGGER_RTT`, 0x2000C010 in this build; give the address explicitly — the
J-Link RTT search does not find it). JLinkRTTLogger did not find it even with the address; JLinkExe with
`exec SetRTTAddr` + `nc localhost 19021` works.

## Host

`host/.venv/bin/python fw_alif/tools/alif_ble.py <command> [, <command> ...]`:
`bench <s>` (0xB1 / 0xB0), `snap <png>` (0xB2), `run w d p i n g` (0xE0 camera run), `reg <addr> <val>` /
`clear` (0xE2 / 0xE3 extra sensor writes), `cpiw <w>` (0xE4), `mclk <divider>` (0xE1).

## Findings (2026-12-16, details in DEVLOG and hub #300)

- The LP-CAM DMA may only write TCM that the SAU / TGU mark non-secure: the overlay enables the `ns` region
  (768 KB at 0x20040000) that the video pool links into; ordinary DTCM gives an AXI slave error.
- XVCLK: the B1 clock driver cannot set this clock (`set_rate` -ENOTSUP), `cam.c` writes
  `HE_CAMERA_PIXCLK` (0x43007020) directly; input = SYST_ACLK 160 MHz.
- The HM0360 needs a reset with MCLK running before it outputs frames; without XSHUTDOWN, `cam.c` uses the
  software reset (0x0103 = 0x00, write only).
- 8-bit output with the gated output timing (PCLK gated by line, no porch, VSYNC mode): byte-exact test pattern
  from PCLK 1.82 up to 22.86 MHz (XVCLK ÷7, core ÷1). The earlier "bad above ~2 MHz" was not a PCLK limit: when
  the CPI is stopped (CAM_CTRL = 0) in the middle of a capture it writes a frame of repeated pixels into the buffer
  it filled before, i.e. over the frame just dequeued. `camRun` now queues only as many buffers as frames still
  to come, so no capture is in flight when the stream stops (hub #300 R2).
- Faster PCLK = shorter frame = shorter maximum exposure (AE limit = frame length − 4 lines): pictures get darker
  unless the frame length is raised. QVGA (Sub2) at core ÷1 needs a longer line than 376 (768 worked).
