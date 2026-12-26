# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

cmake_minimum_required(VERSION 3.27)
project(duckstation C CXX)

# Policy settings.
cmake_policy(SET CMP0069 NEW)
set(CMAKE_POLICY_DEFAULT_CMP0069 NEW)

if(${CMAKE_SOURCE_DIR} STREQUAL ${CMAKE_BINARY_DIR})
  message(FATAL_ERROR "DuckStation does not support in-tree builds. Please make a build directory that is not the source"
                      "directory and generate your CMake project there using either `cmake -B build_directory` or by "
                      "running cmake from the build directory.")
endif()

if(NOT CMAKE_BUILD_TYPE MATCHES "Debug|Devel|MinSizeRel|RelWithDebInfo|Release")
  message(FATAL_ERROR "CMAKE_BUILD_TYPE not set. Please set it first.")
endif()

# Pull in modules.
set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/CMakeModules/")
include(DuckStationUtils)

# Detect system attributes.
detect_operating_system()
detect_compiler()
detect_architecture()
detect_page_size()
detect_cache_line_size()

# Build options. Depends on system attributes.
include(DuckStationBuildOptions)
include(DuckStationDependencies)
include(DuckStationCompilerRequirement)

# Enable PIC on Linux, otherwise the builds do not support ASLR.
# Also force immediate binding of all symbols, glibc and its
# xsave/xrstor on first shared library call is bonkers.
if(LINUX OR BSD)
  include(CheckPIESupported)
  check_pie_supported()
  set(CMAKE_POSITION_INDEPENDENT_CODE TRUE)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-z,now,-z,relro")
endif()

# Force debug symbols for Linux builds.
add_debug_symbol_flag(CMAKE_C_FLAGS_RELEASE)
add_debug_symbol_flag(CMAKE_CXX_FLAGS_RELEASE)

# Warning disables.
if(COMPILER_CLANG OR COMPILER_CLANG_CL OR COMPILER_GCC)
  include(CheckCXXFlag)
  check_cxx_flag(-Wall COMPILER_SUPPORTS_WALL)
  check_cxx_flag(-Wextra COMPILER_SUPPORTS_WEXTRA)
  check_cxx_flag(-Wno-unused-parameter COMPILER_SUPPORTS_UNUSED_PARAMETER)
  check_cxx_flag(-Wno-invalid-offsetof COMPILER_SUPPORTS_OFFSETOF)
endif()

# We don't need exceptions, disable them to save a bit of code size.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-exceptions -fno-rtti")

# Hide symbols by default, the few that need to be exported are marked explicitly.
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

# Let LTO devirtualize calls to classes with a single implementation, e.g. the CPU recompiler.
if(COMPILER_CLANG AND CMAKE_INTERPROCEDURAL_OPTIMIZATION)
  # Match the C++ split LTO setting in C objects. Clang leaves it off for Mach-O
  # even with whole-program vtables enabled.
  if(NOT APPLE)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsplit-lto-unit")
  endif()
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fwhole-program-vtables")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fwhole-program-vtables")
endif()

# Rewrite paths in macros and debug info to fixed names, so that the output does not depend
# on where the source and build directories are located. Helpful for reproducible builds.
# The build directory is mapped last, so it takes precedence when it is inside the source directory.
if("${CMAKE_BUILD_TYPE}" STREQUAL "Release" AND NOT CMAKE_GENERATOR MATCHES "Xcode" AND
   (COMPILER_CLANG OR COMPILER_CLANG_CL OR COMPILER_GCC))
  set(dir_remap_str "-ffile-prefix-map=\"${CMAKE_SOURCE_DIR}\"=/duckstation -ffile-prefix-map=\"${CMAKE_BINARY_DIR}\"=/duckstation/build")
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${dir_remap_str}")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${dir_remap_str}")
endif()

# Write binaries to a seperate directory.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")

# Locate the prebuilt dependencies relative to the binary, instead of using the absolute
# paths that CMake adds to the RUNPATH by default, which leak the source directory.
if(LINUX)
  get_origin_relative_path(deps_rpath "${DEPS_PATH}/lib")
  set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)
  set(CMAKE_INSTALL_RPATH "${deps_rpath}")

  # Use DT_RPATH instead of DT_RUNPATH. dlopen() only searches the RUNPATH of the calling object, so a preloaded
  # library that interposes dlopen() (e.g. NoMachine's libnxegl.so) stops us from finding our own libraries.
  # The executable's RPATH is searched regardless of the caller.
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--disable-new-dtags")
endif()

# Enable large file support on Linux 32-bit platforms.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  add_definitions("-D_FILE_OFFSET_BITS=64")
endif()

# Optional unit tests.
if(BUILD_TESTS)
  enable_testing()
endif()

# Recursively include the source tree.
add_subdirectory(dep)
add_subdirectory(src)

# Output build summary.
include(DuckStationBuildSummary)
