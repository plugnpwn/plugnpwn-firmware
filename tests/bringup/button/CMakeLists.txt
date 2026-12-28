# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bringup_button_test)

# The image's two rules that need no chip, in a header of their own: the test takes nothing else
# of the image.
set(IMAGE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../bringup/button)
target_include_directories(app PRIVATE ${IMAGE_DIR}/src)
target_sources(app PRIVATE src/main.c)
