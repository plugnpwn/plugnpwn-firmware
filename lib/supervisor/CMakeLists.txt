# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(supervisor.c)
zephyr_library_sources_ifdef(CONFIG_SOC_SERIES_RP2350 supervisor_rp2350.c)
