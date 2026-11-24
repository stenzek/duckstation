// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include <span>

class PerfScope
{
public:
  struct SourceLine
  {
    const void* address;
    u32 line;
  };

  constexpr explicit PerfScope(const char* prefix) : m_prefix(prefix) {}
  bool HasPrefix() const { return (m_prefix && m_prefix[0]); }

  void Register(const void* ptr, size_t size, const char* symbol);
  void RegisterPC(const void* ptr, size_t size, u32 pc);
  void RegisterKey(const void* ptr, size_t size, const char* prefix, u64 key);
  void RegisterWithSource(const void* ptr, size_t size, const char* symbol, const char* source_path,
                          std::span<const SourceLine> lines);

private:
  const char* m_prefix;
};
