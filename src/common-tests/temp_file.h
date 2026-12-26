// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "common/file_system.h"
#include "common/path.h"

#ifdef _WIN32
#include "common/string_util.h"

#include <direct.h>
#include <process.h>
#endif

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

/// Owns a newly created directory. Callers remove their files before it goes out of scope.
class TempDirectory
{
public:
  TempDirectory()
  {
#ifdef _WIN32
    static unsigned s_counter = 0;
    m_path = ::testing::TempDir() + "duckstation_test_" + std::to_string(_getpid()) + "_" + std::to_string(s_counter++);
    if (_wmkdir(StringUtil::UTF8StringToWideString(m_path).c_str()) != 0)
      m_path.clear();
#else
    m_path = ::testing::TempDir() + "duckstation_test_XXXXXX";
    if (!mkdtemp(m_path.data()))
      m_path.clear();
#endif
  }

  ~TempDirectory()
  {
    if (!m_path.empty())
      FileSystem::DeleteDirectory(m_path.c_str());
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;

  bool IsValid() const { return !m_path.empty(); }
  const std::string& GetPath() const { return m_path; }

private:
  std::string m_path;
};

/// Generates a path in a new temporary directory, and deletes the file when it goes out of scope.
/// The file is not created, use Open() or write to the path.
class TempFile
{
public:
  explicit TempFile(std::string_view name, std::string_view extension = {})
  {
    if (!m_directory.IsValid())
      return;

    m_path = Path::Combine(m_directory.GetPath(), name);
    if (!extension.empty())
      m_path.append(".").append(extension);
  }

  ~TempFile()
  {
    m_fp.reset();
    if (!m_path.empty())
      FileSystem::DeleteFile(m_path.c_str());
  }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  bool IsValid() const { return !m_path.empty(); }
  const std::string& GetPath() const { return m_path; }
  std::FILE* GetFile() const { return m_fp.get(); }

  /// Closes any existing handle first. The file is shareable, otherwise GetContents() would fail on Windows.
  bool Open(const char* mode)
  {
    m_fp.reset();
    m_fp = FileSystem::OpenManagedSharedCFile(m_path.c_str(), mode, FileSystem::FileShareMode::DenyNone);
    return static_cast<bool>(m_fp);
  }

  /// Uses a second handle, so only sees what has been flushed.
  std::optional<std::string> GetContents() const
  {
    const auto fp = FileSystem::OpenManagedSharedCFile(m_path.c_str(), "rb", FileSystem::FileShareMode::DenyNone);
    return fp ? FileSystem::ReadFileToString(fp.get()) : std::nullopt;
  }

private:
  TempDirectory m_directory;
  std::string m_path;
  FileSystem::ManagedCFilePtr m_fp;
};
