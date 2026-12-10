# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_usb_early_build)

# The device is the one of the suite in the directory above.
target_sources(app PRIVATE src/main.c ../src/test_device.c)
target_include_directories(app PRIVATE ../src)
