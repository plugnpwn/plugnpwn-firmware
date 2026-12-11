# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(input_rpi_pico_bootsel_bench)

target_sources(app PRIVATE src/main.c)

# The bench also takes samples itself, through the driver's private header
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../drivers/input)
