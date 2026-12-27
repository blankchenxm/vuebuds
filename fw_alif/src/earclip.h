/*
 * Ear clip power (hub #325): MAX77650A on the base board (I2C1, 0x48, shared with the camera and the IMU).
 * Only built with CAM_BOARD=EARCLIP. Not run on a board yet: every value below is from the documents
 * (kicad-agent-flow 4f6d166 boards/earclip/review/design-review/README.md "For the firmware" and
 * final-2026-12-24/r2_base_power.md; MAX77650/51 programmer's guide), nothing measured.
 */
#ifndef FW_ALIF_EARCLIP_H
#define FW_ALIF_EARCLIP_H

#include <stdbool.h>
#include <stdint.h>

/* true once +2V8 (SBB2, camera AVDD) reads back 2.8 V: only then is the camera's XSHUTDN released. */
bool earclipCameraPowerOk(void);

/* PSRAM (APS6404L, OSPI0 set C): reset command, ID, small slow check. Called once at boot; the result is only logged
 * and kept (earclipPsramOk()), the ring does not use the PSRAM yet. */
bool earclipPsramBoot(void);
bool earclipPsramOk(void);

/* Dock (CHGIN) state as last polled: true = CHGIN okay and debounced. */
bool earclipDocked(void);

/* Cell voltage in mV through PMIC AMUX -> B1 P0_4 (ADC12_0 channel 4); < 0 on error.
 * The ADC scale is not checked yet (EARCLIP_ADC_FULL_SCALE_MV in earclip.c): calibrate at bring-up. */
int earclipBatteryMv(void);

/* Speaker level (hub #325 item 4). Levels in dBFS (0 = full scale), all <= 0.
 * Why a cap at all (order version 7 item 4): full scale draws up to about 0.5 A from the cell, which is rated 0.14 A (2 C),
 * and nothing in hardware limits it. Xiaomeng 12-26 (hub #325, STATUS D23): never above -13 dBFS, default not above that;
 * raising it needs VSYS measured during loud sound on the first boards, and her word. No audio code calls this yet.
 *   SPK_LOW_CELL_DBFS (-12 below 3.6 V, kept by the same decision) is above the cap, so the cap wins: it only matters again
 *   if the cap is raised. Muted below SPK_MUTE_MV.
 * earclipSpeakerLimitDbfs(): the highest level allowed at this cell voltage (mV, < 0 = unknown -> default level);
 * returns SPK_MUTED when the speaker must stay off. earclipSpeakerScaleQ15(): sample multiplier for a level. */
#define SPK_DEFAULT_DBFS (-13)
#define SPK_MAX_DBFS (-13)
#define SPK_LOW_CELL_DBFS (-12)
#define SPK_LOW_CELL_MV 3600
#define SPK_MUTE_MV 3400
#define SPK_MUTED (-127)
int earclipSpeakerLimitDbfs(int cellMv);
int earclipSpeakerClampDbfs(int requestedDbfs, int cellMv);
uint16_t earclipSpeakerScaleQ15(int dbfs);

#endif /* FW_ALIF_EARCLIP_H */
