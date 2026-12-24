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
- PCLK limits (hub #300 R2 follow-up, 2026-12-17; test pattern byte-compared, real scene compared with the same
  absolute exposure and gain against 1.82 MHz):
  - 8-bit PCLK = Sensor_Core = MCLK / core divider (datasheet fig. 6.4; the PLL only feeds MIPI), so PCLK ≤ MCLK.
    HM0360 MCLK spec 6–24 MHz: **in spec the highest is XVCLK ÷7 = 22.86 MHz** (160 MHz / integer).
  - Over spec: MCLK 26.67 / 32 / 40 MHz (÷6 / ÷5 / ÷4) give a byte-exact test pattern (30 runs each at 32 and 40,
    0 errors); 53.3 MHz (÷3) fails in the sensor (also at core ÷2, PCLK 26.67 MHz, which works with MCLK 26.67).
  - Analog readout needs about 20 µs per line: VGA (line 688) is right up to 32 MHz (21.5 µs) and 11 % dark at
    40 MHz (17 µs). QVGA (Sub2) at core ÷1 needs ≥ 420 clocks per line (376–400: stripes) and ~20 µs: line 440 at
    22.86 MHz, 688 at 32 / 40 MHz. Core ÷2 with line 376 is fine.
  - ES1 (HE clock) makes no difference any more (six settings, 1.82–40 MHz, all exact); Bluetooth throughput is
    the same with the sensor streaming at 40 MHz (~90 kB/s, 0 lost packets).
  - Gated output needs 0x309E = 0x02 (gated by line): with 0x01 / 0x05 (by frame, the base table's 0x05) or
    free-running PCLK, every line gets ~4 extra bytes at 1.82 and 22.86 MHz alike.
- Auto exposure with 0x309E = 0x02: the sensor does not overlap integration with readout. Frame = (output lines
  + 36) + integration + 1 lines, and FRAME_LENGTH_LINES is ignored (AE off: FRAME_LENGTH is used, stretched to
  integration + 4). Integration is in lines and comes in 60 Hz flicker steps (0x203C, default 284 lines, right
  for ~23 MHz with line 688), capped by MAX_INTG (VGA 512, QVGA 272). So a faster PCLK means a shorter exposure:
  VGA at 22.86 MHz gets a 12.6× shorter exposure with the default tables (mean 10 vs 64); MAX_INTG 3408 (12 steps) gives the 1.82 MHz
  brightness back with 118 ms frames in a dim room (303 ms at 1.82 MHz).

## V3 picture flow on the SK-B1 (hub #307, 2026-12-17)

Build: `west build -b alif_b1_sk/ab1c1f4m51820ph0/rtss_he -d ~/alif/build/<name> fw_alif -- -DCAM_SIDE=L|R`
(name `mustardL` / `mustardR`). `fw_alif` compiles the shared `fw_nrf5340/src` files (BLE protocol, snapshot,
ring, ring commands, JPEG / PNG), with `camera_alif.c`, `timesync_alif.c` and `psram_none.c` in place of the nRF
ones: the same commands, replies and frame header as the V3 (INTERFACES C2). Defaults: VGA at 22.86 MHz, auto
exposure ceiling and flicker step 277 lines, ring of JPEG q85 in TCM (847 KB, no PSRAM: 7-10 VGA frames here).

- **Bridge time (INTERFACES D3)**: the Alif ROM controller cannot report connection-event times (vendor
  commands 0xFC66-0xFC69 unknown), so plan E does not work. The bridge (`fw_bridge`, nRF5340 NCM build) sends
  `0xBE <anchor>` once a second as its first packet of a known connection event, only while the board sent
  nothing for 200 ms; the board fits a line through the last 30 s (`timesync_alif.c`). Then mode 2, `0xB7 <T>`
  and the bridge-time flag 0x01 work as on the V3. `0xB5` is not sent to the Alif boards and ignored by them.
  Local clock: SysTick (LPRTC build option `lprtc.conf` + `lprtc.overlay` runs 1.34 % fast: RC, not the crystal).
- **Stalls (hub #307 E6)**: a write from the central arriving while the board sends notifications sometimes
  stops the ROM controller for good (no completed notifications, no answer to HCI commands, also no
  disconnect). Avoided on the bridge side (above); host flow control off (`prj.conf`) made it rarer. If one
  happens anyway (e.g. a PC writing during a fetch), the board restarts only the controller (`bt_disable` /
  `bt_enable`, ES0 powered down and up, ~0.2 s; ring, clock generation and sync kept), and resets the SoC if
  that does not end the connection in 20 s. Repro: stream or fetch and write `0xB9` 5 times a second.
- Do not use `NVIC_SystemReset()` on the M55-HE: the core and its debug port stayed dead until an SE reset
  (flashing over SE-UART, `west flash --runner alif_flash`, does one). `sys_reboot()` is an SE SoC reset; no
  RAM survives it.
- Test commands (not in INTERFACES): `0xE7 n` frames dropped after each wake (`CAM_WAKE_SKIP` = boot value, 0),
  `0xE8 a b [t]` ask the central for a new connection interval now, `CAM_WAKE_TRACE` build option (one log line
  per frame after a wake; fills the RTT buffer when streaming).
- Tools: `fw_alif/tools/v3flow_b2.py`, `v3flow_b4.py` (one board, direct), `fw_bridge/tools/anchored_test.py`
  (board time vs anchor through the bridge), `fw_bridge/tools/pair_ring_test.py` (two boards, ring on the
  bridge's clock, pairs fetched by time, R_STATUS and frame counters), `host/direct_accept.py ring3` (direct).

## Ear clip (hub #325, 2026-12-24): `-DCAM_BOARD=EARCLIP`, not run on a board yet

Same B1 (AB1C1F4M51820PH0), same build target; `boards/earclip.overlay` goes on top of the SK-B1 overlay, `earclip.conf`
adds the ADC, `src/earclip.c` the PMIC (MAX77650A on the base board, I2C1 0x48 with the camera and the IMU 0x6A).
Source of the ear clip column: kicad-agent-flow 4f6d166 `boards/earclip/review/design-review/final-2026-12-24/r1_b1_vs_kits.md`
section 5 (all 120 balls checked against ADTS0009 and both Alif kits).

```
source ~/alif/env.sh
west build -b alif_b1_sk/ab1c1f4m51820ph0/rtss_he -d ~/alif/build/fw_alif_ear fw_alif -- -DCAM_BOARD=EARCLIP [-DCAM_SIDE=L]
```

Pins (only the ones the firmware touches or must leave alone; the B1 is the same, so every unlisted ball is unused on both):

| Pin | SK-B1 (this firmware) | Ear clip | Firmware on the ear clip |
|---|---|---|---|
| P0_5 | header only | **camera XSHUTDN** | GPIO out; low from SYS_INIT until +2V8 reads 2.8 V |
| P15_1 | **camera XSHUTDOWN** (J6-17 via S9), driven | **IMU INT1 (LSM6DSOX output)** | LPGPIO input, pull-down; **never driven** |
| P15_0 | SW1 button | MIC_WAKE, ends on a T5837 NC pad | LPGPIO input, pull-down |
| P3_0 | header | MIC_THSEL, T5837 NC pad | input, pull-down, never high |
| P3_2 | CAM_ENBUF (level shifter), held low | not connected | not touched (SK-B1 code skipped) |
| P3_4 / P3_5 | header | CAM_TRIG / CAM_INT | inputs (CAM_INT cannot wake from STOP) |
| P3_6 | AHI trace UART RTS (board DTS) | IMU INT2 | input; `uart_ahi` disabled |
| P3_7 | header | AMP_EN (MAX98357A SD_MODE) | output low = amplifier off |
| P1_5 / P1_6 / P1_7 | LPPDM / UART2 (board DTS console) | I2S0 SDO / SCLK / WS | `uart2` disabled; I2S not written yet |
| P5_5 / P5_7 | header / SW0 button | PDM MIC_CLK / MIC_DATA (LPPDM C1 / D1) | button node off; PDM not written yet |
| P0_4 | header | PMIC AMUX (ANA_S4) | ADC12_0 channel 4, only this pin in the ADC group |
| P2_4 | header | PMIC nIRQ (100k pull-up) | input; not used (the dock is polled) |
| P0_0 / P0_1 | SE-UART (JP5, SETOOLS) | SE-UART to the dock | not touched (SE owns them; idle high opens the dock's VTref) |
| P6_0-P6_3, P7_0, P7_2 | header (PSRAM flywire test, #307) | PSRAM APS6404L (OSPI0 set C) | not used yet (`psram_none.c` as on SK-B1) |
| P1_3, P0_6, P2_0, P2_1, P2_3, P4_0-P4_7, P2_6 / P2_7 | camera (J6) | camera, same pins | same code |
| P0_7, P1_0, P2_2 | SWD, NSRST | SWD to the dock, NSRST on TP12 | not touched |

Power-up order (`src/earclip.c`, comments give the document for each number): flex pins in 1.8 V mode from the SE run profile
(PRE_KERNEL_1, SDK default, set explicitly in the overlay) -> XSHUTDN low, AMP_EN low -> MAX77650A check (DIDM 0, CID 0x3; anything
else: nothing written) -> +2V8 ramped 3.3 -> 2.8 V in 50 mV steps and read back (camera reset released only after this) -> +1V8 only
read (OTP 1.85 V) -> PMIC GPIO push-pull low -> charger VSYS_REG 4.40 V, CHG_CV 4.20 V, 30 mA, 5 h, thermistor on, read back ->
dock polled every 1 s: docked = ICHGIN_LIM 190 mA again + CHG_EN 1 (only if the configuration read back right), undocked = CHG_EN 0.
Speaker: `earclipSpeakerClampDbfs()` (-9 dBFS default, -6 max, -12 below 3.6 V, mute below 3.4 V); there is no audio output yet.
Cell voltage: `earclipBatteryMv()`; the ADC scale is an assumption until compared with a meter.
