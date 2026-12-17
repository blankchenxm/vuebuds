cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(vuebuds_bridge)

# -Dfw_bridge_USB_TEST=1: USB link test build (src/usb_test.c, host/usb_test.py) instead of the bridge.
zephyr_get(USB_TEST SYSBUILD LOCAL)
if(USB_TEST)
  target_compile_definitions(app PRIVATE USB_TEST)
endif()

target_sources(app PRIVATE src/main.c src/usb_test.c src/central.c)
if(CONFIG_SOC_SERIES_NRF53X)
  # hub #307 D0: application RTC0 = the controller's clock (network core), for the time sync
  target_sources(app PRIVATE src/clock_5340.c)
endif()
# hub #277: the nRF5340 build (prj_5340_ncm.conf) talks to the PC over a USB CDC-NCM network adapter.
if(CONFIG_USBD_CDC_NCM_CLASS)
  include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
  target_sources(app PRIVATE src/net.c)
else()
  target_sources(app PRIVATE src/usb.c)
endif()
