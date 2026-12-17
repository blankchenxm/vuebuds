/*
 * fw_nrf5340's timesync.h on the SK-B1 (hub #307 B5 / D2), without the bridge's plan E: the Alif controller (ROM,
 * plain HCI) gives no connection-event anchor times that we have found, so there is no bridge reference and
 * 0xB5 / 0xB7 are not taken (0xB7 then takes the picture now, as the nRF does before a reference). The time
 * sync is INTERFACES D2 way A: the host asks 0xBB and gets R_TIME (ringcmd.c), on this clock:
 *   local clock = the Cortex-M SysTick 64-bit cycle counter (160 MHz CPU clock), in microseconds. It stops in
 *   deep sleep, which this firmware does not use yet. The wake timers are in camera_alif.c.
 */
#include <zephyr/kernel.h>

#include "nrf_log.h"
#include "timers.h"
#include "timesync.h"

extern uint64_t cameraFrameStartUs(void);  // camera_alif.c

static uint8_t m_generation;
static bool m_b5Logged;

void timesyncBleReady(void)
{
}

uint64_t timesyncLocalUs(void)
{
	return k_cyc_to_us_floor64(k_cycle_get_64());
}

bool timesyncHasReference(void)
{
	return false;
}

void timesyncDisconnected(void)
{
}

uint8_t timesyncGeneration(void)
{
	return m_generation;
}

void timesyncSetGeneration(uint8_t generation)
{
	m_generation = generation;
}

void timesyncBumpGeneration(void)
{
	m_generation++;
}

bool timesyncBridgeToLocal(uint64_t bridge_us, uint64_t *local_us)
{
	return false;
}

bool timesyncLocalToBridge(uint64_t local_us, uint64_t *bridge_us)
{
	return false;
}

uint64_t timesyncLastFvldUs(void)
{
	return cameraFrameStartUs();
}

bool timesyncCommand(const ble_command_t *cmd, uint64_t *local_us)
{
	if (!m_b5Logged) {
		// The bridge sends 0xB5 every 5 s (fw_bridge central.c): say once that it is ignored.
		NRF_LOG_RAW_INFO("%08d [sync] 0x%02x ignored: no bridge time sync (plan E) on the Alif board, use 0xBB\n",
				 systemTimeGetMs(), cmd->data[0]);
		m_b5Logged = true;
	}
	return false;
}
