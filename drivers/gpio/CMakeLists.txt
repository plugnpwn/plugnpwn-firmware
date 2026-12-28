# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

# Adds to the tree's GPIO driver library, which exists whenever CONFIG_GPIO is set
zephyr_library_amend()

zephyr_library_sources_ifdef(CONFIG_GPIO_PNP_DEBOUNCE gpio_pnp_debounce.c)
