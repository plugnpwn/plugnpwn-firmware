# Modifications Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

add_subdirectory_ifdef(CONFIG_PNP_CARD card)
add_subdirectory_ifdef(CONFIG_PNP_VM vm)
