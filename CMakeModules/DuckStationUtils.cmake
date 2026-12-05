# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: CC-BY-NC-ND-4.0 + Packaging Restriction
#
# NOTE: In addition to the terms of CC-BY-NC-ND-4.0, you may not use this file to create
# packages or build recipes without explicit permission from the copyright holder.

include(CheckSourceCompiles)

function(disable_compiler_warnings_for_target target)
  target_compile_options(${target} PRIVATE "-w")
endfunction()

function(detect_operating_system)
  message(STATUS "CMake Version: ${CMAKE_VERSION}")
  message(STATUS "CMake System Name: ${CMAKE_SYSTEM_NAME}")

  # LINUX wasn't added until CMake 3.25.
  if (CMAKE_VERSION VERSION_LESS 3.25.0 AND CMAKE_SYSTEM_NAME MATCHES "Linux")
    # Have to make it visible in this scope as well for below.
    set(LINUX TRUE PARENT_SCOPE)
    set(LINUX TRUE)
  endif()

  if(WIN32)
    message(FATAL_ERROR "Building for Windows with CMake is not supported. "
                        "Open the solution file with Visual Studio.")
  elseif(APPLE AND NOT IOS)
    message(STATUS "Building for MacOS.")
  elseif(LINUX)
    message(STATUS "Building for Linux.")
  elseif(BSD)
    message(STATUS "Building for *BSD.")
  else()
    message(FATAL_ERROR "Unsupported platform.")
  endif()
endfunction()

function(detect_compiler)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
      set(COMPILER_CLANG TRUE PARENT_SCOPE)
      set(IS_SUPPORTED_COMPILER TRUE PARENT_SCOPE)
      message(STATUS "Building with Clang/LLVM.")
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      set(COMPILER_GCC TRUE PARENT_SCOPE)
      set(IS_SUPPORTED_COMPILER FALSE PARENT_SCOPE)
      message(STATUS "Building with GNU GCC.")
    else()
      message(FATAL_ERROR "Unknown compiler: ${CMAKE_CXX_COMPILER_ID}")
    endif()
endfunction()

