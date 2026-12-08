# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

# Named: outside the Zephyr tree, zephyr_library() would name the library after
# the relative path from the tree to this directory.
zephyr_library_named(plugnpwn_board)
zephyr_library_sources(board.c)
