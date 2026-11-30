// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include <fmt/base.h>

#include <cstdio>
#include <string_view>

class Error;

/// Forward-only JSON formatter. Does not own the file, and does not validate that calls are balanced.
/// A newline is written after each top-level value and writing more than one value produces JSONL.
/// Strings must be valid UTF-8. Errors are sticky, use Flush() to check for them once per record.
class JSONFileWriter
{
public:
  JSONFileWriter();
  explicit JSONFileWriter(std::FILE* fp);

  JSONFileWriter(const JSONFileWriter&) = delete;
  JSONFileWriter& operator=(const JSONFileWriter&) = delete;

  JSONFileWriter(JSONFileWriter&& move);
  JSONFileWriter& operator=(JSONFileWriter&& move);

  ALWAYS_INLINE bool HasError() const { return !m_good; }
  ALWAYS_INLINE bool IsGood() const { return m_good; }
  ALWAYS_INLINE bool IsOpen() const { return (m_fp != nullptr); }

  void StartObject();
  void EndObject();
  void StartArray();
  void EndArray();
  void Key(std::string_view key);

  void String(std::string_view value);
  void UInt(u64 value);
  void Int(s64 value);
  void Double(double value); // null if not finite
  void Bool(bool value);
  void Null();

  /// Writes a string containing lowercase hex digits, in memory order.
  void Hex(const void* data, size_t size);

  /// Writes a formatted string, with escaping.
  template<typename... T>
  ALWAYS_INLINE void Format(fmt::format_string<T...> fmt, T&&... args)
  {
    VFormat(fmt.get(), fmt::make_format_args(args...));
  }

  bool Flush(Error* error = nullptr);

private:
  bool Write(const void* buf, size_t size);
  bool Write(std::string_view str);
  void WriteEscaped(std::string_view str);

  void BeginValue();
  void EndValue();
  void StartContainer(char ch);
  void EndContainer(char ch);
  void RawValue(std::string_view value);

  void VFormat(fmt::string_view fmt, fmt::format_args args);

  std::FILE* m_fp;
  u32 m_depth = 0;
  bool m_good;
  bool m_needs_comma = false;
};
