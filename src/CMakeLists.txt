# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

add_subdirectory(common)
add_subdirectory(util)
add_subdirectory(core)
add_subdirectory(scmversion)
add_subdirectory(duckstation-qt)

if(APPLE)
  add_subdirectory(updater)
endif()

if(BUILD_DISCTOOL)
  add_subdirectory(duckstation-disctool)
endif()

if(BUILD_REGTEST)
  add_subdirectory(duckstation-regtest)
endif()

if(BUILD_TESTS)
  add_subdirectory(common-tests EXCLUDE_FROM_ALL)
  add_subdirectory(core-tests EXCLUDE_FROM_ALL)
  add_subdirectory(util-tests EXCLUDE_FROM_ALL)
endif()
