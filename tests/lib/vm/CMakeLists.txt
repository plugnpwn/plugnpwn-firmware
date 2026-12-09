# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lib_vm_test)

# The cases are tables that a script writes from the vector files: every file
# of the directory, in the order of the names.
set(vm_root ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
set(vm_script ${vm_root}/scripts/vm_vectors.py)
set(vm_cases ${CMAKE_CURRENT_BINARY_DIR}/vm_cases.c)
file(GLOB vm_vectors CONFIGURE_DEPENDS ${vm_root}/tests/vectors/vm/*.json)

add_custom_command(
  OUTPUT ${vm_cases}
  COMMAND ${PYTHON_EXECUTABLE} ${vm_script} generate --output ${vm_cases} ${vm_vectors}
  DEPENDS ${vm_script} ${vm_vectors}
  COMMENT "Writing the tables of the test vectors"
  VERBATIM
)

target_sources(app PRIVATE src/main.c src/vm_check.c ${vm_cases})
target_include_directories(app PRIVATE src)
