# psram_test: does an APS6404L on OSPI0's C pins (P7_2 CE#, P7_0 SCLK, P6_0-P6_3 SIO0-3), with no RXDS,
# read and write correctly in single and quad mode? (hub #307, earclip core board pin check)
# Build: source ~/alif/env.sh; west build -b alif_b1_sk/ab1c1f4m51820ph0/rtss_he -d ~/alif/build/psram_test fw_alif/psram_test
# Flash: JLINK_SN=<sn> fw_alif/tools/swd_flash.sh ~/alif/build/psram_test ; log: fw_alif/tools/rtt_dump.sh
cmake_minimum_required(VERSION 3.20.0)
set(DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(psram_test)
target_sources(app PRIVATE src/main.c)
