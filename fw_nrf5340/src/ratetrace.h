/* hub #160 (test only): RATE_TRACE logs where the time goes in a ring picture, relative to its wake time T,
 * in 0.1 ms ("[rt] <point> +<t>"). Without RATE_TRACE nothing is compiled. */
#ifndef RATETRACE_H_
#define RATETRACE_H_
#ifdef RATE_TRACE
#include <stdint.h>
#include "nrf_log.h"
#include "timesync.h"
extern uint64_t rateRefUs;
#define RT(name) NRF_LOG_RAW_INFO("[rt] %s +%d\n", name, (int32_t)((int64_t)(timesyncLocalUs() - rateRefUs) / 100))
#else
#define RT(name) do { } while (0)
#endif
#endif
