# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
# The bindings of the test's button and watchdog are the restart suite's.
list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_supervisor_fault)

# The test replaces the library's SoC part, which its private header declares.
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../../lib/supervisor)
# It also replaces the kernel's halt, which the kernel's private headers declare.
target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/${ARCH}/include
)
# The test's button and watchdog, which the restart suite uses too.
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_sources(app PRIVATE src/main.c ${CMAKE_CURRENT_SOURCE_DIR}/../src/devices.c)
