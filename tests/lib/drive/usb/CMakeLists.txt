# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_drive_usb_test)

# The host's side of the Bulk-Only Transport, shared with the device library's tests.
set(bot_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../usb_device/src")

target_sources(app PRIVATE src/main.c src/host.c "${bot_dir}/bot.c")
target_include_directories(app PRIVATE "${bot_dir}")
