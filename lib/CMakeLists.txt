# Modifications Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

add_subdirectory_ifdef(CONFIG_PNP_CARD card)
add_subdirectory_ifdef(CONFIG_PNP_DRIVE drive)
add_subdirectory_ifdef(CONFIG_PNP_STATUS_LED status_led)
add_subdirectory_ifdef(CONFIG_PNP_SUPERVISOR supervisor)
add_subdirectory_ifdef(CONFIG_PNP_USB_DEVICE usb_device)
add_subdirectory_ifdef(CONFIG_PNP_USB_EARLY usb_early)
add_subdirectory_ifdef(CONFIG_PNP_USB_KEYBOARD usb_keyboard)
add_subdirectory_ifdef(CONFIG_PNP_VM vm)
