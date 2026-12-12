# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(usb_keyboard.c)
# The device library's interface for the libraries of its functions.
zephyr_library_include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../usb_device)
