# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

# Adds to the tree's input driver library, which exists whenever CONFIG_INPUT is set
zephyr_library_amend()

zephyr_library_sources_ifdef(CONFIG_INPUT_RPI_PICO_BOOTSEL
  input_rpi_pico_bootsel.c
  input_rpi_pico_bootsel_window.c
)
