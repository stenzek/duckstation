# SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

# Match the version used by CI, older versions are not tested. AppleClang uses different version numbers.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 22)
  message(FATAL_ERROR "Clang 22 or newer is required, found ${CMAKE_CXX_COMPILER_VERSION}.")
endif()

# Use C++23 and C17.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

# C++ feature checks. Some Linux environments are incomplete.
check_cpp_feature("__cpp_structured_bindings" 201606)
check_cpp_feature("__cpp_constinit" 201907)
check_cpp_feature("__cpp_designated_initializers" 201707)
check_cpp_feature("__cpp_using_enum" 201907)
check_cpp_feature("__cpp_lib_bit_cast" 201806)
check_cpp_feature("__cpp_lib_bitops" 201907)
check_cpp_feature("__cpp_lib_int_pow2" 202002)
check_cpp_feature("__cpp_lib_starts_ends_with" 201711)
check_cpp_attribute("likely" 201803)
check_cpp_attribute("unlikely" 201803)
check_cpp_attribute("no_unique_address" 201803)
