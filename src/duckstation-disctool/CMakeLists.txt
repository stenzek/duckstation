# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

add_executable(duckstation-disctool
  audio_commands.cpp
  disc_commands.cpp
  disctool.h
  exe_commands.cpp
  main.cpp
  search_commands.cpp
  stub_host.cpp
  tim.cpp
)

target_include_directories(duckstation-disctool PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(duckstation-disctool PRIVATE core common scmversion libchdr)

add_core_resources(duckstation-disctool)
