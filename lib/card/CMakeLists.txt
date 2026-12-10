# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(card.c)

# The mount's FATFS object needs FatFs's header, built with Zephyr's settings of FatFs.
zephyr_library_link_libraries(FS)
