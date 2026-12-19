# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_supervisor_fault)

# The test replaces the library's SoC part, which its private header declares.
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../../lib/supervisor)
# It also replaces the kernel's halt, which the kernel's private headers declare.
target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/${ARCH}/include
)
target_sources(app PRIVATE src/main.c)
