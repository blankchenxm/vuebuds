/*
 * nRF5340 bridge only (hub #307 D0): make the application core's RTC0 count the controller's clock, so
 * central.c's bridge time (RTC0, as on the 52840 where MPSL owns RTC0) and the anchor point reports (the
 * controller's microseconds, on the network core) are on one clock. Same as the camera boards'
 * fw_nrf5340/src/timesync.c (after nrf/samples/bluetooth/conn_time_sync): the network core triggers IPC
 * channel 4 when it starts its controller RTC (sysbuild/ipc_radio/prj.conf,
 * CONFIG_MPSL_TRIGGER_IPC_TASK_ON_RTC_START), which clears RTC0 here through DPPI. The 12-12 port read an
 * RTC0 nobody had started or aligned (DEVLOG 2026-12-12, "Q / T 对时不对").
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <hal/nrf_ipc.h>
#include <hal/nrf_rtc.h>

#define CLOCK_IPC_CHANNEL 4  // CONFIG_MPSL_TRIGGER_IPC_TASK_ON_RTC_START_CHANNEL (sysbuild/ipc_radio/prj.conf)
#define CLOCK_DPPI 25        // IPC RECEIVE[4] -> RTC0 CLEAR (as fw_nrf5340 TS_DPPI_RTC_START)
#define DPPI_ENABLE (1UL << 31)

static int clockInit(void)
{
	NRF_RTC0->PRESCALER = 0;  // 32768 Hz, as the controller's RTC (central.c converts ticks to us)
	nrf_ipc_receive_config_set(NRF_IPC, CLOCK_IPC_CHANNEL, BIT(CLOCK_IPC_CHANNEL));
	NRF_IPC->PUBLISH_RECEIVE[CLOCK_IPC_CHANNEL] = CLOCK_DPPI | DPPI_ENABLE;
	NRF_RTC0->SUBSCRIBE_CLEAR = CLOCK_DPPI | DPPI_ENABLE;
	NRF_DPPIC->CHENSET = BIT(CLOCK_DPPI);
	NRF_RTC0->TASKS_START = 1;  // runs from now; cleared again when the network core starts its RTC
	return 0;
}
SYS_INIT(clockInit, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
