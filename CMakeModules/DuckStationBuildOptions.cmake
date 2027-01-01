# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

# Renderer options.
option(ENABLE_OPENGL "Build with OpenGL renderer" ON)
option(ENABLE_VULKAN "Build with Vulkan renderer" ON)
option(BUILD_DISCTOOL "Build disc investigation tool" OFF)
option(BUILD_REGTEST "Build regression test runner" OFF)
option(BUILD_TESTS "Build unit tests" OFF)
option(DISABLE_SSE4 "Build with SSE4 instructions disabled, reduces performance" OFF)
option(DISABLE_SIMD "Disable explicit SIMD code paths and use scalar fallbacks, for testing" OFF)
option(DISABLE_PCH "Disable precompiled headers, for checking that sources include what they use" OFF)
option(ENABLE_PGXP_TRACING "Build with tracing of PGXP values and vertices, for debugging" OFF)
option(ENABLE_PGXP_LOOKUP_MARKERS "Build with GPU debug markers for PGXP vertex lookups, needs threaded rendering disabled" OFF)
option(SIMULATE_ARM64_RECOMPILER "Simulate the ARM64 CPU recompiler instead of using the x64 recompiler, for testing" OFF)
option(SIMULATE_RISCV64_RECOMPILER "Simulate the RISC-V CPU recompiler instead of using the x64 recompiler, for testing" OFF)

# Architecture which the recompiler generates code for. Same as the host, unless it is being simulated.
if(SIMULATE_ARM64_RECOMPILER OR SIMULATE_RISCV64_RECOMPILER)
  if(NOT LINUX OR NOT CPU_ARCH_X64)
    message(FATAL_ERROR "Simulating the recompiler is only supported on x64 Linux.")
  elseif(SIMULATE_ARM64_RECOMPILER AND SIMULATE_RISCV64_RECOMPILER)
    message(FATAL_ERROR "Only one recompiler can be simulated at a time.")
  endif()
  set(RECOMPILER_ARCH_ARM64 ${SIMULATE_ARM64_RECOMPILER})
  set(RECOMPILER_ARCH_RISCV64 ${SIMULATE_RISCV64_RECOMPILER})
else()
  set(RECOMPILER_ARCH_X64 ${CPU_ARCH_X64})
  set(RECOMPILER_ARCH_ARM32 ${CPU_ARCH_ARM32})
  set(RECOMPILER_ARCH_ARM64 ${CPU_ARCH_ARM64})
  set(RECOMPILER_ARCH_RISCV64 ${CPU_ARCH_RISCV64})
endif()

if(APPLE)
  option(BUILD_MACOS_BUNDLE "Build MacOS application bundles" OFF)
  option(SKIP_POSTPROCESS_BUNDLE "Disable bundle post-processing, including Qt additions" OFF)

  # Cannot have a Xcode and bundle build for now due to code signing.
  if(CMAKE_GENERATOR MATCHES "Xcode" AND BUILD_MACOS_BUNDLE)
    message(FATAL_ERROR "Cannot build bundles when using the Xcode generator")
  endif()
endif()

if(DISABLE_PCH)
  set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
endif()

# Set _DEBUG macro for Debug builds.
set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} -D_DEBUG")
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -D_DEBUG")

# Create the Devel build type based on RelWithDebInfo.
set(CMAKE_C_FLAGS_DEVEL "${CMAKE_C_FLAGS_RELWITHDEBINFO} -D_DEVEL" CACHE STRING "Flags used by the C compiler during DEVEL builds." FORCE)
set(CMAKE_CXX_FLAGS_DEVEL "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} -D_DEVEL" CACHE STRING "Flags used by the CXX compiler during DEVEL builds." FORCE)
set(CMAKE_EXE_LINKER_FLAGS_DEVEL "${CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO}" CACHE STRING "Flags used for the linker during DEVEL builds." FORCE)
set(CMAKE_MODULE_LINKER_FLAGS_DEVEL "${CMAKE_MODULE_LINKER_FLAGS_RELWITHDEBINFO}" CACHE STRING "Flags used by the linker during the creation of modules during DEVEL builds." FORCE)
set(CMAKE_SHARED_LINKER_FLAGS_DEVEL "${CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO}" CACHE STRING "Flags used by the linker during the creation of shared libraries during DEVEL builds." FORCE)
set(CMAKE_STATIC_LINKER_FLAGS_DEVEL "${CMAKE_STATIC_LINKER_FLAGS_RELWITHDEBINFO}" CACHE STRING "Flags used by the linker during the creation of static libraries during DEVEL builds." FORCE)
list(APPEND CMAKE_CONFIGURATION_TYPES "Devel")
mark_as_advanced(CMAKE_C_FLAGS_DEVEL CMAKE_CXX_FLAGS_DEVEL CMAKE_EXE_LINKER_FLAGS_DEVEL CMAKE_MODULE_LINKER_FLAGS_DEVEL CMAKE_SHARED_LINKER_FLAGS_DEVEL CMAKE_STATIC_LINKER_FLAGS_DEVEL)
