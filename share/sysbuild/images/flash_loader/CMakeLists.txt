# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(SB_CONFIG_FLASH_LOADER)
  ExternalZephyrProject_Add(
    APPLICATION flash_loader
    SOURCE_DIR ${ZEPHYR_BASE}/samples/basic/minimal
    BUILD_ONLY true
  )
  set_config_bool(flash_loader CONFIG_FLASH y)
  set_config_bool(flash_loader CONFIG_FLASH_LOADER y)
  # The runner loads the image into RAM through the debug probe
  set_config_bool(flash_loader CONFIG_XIP n)

  # Let the board files of the main application point the flash_loader
  # runner at the loader image.
  ExternalProject_Get_Property(flash_loader BINARY_DIR)
  set(${DEFAULT_IMAGE}_FLASH_LOADER_DIR ${BINARY_DIR}
      CACHE INTERNAL "Build directory of the flash loader image"
  )
endif()
