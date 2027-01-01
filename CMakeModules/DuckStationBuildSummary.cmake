# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

message(STATUS "Build Type: ${CMAKE_BUILD_TYPE}")
string(TOUPPER "${CMAKE_BUILD_TYPE}" CMAKE_BUILD_TYPE_UPPER)
message(STATUS "C Flags: ${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_${CMAKE_BUILD_TYPE_UPPER}}")
message(STATUS "CXX Flags: ${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${CMAKE_BUILD_TYPE_UPPER}}")
message(STATUS "Linker Flags: ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_EXE_LINKER_FLAGS_${CMAKE_BUILD_TYPE_UPPER}}")

if(ENABLE_OPENGL)
  message(STATUS "Building with OpenGL support.")
endif()
if(ENABLE_VULKAN)
  message(STATUS "Building with Vulkan support.")
endif()

if(BUILD_DISCTOOL)
  message(STATUS "[Extra] Building disc tool.")
endif()
if(BUILD_REGTEST)
  message(STATUS "[Extra] Building RegTest frontend.")
endif()
if(BUILD_TESTS)
  message(STATUS "[Extra] Building unit tests.")
endif()
if(ENABLE_PGXP_TRACING)
  message(STATUS "[Extra] Building with PGXP tracing.")
endif()
if(ENABLE_PGXP_LOOKUP_MARKERS)
  message(STATUS "[Extra] Building with PGXP lookup markers.")
endif()

# Refuse to build in hostile package environments. The code and build script licenses do not allow for
# packages, and I'm sick of dealing with people complaining about things broken by packagers, and then
# being attacked by package maintainers who violate their distribution's codes of conduct. Attempts to
# request removal of these packages have been unsuccessful, so we have to resort to this.
# NOTE: You do NOT have permission to distribute build scripts or patches that modify the build system
# without explicit permission from the copyright holder.
# DuckStation's code is public so it can be audited and learned from. Not to repackage.
# This is why we can't have nice things.
if(EXISTS /etc/os-release)
  file(READ /etc/os-release OS_RELEASE_CONTENT)
  if(OS_RELEASE_CONTENT MATCHES "ID=arch" OR OS_RELEASE_CONTENT MATCHES "ID_LIKE=arch" OR OS_RELEASE_CONTENT MATCHES "ID=nixos")
    message(FATAL_ERROR "Unsupported environment.")
  endif()
endif()
if(DEFINED ENV{NIX_BUILD_TOP} OR DEFINED ENV{NIX_STORE} OR DEFINED ENV{IN_NIX_SHELL} OR EXISTS "/etc/NIXOS")
  message(FATAL_ERROR "Unsupported environment.")
endif()

if(DEFINED HOST_MIN_PAGE_SIZE AND DEFINED HOST_MAX_PAGE_SIZE)
  message(STATUS "Building with a dynamic page size of ${HOST_MIN_PAGE_SIZE} - ${HOST_MAX_PAGE_SIZE} bytes.")
elseif(DEFINED HOST_PAGE_SIZE)
  message(STATUS "Building with detected page size of ${HOST_PAGE_SIZE}")
endif()
if(DEFINED HOST_CACHE_LINE_SIZE)
  message(STATUS "Building with detected cache line size of ${HOST_CACHE_LINE_SIZE}")
endif()

if(NOT IS_SUPPORTED_COMPILER)
  message(WARNING "You are not compiling DuckStation with a supported compiler, and it may not even build "
                  "successfully. DuckStation only supports the Clang compiler. No support will be provided,"
                  "continue at your own risk.")
endif()

if(CPU_ARCH_X64 AND DISABLE_SSE4)
  message(WARNING "SSE4 instructions are disabled, which will result in reduced performance. You should not "
                  "enable this option unless you have a pre-2008 CPU.")
endif()

if(DISABLE_SIMD)
  message(WARNING "SIMD code paths are disabled, which will result in SIGNIFICANTLY reduced performance. This "
                  "option is only intended for testing the scalar fallback code paths.")
endif()

if(SIMULATE_ARM64_RECOMPILER OR SIMULATE_RISCV64_RECOMPILER)
  message(WARNING "The CPU recompiler is being simulated, which will result in SIGNIFICANTLY reduced performance. "
                  "This option is only intended for testing the recompiler for other architectures.")
endif()

if(DISABLE_PCH)
  message(WARNING "Precompiled headers are disabled, which will significantly increase build times. This "
                  "option is only intended for checking that sources include what they use.")
endif()
