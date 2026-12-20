# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(usb_device.c)

# What the host asks of the drive, and the data that it moves: an image without
# the drive has neither the code nor the wraps.
if(CONFIG_PNP_USB_DEVICE_DRIVE)
  zephyr_library_sources(usb_device_storage.c)
  # The class's own header of its SCSI layer, so that the build checks each wrap
  # against the declaration of the function that it takes over.
  zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/usb/device_next/class)

  # The class's calls of scsi_cmd(), scsi_read_data() and scsi_write_data()
  # reach the library through these wraps. The options go to the linker
  # unchecked, as zephyr_ld_options() would drop a failing one without a word.
  # --require-defined keeps each wrap in the image, so that a lost --wrap leaves
  # its __real_ reference undefined and the link fails.
  zephyr_link_libraries(
    -Wl,--wrap=scsi_cmd
    -Wl,--require-defined=__wrap_scsi_cmd
    -Wl,--wrap=scsi_read_data
    -Wl,--require-defined=__wrap_scsi_read_data
    -Wl,--wrap=scsi_write_data
    -Wl,--require-defined=__wrap_scsi_write_data
  )
endif()
