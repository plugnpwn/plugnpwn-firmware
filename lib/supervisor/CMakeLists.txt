# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(supervisor.c)
zephyr_library_sources_ifdef(CONFIG_SOC_SERIES_RP2350 supervisor_rp2350.c)
# The BOOTSEL button driver's interface for the RP2350 port's sample of the line.
zephyr_library_include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../../drivers/input)
