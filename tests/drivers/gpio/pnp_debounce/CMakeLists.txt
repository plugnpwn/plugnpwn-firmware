# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gpio_pnp_debounce)

# The filter's driver comes from the module; the counting controller is the suite's own
target_sources(app PRIVATE src/main.c src/counting_gpio.c)
