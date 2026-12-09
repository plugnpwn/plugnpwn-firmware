# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  vm_decode.c
  vm_exec.c
  vm_kbd.c
  vm_reserved.c
)
