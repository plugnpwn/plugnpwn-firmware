# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(input_rpi_pico_bootsel)

set(INPUT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../drivers/input)

# The driver without its window: src/harness.c holds a fake window and pad check
target_sources(app PRIVATE ${INPUT_DIR}/input_rpi_pico_bootsel.c src/harness.c)
target_include_directories(app PRIVATE ${INPUT_DIR})

if(CONFIG_TEST_RPI_PICO_BOOTSEL_HELD)
  target_sources(app PRIVATE src/test_held.c)
elseif(CONFIG_TEST_RPI_PICO_BOOTSEL_PAD_FAIL)
  target_sources(app PRIVATE src/test_padfail.c)
elseif(CONFIG_PM_DEVICE)
  target_sources(app PRIVATE src/test_pm.c)
elseif(CONFIG_INPUT_MODE_THREAD)
  target_sources(app PRIVATE src/test_queue.c)
else()
  target_sources(app PRIVATE src/test_logic.c)
endif()
