# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(usb_early.c)
# The drivers' own header of the controller layer, so that the build checks
# the wrap of udc_setup_received() against its declaration.
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/usb/udc)

# The calls of the application, of the device stack and of the controller
# drivers reach the library through these wraps. The options go to the linker
# unchecked, as zephyr_ld_options() would drop a failing one without a word.
# The library calls the __real_ functions of the first three from code that
# any image using it keeps, so a lost --wrap of one of them fails the link. The
# two --require-defined options keep the other two wraps in the image, so that
# a lost --wrap leaves their __real_ reference undefined and the link fails.
zephyr_link_libraries(
  -Wl,--wrap=udc_init
  -Wl,--wrap=udc_enable
  -Wl,--wrap=udc_shutdown
  -Wl,--wrap=udc_setup_received
  -Wl,--wrap=usbd_enable
  -Wl,--require-defined=__wrap_udc_setup_received
  -Wl,--require-defined=__wrap_usbd_enable
)
