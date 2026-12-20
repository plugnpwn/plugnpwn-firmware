# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(usb_device)

target_sources(app PRIVATE src/main.c)
# The suspend probe: the default build holds none of it.
target_sources_ifdef(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_PROBE app PRIVATE src/probe.c)

# The first line names the commit that was built ("git describe" in this
# directory). The version header is generated again when the repository's
# index changes, so that an incremental build after a commit names it too.
find_package(Git QUIET)
if(GIT_FOUND)
  execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --absolute-git-dir
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE usb_device_git_dir
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE usb_device_git_result
    ERROR_QUIET
  )
  if(usb_device_git_result EQUAL 0)
    set_property(TARGET app_version_h PROPERTY APP_VERSION_DEPENDS ${usb_device_git_dir}/index)
  endif()
endif()
