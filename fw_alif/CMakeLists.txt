# fw_alif: first tests on the Alif SK-B1 (Balletto B1, M55-HE) for hub #300.
# Bluetooth with the Zephyr host stack (same GATT protocol as fw_nrf5340), HM0360 on the LP-CAM
# 8-bit parallel port. Build: source ~/alif/env.sh; west build -b alif_b1_sk/ab1c1f4m51820ph0/rtss_he
cmake_minimum_required(VERSION 3.20.0)
set(DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(fw_alif)

set(SENSORS ${CMAKE_CURRENT_SOURCE_DIR}/../fw/sensors)
target_include_directories(app PRIVATE src src/compat ${SENSORS} ${SENSORS}/hm0360 ${SENSORS}/hm0360/include)
target_sources(app PRIVATE
  src/main.c
  src/ble.c
  src/cam.c
  src/hm0360_dvp.c
  ${SENSORS}/hm0360/hm0360_modes.c   # our register tables (OpenMV tuning + our geometry), unchanged
)
