/* fw_nrf5340's psram.h on the SK-B1: no PSRAM yet (hub #307: the parts arrive later). R_STATUS reports
 * state 1 (no ID), the ring lives in the DTCM (camera_alif.c frame_pool_after). */
#include "psram.h"

bool psramInit(void) { return false; }
bool psramPresent(void) { return false; }
void psramCheckStart(void) {}
bool psramCheckFinish(void) { return false; }
psram_state_t psramState(void) { return PSRAM_STATE_NO_ID; }
const char *psramStateName(psram_state_t state) { return "none (SK-B1)"; }
bool psramWrite(uint32_t address, const void *data, size_t len) { return false; }
bool psramRead(uint32_t address, void *data, size_t len) { return false; }
