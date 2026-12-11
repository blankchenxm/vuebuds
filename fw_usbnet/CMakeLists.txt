# USB network-adapter experiment for the bridge (hub #268): the DK enumerates as a USB
# Ethernet adapter (CDC-ECM, or CDC-NCM with -DUSBNET_CLASS=NCM) and serves a page, a browser
# speed test and TCP echo / sink / source on a fixed address, with a DHCPv4 server.
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(fw_usbnet)

include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
target_sources(app PRIVATE src/main.c)
