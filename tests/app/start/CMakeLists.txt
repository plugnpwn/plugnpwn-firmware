# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(app_start_test)

# The application's flow, without its main(): the test runs the flow itself.
set(APP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../app)
set(FLOW_DIR ${APP_DIR}/src)

# The host's side of the drive's transport, which the drive's own test uses too.
set(BOT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../lib/usb_device/src)

# Beside them the test's disk, LED, host and button: the overlay chooses the
# test's button as the device's, and the test reports its key events itself.
target_sources(app PRIVATE
  ${FLOW_DIR}/button.c
  ${FLOW_DIR}/card_read.c
  ${FLOW_DIR}/card_write.c
  ${FLOW_DIR}/keyboard.c
  ${FLOW_DIR}/led.c
  ${FLOW_DIR}/locks.c
  ${FLOW_DIR}/loot.c
  ${FLOW_DIR}/port.c
  ${FLOW_DIR}/seed.c
  ${FLOW_DIR}/start.c
  ${FLOW_DIR}/storage.c
  ${BOT_DIR}/bot.c
  src/disk.c
  src/fake_button.c
  src/fake_led.c
  src/host.c
  src/main.c
)
target_include_directories(app PRIVATE ${FLOW_DIR} ${BOT_DIR})

# Where the flow takes the device off the bus, the test's host stops first and
# takes its transfers back: the virtual bus loses a packet that no device
# answers. The host records when the flow submits a report that the keyboard
# accepts, as the host receives it only when it polls, and refuses submits
# where a case asks, from a list or without end; a record of their own keeps
# the time of each refused call and the report that the flow submitted. A
# listener that the flow sets for the device stack's messages hears them
# through one of the host, which can withhold a message or hand it one. The
# host records the time of each look of the flow, through the call of the
# keyboard's suspend state that each look makes, and each lend, withdraw,
# wait for a pause of the host, presentation and removal of a set, each write
# and removal of a file on the card and each read of one file's head alone,
# that the flow or the card worker makes, with the thread that made it and the
# file that it took, and fails a presentation where a case asks. It also
# records the first look after its latest configuration, and when its latest
# command to the drive went out and the status of a command came last. The
# host calls the __real_ functions, so a lost --wrap fails the link.
zephyr_link_libraries(
  -Wl,--wrap=usbd_disable
  -Wl,--wrap=pnp_usb_early_disconnect
  -Wl,--wrap=pnp_usb_keyboard_send
  -Wl,--wrap=pnp_usb_device_set_listener
  -Wl,--wrap=pnp_usb_keyboard_suspended
  -Wl,--wrap=pnp_usb_device_present
  -Wl,--wrap=pnp_usb_device_remove
  -Wl,--wrap=pnp_drive_lend
  -Wl,--wrap=pnp_drive_withdraw
  -Wl,--wrap=pnp_drive_wait_quiet
  -Wl,--wrap=pnp_card_write
  -Wl,--wrap=pnp_card_remove
  -Wl,--wrap=pnp_card_read_head
)

# The flow gives the drive the application's version as its revision. The
# build of the application generates zephyr/app_version.h from its VERSION
# file; this test is built from its own directory, so it generates the header
# from the same file, with the script that the build of the application runs.
set(APP_VERSION_DIR ${CMAKE_CURRENT_BINARY_DIR}/app_version)
set(APP_VERSION_H ${APP_VERSION_DIR}/zephyr/app_version.h)
add_custom_command(
  OUTPUT ${APP_VERSION_H}
  COMMAND ${CMAKE_COMMAND} -DZEPHYR_BASE=${ZEPHYR_BASE}
    -DOUT_FILE=${APP_VERSION_H}
    -DVERSION_TYPE=APP
    -DVERSION_FILE=${APP_DIR}/VERSION
    -P ${ZEPHYR_BASE}/cmake/gen_version_h.cmake
  DEPENDS ${APP_DIR}/VERSION)
add_custom_target(start_app_version_h DEPENDS ${APP_VERSION_H})
add_dependencies(app start_app_version_h)
target_include_directories(app PRIVATE ${APP_VERSION_DIR})
