# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(usb_early.c)

# The calls of the device stack reach the library through these wraps. The
# options go to the linker unchecked, as zephyr_ld_options() would drop a
# failing one without a word: the library calls each __real_ function, so a
# lost option fails the link of any image that uses it.
zephyr_link_libraries(
  -Wl,--wrap=udc_init
  -Wl,--wrap=udc_enable
  -Wl,--wrap=udc_shutdown
)
