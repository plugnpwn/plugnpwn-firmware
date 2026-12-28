# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_supervisor_test)

# The test replaces the library's SoC part, which its private header declares. It also checks
# the RP2350 port's reading of the BOOTSEL button's samples, whose flags the driver's private
# header defines.
target_include_directories(app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../../../lib/supervisor
  ${CMAKE_CURRENT_SOURCE_DIR}/../../../drivers/input
)
target_sources(app PRIVATE src/main.c src/fakes.c src/devices.c)
