# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(app_start_test)

# The application's flow, without its main(): the test runs the flow itself.
set(FLOW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../app/src)

target_sources(app PRIVATE
  ${FLOW_DIR}/card_read.c
  ${FLOW_DIR}/keyboard.c
  ${FLOW_DIR}/led.c
  ${FLOW_DIR}/port.c
  ${FLOW_DIR}/start.c
  src/disk.c
  src/fake_led.c
  src/host.c
  src/main.c
)
target_include_directories(app PRIVATE ${FLOW_DIR})

# Where the flow takes the device off the bus, the test's host stops first and
# takes its transfers back: the virtual bus loses a packet that no device
# answers. The host records when the flow submits a report, as the host
# receives it only when it polls, and refuses a submit where a case asks. A
# listener that the flow sets for the device stack's messages hears them
# through one of the host, which can withhold a message or hand it one. The
# host calls the __real_ functions, so a lost --wrap fails the link.
zephyr_link_libraries(
  -Wl,--wrap=usbd_disable
  -Wl,--wrap=pnp_usb_early_disconnect
  -Wl,--wrap=pnp_usb_keyboard_send
  -Wl,--wrap=pnp_usb_device_set_listener
)
