# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_usb_early_test)

# Both scenarios build the device; each builds the cases of its own host.
target_sources(app PRIVATE src/test_device.c)

if(CONFIG_USB_HOST_STACK)
  target_sources(app PRIVATE src/host_stack.c)
  # The host stack's private headers, for the host's view of the device.
  target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/usb/host)
else()
  target_sources(app PRIVATE src/uhc.c)
endif()
