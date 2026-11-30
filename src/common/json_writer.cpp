// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "json_writer.h"
#include "assert.h"
#include "error.h"
#include "small_string.h"

#include <algorithm>
#include <cerrno>
#include <cmath>

JSONFileWriter::JSONFileWriter() : m_fp(nullptr), m_good(false)
{
}

JSONFileWriter::JSONFileWriter(std::FILE* fp) : m_fp(fp), m_good(fp != nullptr)
{
}

JSONFileWriter::JSONFileWriter(JSONFileWriter&& move)
  : m_fp(move.m_fp), m_depth(move.m_depth), m_good(move.m_good), m_needs_comma(move.m_needs_comma)
{
  move.m_fp = nullptr;
  move.m_depth = 0;
  move.m_good = false;
  move.m_needs_comma = false;
}

JSONFileWriter& JSONFileWriter::operator=(JSONFileWriter&& move)
{
  m_fp = move.m_fp;
  m_depth = move.m_depth;
  m_good = move.m_good;
  m_needs_comma = move.m_needs_comma;

  move.m_fp = nullptr;
  move.m_depth = 0;
  move.m_good = false;
  move.m_needs_comma = false;

  return *this;
}

bool JSONFileWriter::Write(const void* buf, size_t size)
{
  // fwrite() returns zero for empty writes, which isn't an error
  return (m_good = (m_good && (size == 0 || std::fwrite(buf, size, 1, m_fp) == 1)));
}

bool JSONFileWriter::Write(std::string_view str)
{
  return Write(str.data(), str.size());
}

void JSONFileWriter::WriteEscaped(std::string_view str)
{
  Write("\"");

  size_t run_start = 0;
  for (size_t i = 0; i < str.size(); i++)
  {
    const u8 ch = static_cast<u8>(str[i]);
    if (ch >= 0x20 && ch != '"' && ch != '\\') [[likely]]
      continue;

    Write(str.substr(run_start, i - run_start));
    run_start = i + 1;

    switch (ch)
    {
      case '"':
        Write("\\\"");
        break;
      case '\\':
        Write("\\\\");
        break;
      case '\n':
        Write("\\n");
        break;
      case '\r':
        Write("\\r");
        break;
      case '\t':
        Write("\\t");
        break;
      default:
        Write(TinyString::from_format("\\u{:04x}", ch).view());
        break;
    }
  }

  Write(str.substr(run_start));
  Write("\"");
}

void JSONFileWriter::BeginValue()
{
  if (m_needs_comma)
    Write(",");
}

void JSONFileWriter::EndValue()
{
  m_needs_comma = (m_depth > 0);
  if (!m_needs_comma)
    Write("\n");
}

void JSONFileWriter::StartContainer(char ch)
{
  BeginValue();
  Write(&ch, 1);
  m_depth++;
  m_needs_comma = false;
}

void JSONFileWriter::EndContainer(char ch)
{
  DebugAssert(m_depth > 0);
  Write(&ch, 1);
  m_depth--;
  EndValue();
}

void JSONFileWriter::RawValue(std::string_view value)
{
  BeginValue();
  Write(value);
  EndValue();
}

void JSONFileWriter::StartObject()
{
  StartContainer('{');
}

void JSONFileWriter::EndObject()
{
  EndContainer('}');
}

void JSONFileWriter::StartArray()
{
  StartContainer('[');
}

void JSONFileWriter::EndArray()
{
  EndContainer(']');
}

void JSONFileWriter::Key(std::string_view key)
{
  BeginValue();
  WriteEscaped(key);
  Write(":");
  m_needs_comma = false;
}

void JSONFileWriter::String(std::string_view value)
{
  BeginValue();
  WriteEscaped(value);
  EndValue();
}

void JSONFileWriter::UInt(u64 value)
{
  RawValue(TinyString::from_format("{}", value).view());
}

void JSONFileWriter::Int(s64 value)
{
  RawValue(TinyString::from_format("{}", value).view());
}

void JSONFileWriter::Double(double value)
{
  if (std::isfinite(value))
    RawValue(TinyString::from_format("{}", value).view());
  else
    Null();
}

void JSONFileWriter::Bool(bool value)
{
  RawValue(value ? "true" : "false");
}

void JSONFileWriter::Null()
{
  RawValue("null");
}

void JSONFileWriter::Hex(const void* data, size_t size)
{
  static constexpr size_t CHUNK_SIZE = 127;

  BeginValue();
  Write("\"");

  // data can be large, so don't convert it all at once
  SmallString str;
  const u8* bytes = static_cast<const u8*>(data);
  while (size > 0 && m_good)
  {
    const size_t chunk_size = std::min(size, CHUNK_SIZE);
    str.clear();
    str.append_hex(bytes, chunk_size);
    Write(str.view());
    bytes += chunk_size;
    size -= chunk_size;
  }

  Write("\"");
  EndValue();
}

void JSONFileWriter::VFormat(fmt::string_view fmt, fmt::format_args args)
{
  SmallString str;
  str.vformat(fmt, args);
  String(str.view());
}

bool JSONFileWriter::Flush(Error* error)
{
  if (!m_good)
  {
    Error::SetStringView(error, "Write error previously occurred.");
    return false;
  }

  if (!(m_good = (std::fflush(m_fp) == 0)))
  {
    Error::SetErrno(error, "fflush() failed: ", errno);
    return false;
  }

  return true;
}
