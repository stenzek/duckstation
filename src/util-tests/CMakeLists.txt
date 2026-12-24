# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: CC-BY-NC-ND-4.0

add_executable(util-tests
  animated_image_tests.cpp
  audio_matrix_decoder_tests.cpp
  cd_image_tests.cpp
  compress_helpers_tests.cpp
  elf_parser_tests.cpp
  symbol_file_tests.cpp
  cue_parser_tests.cpp
  image_tests.cpp
  ini_settings_interface_tests.cpp
  object_archive_tests.cpp
  shiftjis_tests.cpp
  sockets_tests.cpp
  stub_host.cpp
)

target_include_directories(util-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(util-tests PRIVATE util gtest gtest_main)
