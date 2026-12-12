# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Sysbuild sets FLASH_LOADER_DIR when it builds a flash loader image
# (SB_CONFIG_FLASH_LOADER). Flash with it then, unless the board or the
# user has chosen another runner.
zephyr_get(FLASH_LOADER_DIR SYSBUILD LOCAL)
if(FLASH_LOADER_DIR)
  board_set_flasher_ifnset(flash_loader)
  board_runner_args(flash_loader "--loader-dir=${FLASH_LOADER_DIR}")
endif()
board_finalize_runner_args(flash_loader)
