# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

# Programmed by copying zephyr.uf2 to the drive of the chip's USB boot mode;
# debugged with a Black Magic Probe on the board's debug pads. Both defaults are
# set before the includes, so they do not depend on the order of the includes.
board_runner_args(uf2 "--board-id=RP2350")

board_set_flasher_ifnset(uf2)
board_set_debugger_ifnset(blackmagicprobe)

include(${ZEPHYR_BASE}/boards/common/uf2.board.cmake)
include(${ZEPHYR_BASE}/boards/common/blackmagicprobe.board.cmake)