function(detect_architecture)
  if(APPLE AND NOT "${CMAKE_OSX_ARCHITECTURES}" STREQUAL "")
    # Universal binaries.
    if("x86_64" IN_LIST CMAKE_OSX_ARCHITECTURES)
      message(STATUS "Building x86_64 MacOS binaries.")
      set(CPU_ARCH_X64 TRUE PARENT_SCOPE)
      set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Xarch_x86_64 -msse4.1" PARENT_SCOPE)
      set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Xarch_x86_64 -msse4.1" PARENT_SCOPE)
    endif()
    if("arm64" IN_LIST CMAKE_OSX_ARCHITECTURES)
      message(STATUS "Building ARM64 MacOS binaries.")
      set(CPU_ARCH_ARM64 TRUE PARENT_SCOPE)
    endif()
  elseif(("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "x86_64" OR "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "amd64" OR
          "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "AMD64" OR "${CMAKE_OSX_ARCHITECTURES}" STREQUAL "x86_64") AND
         CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(STATUS "Building x86_64 binaries.")
    set(CPU_ARCH_X64 TRUE PARENT_SCOPE)
    if(NOT DISABLE_SSE4)
      set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -msse4.1" PARENT_SCOPE)
      set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -msse4.1" PARENT_SCOPE)
    endif()
  elseif(("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "aarch64" OR "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "arm64") AND
         CMAKE_SIZEOF_VOID_P EQUAL 8) # Might have an A64 kernel, e.g. Raspbian.
    message(STATUS "Building ARM64 binaries.")
    set(CPU_ARCH_ARM64 TRUE PARENT_SCOPE)
  elseif("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "arm" OR "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "armv7-a" OR
         "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "armv7l" OR
         (("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "aarch64" OR "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "arm64")
          AND CMAKE_SIZEOF_VOID_P EQUAL 4))
    message(STATUS "Building ARM32 binaries.")
    set(CPU_ARCH_ARM32 TRUE PARENT_SCOPE)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -marm -march=armv7-a -mfpu=neon-vfpv4" PARENT_SCOPE)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -marm -march=armv7-a -mfpu=neon-vfpv4" PARENT_SCOPE)
  elseif("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "riscv64")
    message(STATUS "Building RISC-V 64 binaries.")
    set(CPU_ARCH_RISCV64 TRUE PARENT_SCOPE)

    # Don't want function calls for atomics.
    if(COMPILER_GCC)
      set(EXTRA_CFLAGS "${EXTRA_CFLAGS} -finline-atomics")

      # Still need this, apparently.
      link_libraries("-latomic")
    endif()

    if(NOT "${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
      # Frame pointers generate an annoying amount of code on leaf functions.
      set(EXTRA_CFLAGS "${EXTRA_CFLAGS} -fomit-frame-pointer")
    endif()

    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${EXTRA_CFLAGS}" PARENT_SCOPE)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${EXTRA_CFLAGS}" PARENT_SCOPE)
  else()
    message(FATAL_ERROR "Unknown system processor: ${CMAKE_SYSTEM_PROCESSOR}")
  endif()
endfunction()

function(detect_page_size)
  # This is only needed for ARM64, or if the user hasn't overridden it explicitly.
  # For universal Apple builds, we use preprocessor macros to determine page size.
  # Similar for Windows, except it's always 4KB.
  if(NOT CPU_ARCH_ARM64 OR NOT LINUX)
    unset(HOST_PAGE_SIZE CACHE)
    unset(HOST_PAGE_SIZE PARENT_SCOPE)
    unset(HOST_MIN_PAGE_SIZE CACHE)
    unset(HOST_MIN_PAGE_SIZE PARENT_SCOPE)
    unset(HOST_MAX_PAGE_SIZE CACHE)
    unset(HOST_MAX_PAGE_SIZE PARENT_SCOPE)
    return()
  elseif(DEFINED HOST_PAGE_SIZE)
    return()
  endif()

  if(DEFINED HOST_MIN_PAGE_SIZE OR DEFINED HOST_MAX_PAGE_SIZE)
    if(NOT DEFINED HOST_MIN_PAGE_SIZE OR NOT DEFINED HOST_MAX_PAGE_SIZE)
      message(FATAL_ERROR "Both HOST_MIN_PAGE_SIZE and HOST_MAX_PAGE_SIZE must be defined.")
    endif()
    return()
  endif()

  if(CMAKE_CROSSCOMPILING)
    message(WARNING "Cross-compiling and can't determine page size, assuming default.")
    return()
  endif()

  message(STATUS "Determining host page size")
  set(detect_page_size_file ${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/CMakeTmp/src.c)
  file(WRITE ${detect_page_size_file} "
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main() {
  int res = sysconf(_SC_PAGESIZE);
  printf(\"%d\", res);
  return (res > 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}")
  try_run(
    detect_page_size_run_result
    detect_page_size_compile_result
    ${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}
    ${detect_page_size_file}
    RUN_OUTPUT_VARIABLE detect_page_size_output)
  if(NOT detect_page_size_compile_result OR NOT detect_page_size_run_result EQUAL 0)
    message(FATAL_ERROR "Could not determine host page size.")
  else()
    message(STATUS "Host page size: ${detect_page_size_output}")
    set(HOST_PAGE_SIZE ${detect_page_size_output} CACHE STRING "Reported host page size")
  endif()
endfunction()

function(detect_cache_line_size)
  # This is only needed for ARM64, or if the user hasn't overridden it explicitly.
  if(NOT CPU_ARCH_ARM64 OR HOST_CACHE_LINE_SIZE)
    unset(HOST_CACHE_LINE_SIZE CACHE)
    unset(HOST_CACHE_LINE_SIZE PARENT_SCOPE)
    return()
  endif()

  if(NOT LINUX)
    # For universal Apple builds, we use preprocessor macros to determine page size.
    # Similar for Windows, except it's always 64 bytes.
    return()
  endif()

  if(CMAKE_CROSSCOMPILING)
    message(WARNING "Cross-compiling and can't determine cache line size, assuming default.")
    return()
  endif()

  message(STATUS "Determining host cache line size")
  set(detect_cache_line_size_file ${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/CMakeTmp/src.c)
  file(WRITE ${detect_cache_line_size_file} "
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main() {
  int l1i = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
  int l1d = sysconf(_SC_LEVEL1_ICACHE_LINESIZE);
  int res = (l1i > l1d) ? l1i : l1d;
  for (int index = 0; index < 16; index++) {
    char buf[128];
    snprintf(buf, sizeof(buf), \"/sys/devices/system/cpu/cpu0/cache/index%d/coherency_line_size\", index);
    FILE* fp = fopen(buf, \"rb\");
    if (!fp)
      break;
    fread(buf, sizeof(buf), 1, fp);
    fclose(fp);
    int val = atoi(buf);
    res = (val > res) ? val : res;
  }
  printf(\"%d\", res);
  return (res > 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}")
  try_run(
    detect_cache_line_size_run_result
    detect_cache_line_size_compile_result
    ${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}
    ${detect_cache_line_size_file}
    RUN_OUTPUT_VARIABLE detect_cache_line_size_output)
  if(NOT detect_cache_line_size_compile_result OR NOT detect_cache_line_size_run_result EQUAL 0)
    message(FATAL_ERROR "Could not determine host cache line size.")
  else()
    message(STATUS "Host cache line size: ${detect_cache_line_size_output}")
    set(HOST_CACHE_LINE_SIZE ${detect_cache_line_size_output} CACHE STRING "Reported host cache line size")
  endif()
endfunction()

function(get_scm_version)
  if(SCM_VERSION)
    return()
  endif()

  find_package(Git)
  if(EXISTS "${PROJECT_SOURCE_DIR}/.git" AND GIT_FOUND)
    execute_process(
      COMMAND ${GIT_EXECUTABLE} describe --dirty
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
      OUTPUT_VARIABLE LOCAL_SCM_VERSION
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
  endif()
  if(NOT LOCAL_SCM_VERSION)
    set(SCM_VERSION "unknown" PARENT_SCOPE)
  else()
    set(SCM_VERSION ${LOCAL_SCM_VERSION} PARENT_SCOPE)
  endif()
endfunction()

function(add_debug_symbol_flag var)
  # CMake's regex engine is missing so many features...
  set(value "${${var}}")
  if (NOT " ${value} " MATCHES " -g[1-3]? ")
    message(STATUS "Adding -g1 to ${var}.")
    set(${var} "${value} -g1" PARENT_SCOPE)
  endif()
endfunction()

function(check_cpp_feature MACRO MINIMUM_VALUE)
  set(CACHE_VAR "CHECK_CPP_FEATURE_${MACRO}")
  if(NOT DEFINED ${CACHE_VAR})
    # Create a small source code snippet that fails to compile if the feature is not available.
    set(TEMP_FILE "${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/CMakeTmp/src.cpp")
    file(WRITE "${TEMP_FILE}" "#include <version>
#if !defined(${MACRO}) || ${MACRO} < ${MINIMUM_VALUE}L
#error Missing feature
#endif
    ")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    try_compile(HAS_FEATURE
      ${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY} "${TEMP_FILE}"
      CXX_STANDARD 23
      CXX_STANDARD_REQUIRED TRUE
    )
    set(${CACHE_VAR} ${HAS_FEATURE} CACHE INTERNAL "Cached feature test result for ${MACRO}")
  endif()
  if(NOT HAS_FEATURE)
    message(FATAL_ERROR "${MACRO} is not supported by your compiler, at least ${MINIMUM_VALUE} is required.")
  endif()
endfunction()

function(check_cpp_attribute ATTRIBUTE MINIMUM_VALUE)
  set(CACHE_VAR "CHECK_CPP_ATTRIBUTE_${MACRO}")
  if(NOT DEFINED ${CACHE_VAR})
    set(TEMP_FILE "${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/CMakeTmp/src.cpp")
    file(WRITE "${TEMP_FILE}" "#include <version>
#if !defined(__has_cpp_attribute) || __has_cpp_attribute(${ATTRIBUTE}) < ${MINIMUM_VALUE}L
#error Missing feature
#endif
    ")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    try_compile(HAS_FEATURE
      ${CMAKE_BINARY_DIR}${CMAKE_FILES_DIRECTORY} "${TEMP_FILE}"
      CXX_STANDARD 23
      CXX_STANDARD_REQUIRED TRUE
    )
    set(${CACHE_VAR} ${HAS_FEATURE} CACHE INTERNAL "Cached attribute test result for ${MACRO}")
  endif()
  if(NOT HAS_FEATURE)
    message(FATAL_ERROR "${ATTRIBUTE} is not supported by your compiler, at least ${MINIMUM_VALUE} is required.")
  endif()
endfunction()

if(APPLE)
  function(add_metal_sources target sources library_name metal_std)
    set(air_files)
    set(compile_flags -std=${metal_std} -ffast-math)
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
      list(APPEND compile_flags -mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET})
    endif()

    foreach(source IN LISTS sources)
      get_filename_component(source_name ${source} NAME)
      set(air_file ${CMAKE_CURRENT_BINARY_DIR}/${library_name}/${source_name}.air)
      list(APPEND air_files ${air_file})

      add_custom_command(
        OUTPUT ${air_file}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/${library_name}
        COMMAND xcrun metal ${compile_flags} -o ${air_file} -c ${source}
        DEPENDS ${source}
        COMMENT "Compiling Metal shader ${source_name}"
      )
    endforeach()

    set(metallib_filename "${library_name}.metallib")
    set(metallib_path "${CMAKE_CURRENT_BINARY_DIR}/${metallib_filename}")

    add_custom_command(
      OUTPUT ${metallib_path}
      COMMAND xcrun metallib -o ${metallib_path} ${air_files}
      DEPENDS ${air_files}
      COMMENT "Linking Metal library ${metallib_filename}"
    )

    target_sources(${target} PRIVATE ${metallib_path})
    if(BUILD_MACOS_BUNDLE)
      set_source_files_properties(${metallib_path} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    else()
      set(RESOURCES_DIRECTORY "$<TARGET_FILE_DIR:${target}>/resources")
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${RESOURCES_DIRECTORY}"
      )
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${metallib_path}" "${RESOURCES_DIRECTORY}/${metallib_filename}"
      )
    endif()
  endfunction()
endif()

function(add_resources TARGET DEST_SUBDIR SOURCE_DIR)
  # Outside of bundles, all targets share the same resources directory, so only create the copy rules once.
  if(NOT BUILD_MACOS_BUNDLE AND TARGET duckstation-resources)
    add_dependencies(${TARGET} duckstation-resources)
    return()
  endif()

  # Recursively find all files in the source directory
  file(GLOB_RECURSE SOURCE_FILES CONFIGURE_DEPENDS "${SOURCE_DIR}/*")

  foreach(SOURCE_FILE IN LISTS SOURCE_FILES)
    # Skip directories
    if(IS_DIRECTORY "${SOURCE_FILE}")
      continue()
    endif()

    # Get the path relative to SOURCE_DIR
    file(RELATIVE_PATH REL_PATH "${SOURCE_DIR}" "${SOURCE_FILE}")

    # Get the subdirectory portion (if any)
    get_filename_component(REL_SUBDIR "${REL_PATH}" DIRECTORY)

    if(BUILD_MACOS_BUNDLE)
      # On macOS, add as source with MACOSX_PACKAGE_LOCATION
      target_sources(${TARGET} PRIVATE "${SOURCE_FILE}")
      if(REL_SUBDIR)
        set_source_files_properties("${SOURCE_FILE}" PROPERTIES
          MACOSX_PACKAGE_LOCATION "Resources/${REL_SUBDIR}")
      else()
        set_source_files_properties("${SOURCE_FILE}" PROPERTIES
          MACOSX_PACKAGE_LOCATION "Resources")
      endif()
    else()
      # On other platforms, use custom command to copy files
      set(DEST_PATH "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${DEST_SUBDIR}/${REL_PATH}")
      add_custom_command(OUTPUT "${DEST_PATH}"
        COMMAND ${CMAKE_COMMAND} -E copy "${SOURCE_FILE}" "${DEST_PATH}"
        DEPENDS "${SOURCE_FILE}"
        VERBATIM)
      list(APPEND DEST_FILES "${DEST_PATH}")
    endif()
  endforeach()

  if(NOT BUILD_MACOS_BUNDLE)
    add_custom_target(duckstation-resources ALL DEPENDS ${DEST_FILES})
    add_dependencies(${TARGET} duckstation-resources)
  endif()
endfunction()

function(add_runtime_libraries TARGET)
  unset(LIBRARY_SOURCES)
  unset(LIBRARY_RPATHS)
  foreach(NAME IN LISTS ARGN)
    get_target_property(dyn_lib_path   ${NAME} IMPORTED_LOCATION_RELEASE)
    get_target_property(dyn_lib_soname ${NAME} IMPORTED_SONAME_RELEASE)
    if(dyn_lib_soname)
      string(REPLACE "@rpath/" "" dyn_lib_soname_filename "${dyn_lib_soname}")
      get_filename_component(dyn_lib_dir "${dyn_lib_path}" DIRECTORY)
      set(dyn_lib_major_path "${dyn_lib_dir}/${dyn_lib_soname_filename}")
      if(EXISTS "${dyn_lib_major_path}")
        set(dyn_lib_path "${dyn_lib_major_path}")
      else()
        message(WARNING "Could not find major-versioned symlink for ${NAME}.")
      endif()
    else()
      message(FATAL_ERROR "Could not find ${NAME}.")
    endif()

    get_filename_component(dyn_lib_dir "${dyn_lib_path}" DIRECTORY)

    if(BUILD_MACOS_BUNDLE)
      # For normal macOS bundle generators, put the dylib into Contents/Frameworks.
      message(STATUS "Bundling imported library ${dyn_lib_soname}")
      target_sources(${TARGET} PRIVATE "${dyn_lib_path}")
      set_source_files_properties(
        "${dyn_lib_path}"
        PROPERTIES MACOSX_PACKAGE_LOCATION Frameworks
      )
    else()
      # Linux, and macOS when using the Xcode generator/not using bundles.
      if(LINUX)
        get_origin_relative_path(dyn_lib_dir "${dyn_lib_dir}")
      endif()
      list(APPEND LIBRARY_RPATHS "${dyn_lib_dir}")
    endif()
  endforeach()

  # Add the required library directories to the target's existing
  # build RPATH, without adding duplicate entries.
  # Linux is built with the install RPATH, see the top-level CMakeLists.txt.
  if(LINUX)
    set(rpath_property INSTALL_RPATH)
  else()
    set(rpath_property BUILD_RPATH)
  endif()
  if(LIBRARY_RPATHS)
    get_target_property(existing_rpath ${TARGET} ${rpath_property})
    if(NOT existing_rpath)
      set(existing_rpath "")
    endif()

    list(APPEND existing_rpath ${LIBRARY_RPATHS})
    list(REMOVE_DUPLICATES existing_rpath)
    set_target_properties(
      ${TARGET}
      PROPERTIES ${rpath_property} "${existing_rpath}"
    )
  endif()
endfunction()

# Returns an RPATH entry for DIR that is relative to the directory binaries are written to.
function(get_origin_relative_path OUTVAR DIR)
  # $ORIGIN is the real location of the binary, so symlinks have to be resolved first.
  file(MAKE_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
  file(REAL_PATH "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}" binary_dir)
  file(REAL_PATH "${DIR}" real_dir)
  file(RELATIVE_PATH relative_dir "${binary_dir}" "${real_dir}")
  set(${OUTVAR} "$ORIGIN/${relative_dir}" PARENT_SCOPE)
endfunction()

# Compiles a .qrc file to a binary .rcc file, without embedding file modification times.
function(add_binary_resources TARGET QRC_FILE OUTPUT_FILE)
  get_filename_component(qrc_path "${QRC_FILE}" ABSOLUTE)
  get_filename_component(qrc_dir "${qrc_path}" DIRECTORY)

  # Pick up the files listed in the .qrc as dependencies, re-running CMake if the list changes.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${qrc_path}")
  file(READ "${qrc_path}" qrc_contents)
  string(REGEX MATCHALL "<file[^>]*>[^<]+</file>" qrc_entries "${qrc_contents}")
  set(qrc_depends)
  foreach(entry IN LISTS qrc_entries)
    string(REGEX REPLACE "<file[^>]*>([^<]+)</file>" "\\1" entry "${entry}")
    list(APPEND qrc_depends "${qrc_dir}/${entry}")
  endforeach()

  # rcc stamps every entry with the mtime of its source file, i.e. the checkout time.
  # Pin it to the commit date instead, unless the caller has already provided a date.
  set(source_date "$ENV{SOURCE_DATE_EPOCH}")
  if(NOT source_date)
    find_package(Git)
    if(EXISTS "${PROJECT_SOURCE_DIR}/.git" AND GIT_FOUND)
      execute_process(
        COMMAND ${GIT_EXECUTABLE} log -1 --format=%ct
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        OUTPUT_VARIABLE source_date
        OUTPUT_STRIP_TRAILING_WHITESPACE
      )
    endif()
  endif()
  set(rcc_env)
  if(source_date)
    set(rcc_env "${CMAKE_COMMAND}" -E env "SOURCE_DATE_EPOCH=${source_date}")
  endif()

  get_filename_component(output_dir "${OUTPUT_FILE}" DIRECTORY)
  add_custom_command(OUTPUT "${OUTPUT_FILE}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${output_dir}"
    COMMAND ${rcc_env} "$<TARGET_FILE:Qt6::rcc>" -no-compress --binary --name ${TARGET} --output "${OUTPUT_FILE}" "${qrc_path}"
    DEPENDS Qt6::rcc "${qrc_path}" ${qrc_depends}
    VERBATIM)
  add_custom_target(${TARGET} ALL DEPENDS "${OUTPUT_FILE}")
endfunction()
