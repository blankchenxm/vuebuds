/*
 * Board differences inside fw_alif (hub #325). Selected at build time with CAM_BOARD:
 *   SK_B1   (default) Alif SK-B1 with the camera board wired to J6 (hub #300 / #307)
 *   EARCLIP the ear clip's core + base boards (kicad-agent-flow boards/earclip, main-alif-core / main-alif-base),
 *           boards/earclip.overlay on top of the SK-B1 overlay, BOARD_EARCLIP defined. Not run on a board yet.
 * Pin table: fw_alif/README.md "Ear clip".
 */
#ifndef FW_ALIF_BOARD_H
#define FW_ALIF_BOARD_H

#ifdef BOARD_EARCLIP
/* HM0360 XSHUTDN on B1 P0_5 (core ball H10, net CAM_XSHUTDN). P15_1 is the IMU's INT1 output here: never driven. */
#define BOARD_NAME "ear clip"
#define XSHUTDOWN_GPIO_NODE DT_NODELABEL(gpio0)
#define XSHUTDOWN_PIN 5
#define XSHUTDOWN_PIN_NAME "P0_5"
#else
/* SK-B1: XSHUTDOWN on J6-17 C_RESETn = P15_1 (LPGPIO 1) through S9. */
#define BOARD_NAME "SK-B1"
#define XSHUTDOWN_GPIO_NODE DT_NODELABEL(lpgpio)
#define XSHUTDOWN_PIN 1
#define XSHUTDOWN_PIN_NAME "P15_1"
#endif

/* XSLEEP on P1_3 on both boards (SK-B1 J6-18 C_PWDN; ear clip core ball N2, net CAM_XSLEEP). */
#define XSLEEP_GPIO_NODE DT_NODELABEL(gpio1)
#define XSLEEP_PIN 3

#endif /* FW_ALIF_BOARD_H */
