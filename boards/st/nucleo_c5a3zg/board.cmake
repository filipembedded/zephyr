# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# keep first
board_runner_args(stm32cubeprogrammer "--port=swd" "--reset-mode=hw")
board_runner_args(stlink_gdbserver "--apid=1")
board_runner_args(flash_loader "--gdb-runner=stlink_gdbserver" "--gdb-port=61234"
                  "--flash-runner=stm32cubeprogrammer")

# keep first
include(${ZEPHYR_BASE}/boards/common/flash_loader.board.cmake)
include(${ZEPHYR_BASE}/boards/common/stm32cubeprogrammer.board.cmake)
include(${ZEPHYR_BASE}/boards/common/stlink_gdbserver.board.cmake)
