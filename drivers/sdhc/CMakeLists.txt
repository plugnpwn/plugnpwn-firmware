# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

# Adds to the tree's SD host library, which exists whenever CONFIG_SDHC is set
zephyr_library_amend()

zephyr_library_sources_ifdef(CONFIG_SDHC_RPI_PICO_PIO
  sdhc_rpi_pico_pio.c
  sdhc_rpi_pico_pio_bus.c
  sdhc_rpi_pico_pio_seq.c
)
