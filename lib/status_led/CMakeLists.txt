# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(status_led.c)
zephyr_library_sources_ifdef(CONFIG_LED status_led_leds.c)
