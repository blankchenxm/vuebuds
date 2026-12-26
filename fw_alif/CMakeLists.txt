# fw_alif: the V3 picture flow on the Alif SK-B1 (Balletto B1, M55-HE), hub #300 / #307.
# The protocol, picture, ring and encoder code is compiled straight from fw_nrf5340/src (not copied); this
# directory has the Alif parts: camera on the LP-CAM 8-bit port (camera_alif.c, cam.c, hm0360_dvp.c), clock
# (timesync_alif.c), no PSRAM (psram_none.c), main.c.
# Build: source ~/alif/env.sh; west build -b alif_b1_sk/ab1c1f4m51820ph0/rtss_he fw_alif [-- -DCAM_MODE=QVGA ...]
#   CAM_MODE          VGA (default) or QVGA
#   CAM_TEST_PATTERN  OFF (default), COLOR_BAR or WALKING_1
#   CAM_SIDE          L or R: BLE name mustardL / mustardR (two SK-B1 boards, hub #307 C); default mustardA
#   EXTRA_DEFINES     extra defines, ';'-separated (e.g. CAM_SW_RESET)
#   CAM_BOARD         SK_B1 (default) or EARCLIP (hub #325: boards/earclip.overlay, earclip.conf, src/earclip.c;
#                     the ear clip's own pins, PMIC, charger; not run on a board yet). Build dir per board.
#   camera test runs with two buffers: -DEXTRA_DTC_OVERLAY_FILE=diag.overlay -DEXTRA_CONF_FILE=diag.conf
cmake_minimum_required(VERSION 3.20.0)
set(DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
if(CAM_SIDE MATCHES "^[LR]$")
  # advertised name and GATT device name (ble.c ADV_NAME): a Kconfig fragment after prj.conf
  file(WRITE ${CMAKE_BINARY_DIR}/side.conf "CONFIG_BT_DEVICE_NAME=\"mustard${CAM_SIDE}\"\n")
  list(APPEND EXTRA_CONF_FILE ${CMAKE_BINARY_DIR}/side.conf)
elseif(CAM_SIDE)
  message(FATAL_ERROR "CAM_SIDE must be L or R, not ${CAM_SIDE}")
endif()
if(NOT CAM_BOARD)
  set(CAM_BOARD SK_B1)
endif()
if(CAM_BOARD STREQUAL "EARCLIP")
  # after the board overlay in boards/ (Zephyr applies EXTRA_DTC_OVERLAY_FILE last)
  list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_SOURCE_DIR}/boards/earclip.overlay)
  list(APPEND EXTRA_CONF_FILE ${CMAKE_CURRENT_SOURCE_DIR}/earclip.conf)
elseif(NOT CAM_BOARD STREQUAL "SK_B1")
  message(FATAL_ERROR "CAM_BOARD must be SK_B1 or EARCLIP, not ${CAM_BOARD}")
endif()
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(fw_alif)

if(NOT CAM_MODE)
  set(CAM_MODE VGA)
endif()
if(NOT CAM_TEST_PATTERN)
  set(CAM_TEST_PATTERN OFF)
endif()
message(STATUS "fw_alif: CAM_BOARD=${CAM_BOARD} CAM_SIDE=${CAM_SIDE} CAM_MODE=${CAM_MODE} CAM_TEST_PATTERN=${CAM_TEST_PATTERN} EXTRA_DEFINES=${EXTRA_DEFINES}")

set(FW ${CMAKE_CURRENT_SOURCE_DIR}/../fw)
set(NRF ${CMAKE_CURRENT_SOURCE_DIR}/../fw_nrf5340)
set(SENSORS ${FW}/sensors)

target_compile_definitions(app PRIVATE
  CAMERA_MODE=CAMERA_MODE_${CAM_MODE}
  CAM_MODE_${CAM_MODE}
  CAM_TEST_PATTERN_${CAM_TEST_PATTERN}
  IMAGE_FORMAT_DEFAULT=BLE_FORMAT_JPEG  # hub #307: compress, then store in the RAM ring
  IMAGE_QUALITY_DEFAULT=85
  BLE_CONN_INFO_INTERVAL_UNITS  # sdk-alif's Zephyr: bt_conn_le_info.interval, not interval_us
  ${EXTRA_DEFINES}
)
if(CAM_BOARD STREQUAL "EARCLIP")
  target_compile_definitions(app PRIVATE BOARD_EARCLIP)
  target_sources(app PRIVATE src/earclip.c src/earclip_psram.c)
endif()

# Alif headers first; the shared files find their own headers (psram.h, timesync.h, camera.h, ...) next to them.
target_include_directories(app PRIVATE
  src
  src/compat
  ${NRF}/src
  ${NRF}/src/compat
  ${NRF}/src/capture
  ${SENSORS}
  ${SENSORS}/hm0360
  ${SENSORS}/hm0360/include
)
target_sources(app PRIVATE
  src/main.c
  src/camera_alif.c
  src/cam.c
  src/hm0360_dvp.c
  src/timesync_alif.c
  src/psram_none.c
  ${SENSORS}/hm0360/hm0360_modes.c   # our register tables (OpenMV tuning + our geometry), unchanged
  ${NRF}/src/ble.c
  ${NRF}/src/snapshot.c
  ${NRF}/src/image.c
  ${NRF}/src/ring.c
  ${NRF}/src/ringcmd.c
  ${NRF}/src/codec.c
  ${NRF}/src/codec_jpeg.c
  ${NRF}/src/codec_png.c
  ${NRF}/src/crc32_fast.c
  ${NRF}/src/event.c
  ${NRF}/src/compat/timers.c
)

# JPEG / PNG encoders (fw_nrf5340/lib/README.md), built as in fw_nrf5340/CMakeLists.txt.
target_include_directories(app PRIVATE ${NRF}/lib/jpegenc ${NRF}/lib/pngenc)
set(ZLIB_SOURCES ${NRF}/lib/pngenc/adler32.c ${NRF}/lib/pngenc/crc32.c ${NRF}/lib/pngenc/deflate.c
  ${NRF}/lib/pngenc/trees.c ${NRF}/lib/pngenc/zutil.c)
target_sources(app PRIVATE ${ZLIB_SOURCES})
set_source_files_properties(${ZLIB_SOURCES} ${NRF}/src/codec_jpeg.c ${NRF}/src/codec_png.c
  PROPERTIES COMPILE_OPTIONS "-w;-O2")
