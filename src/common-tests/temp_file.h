// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "common/file_system.h"
#include "common/path.h"

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

/// Generates a unique path in the working directory, and deletes the file when it goes out of scope.
/// The file is not left open, use Open() if a handle is needed.
class TempFile
{
public:
  explicit TempFile(std::string_view name, std::string_view extension = {})
  {
    if (!FileSystem::OpenTemporaryManagedCFile(Path::Combine(FileSystem::GetWorkingDirectory(), name), &m_temp_path))
      return;

    m_path = m_temp_path;
    if (!extension.empty())
      m_path.append(".").append(extension);
  }

  ~TempFile()
  {
    m_fp.reset();
    if (m_temp_path.empty())
      return;

    FileSystem::DeleteFile(m_temp_path.c_str());
    if (m_path != m_temp_path)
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
  std::string m_temp_path;
  std::string m_path;
  FileSystem::ManagedCFilePtr m_fp;
};
