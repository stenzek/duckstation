// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "temp_file.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/memmap.h"
#include "common/path.h"
#include "common/scoped_guard.h"

#include <gtest/gtest.h>

#ifdef _WIN32

TEST(FileSystem, GetWin32Path)
{
  ASSERT_EQ(FileSystem::GetWin32Path("test.txt"), L"test.txt");
  ASSERT_EQ(FileSystem::GetWin32Path("D:\\test.txt"), L"\\\\?\\D:\\test.txt");
  ASSERT_EQ(FileSystem::GetWin32Path("C:\\foo"), L"\\\\?\\C:\\foo");
  ASSERT_EQ(FileSystem::GetWin32Path("C:\\foo\\bar\\..\\baz"), L"\\\\?\\C:\\foo\\baz");
  ASSERT_EQ(FileSystem::GetWin32Path("\\\\foo\\bar\\baz"), L"\\\\?\\UNC\\foo\\bar\\baz");
  ASSERT_EQ(FileSystem::GetWin32Path("\\\\foo\\bar\\baz\\sub\\.."), L"\\\\?\\UNC\\foo\\bar\\baz");
  ASSERT_EQ(FileSystem::GetWin32Path("ŻąłóРстуぬねのはen🍪⟑η∏☉ⴤℹ︎∩₲ ₱⟑♰⫳🐱"), L"ŻąłóРстуぬねのはen🍪⟑η∏☉ⴤℹ︎∩₲ ₱⟑♰⫳🐱");
  ASSERT_EQ(FileSystem::GetWin32Path("C:\\ŻąłóРстуぬねのはen🍪⟑η∏☉ⴤℹ︎∩₲ ₱⟑♰⫳🐱"),
            L"\\\\?\\C:\\ŻąłóРстуぬねのはen🍪⟑η∏☉ⴤℹ︎∩₲ ₱⟑♰⫳🐱");
  ASSERT_EQ(FileSystem::GetWin32Path("\\\\foo\\bar\\ŻąłóРстуぬねのはen🍪⟑η∏☉ⴤℹ︎∩₲ ₱⟑♰⫳🐱"),
            L"\\\\?\\UNC\\foo\\bar\\ŻąłóРстуぬねのはen🍪⟑η∏☉ⴤℹ︎∩₲ ₱⟑♰⫳🐱");
  ASSERT_EQ(FileSystem::GetWin32Path("C:\\ŻąłóРстуぬね\\のはen🍪\\⟑η∏☉ⴤ\\..\\ℹ︎∩₲ ₱⟑♰⫳🐱"),
            L"\\\\?\\C:\\ŻąłóРстуぬね\\のはen🍪\\ℹ︎∩₲ ₱⟑♰⫳🐱");
  ASSERT_EQ(FileSystem::GetWin32Path("\\\\foo\\bar\\ŻąłóРстуぬねのはen🍪\\⟑η∏☉ⴤ\\..\\ℹ︎∩₲ ₱⟑♰⫳🐱"),
            L"\\\\?\\UNC\\foo\\bar\\ŻąłóРстуぬねのはen🍪\\ℹ︎∩₲ ₱⟑♰⫳🐱");
}

#endif

static std::string GetTestTempBasePath(const char* name)
{
  return Path::Combine(FileSystem::GetWorkingDirectory(), name);
}

TEST(FileSystem, OpenTemporaryCFile)
{
  const std::string base_path = GetTestTempBasePath("duckstation_test_temp");
  std::string temp_path;
  std::FILE* fp = FileSystem::OpenTemporaryCFile(base_path, &temp_path);
  ASSERT_NE(fp, nullptr);

  ScopedGuard cleanup([&temp_path, fp]() {
    std::fclose(fp);
    FileSystem::DeleteFile(temp_path.c_str());
  });

  EXPECT_FALSE(temp_path.empty());
  EXPECT_TRUE(temp_path.starts_with(base_path + "."));
  EXPECT_FALSE(temp_path.ends_with("XXXXXX"));
  EXPECT_TRUE(FileSystem::FileExists(temp_path.c_str()));

  const char test_data[] = "hello";
  EXPECT_EQ(std::fwrite(test_data, 1, sizeof(test_data), fp), sizeof(test_data));
}

TEST(FileSystem, OpenTemporaryManagedCFile)
{
  const std::string base_path = GetTestTempBasePath("duckstation_test_temp_managed");
  std::string temp_path;
  auto fp = FileSystem::OpenTemporaryManagedCFile(base_path, &temp_path);
  ASSERT_NE(fp, nullptr);

  ScopedGuard cleanup([&temp_path]() { FileSystem::DeleteFile(temp_path.c_str()); });

  EXPECT_FALSE(temp_path.empty());
  EXPECT_TRUE(temp_path.starts_with(base_path + "."));
  EXPECT_FALSE(temp_path.ends_with("XXXXXX"));
  EXPECT_TRUE(FileSystem::FileExists(temp_path.c_str()));
}

TEST(FileSystem, OpenTemporaryCFileNullOutPath)
{
  TempDirectory directory;
  ASSERT_TRUE(directory.IsValid());
  const std::string base_path = Path::Combine(directory.GetPath(), "temp");
  std::FILE* fp = FileSystem::OpenTemporaryCFile(base_path, nullptr);
  ASSERT_NE(fp, nullptr);

  std::fclose(fp);

  FileSystem::FindResultsArray files;
  ASSERT_TRUE(FileSystem::FindFiles(directory.GetPath().c_str(), "temp.*", FILESYSTEM_FIND_FILES, &files));
  ASSERT_EQ(files.size(), 1u);
  EXPECT_TRUE(FileSystem::DeleteFile(files.front().FileName.c_str()));
}

TEST(FileSystem, WriteAtomicRenamedFile)
{
  TempFile file("atomic");
  ASSERT_TRUE(file.IsValid());

  // A directory can't be replaced by a file, so this fails when renaming.
  Error error;
  ASSERT_TRUE(FileSystem::CreateDirectory(file.GetPath().c_str(), false));
  EXPECT_FALSE(FileSystem::WriteAtomicRenamedFile(file.GetPath(), "first", 5, &error));
  EXPECT_TRUE(error.IsValid());
  ASSERT_TRUE(FileSystem::DeleteDirectory(file.GetPath().c_str()));

  // The temporary file is left behind when renaming fails.
  FileSystem::FindResultsArray files;
  const std::string directory(Path::GetDirectory(file.GetPath()));
  FileSystem::FindFiles(directory.c_str(), "*", FILESYSTEM_FIND_FILES, &files);
  for (const FILESYSTEM_FIND_DATA& fd : files)
    EXPECT_TRUE(FileSystem::DeleteFile(fd.FileName.c_str()));

  EXPECT_TRUE(FileSystem::WriteAtomicRenamedFile(file.GetPath(), "first", 5));
  EXPECT_EQ(file.GetContents(), "first");
  EXPECT_TRUE(FileSystem::WriteAtomicRenamedFile(file.GetPath(), "second", 6));
  EXPECT_EQ(file.GetContents(), "second");
}

TEST(MappedFile, OpenAndClose)
{
  const TempFile first("first.bin");
  const TempFile second("second.bin");
  const TempFile empty("empty.bin");
  ASSERT_TRUE(first.IsValid() && second.IsValid() && empty.IsValid());

  // Larger than a page, and not a multiple of the page size.
  const std::string first_contents(100001, 'a');
  const std::string second_contents = "second";
  ASSERT_TRUE(FileSystem::WriteStringToFile(first.GetPath().c_str(), first_contents));
  ASSERT_TRUE(FileSystem::WriteStringToFile(second.GetPath().c_str(), second_contents));
  ASSERT_TRUE(FileSystem::WriteStringToFile(empty.GetPath().c_str(), ""));

  const auto get_contents = [](const MappedFile& file) {
    return std::string_view(reinterpret_cast<const char*>(file.GetData()), file.GetSize());
  };

  MappedFile file;
  Error error;
  EXPECT_FALSE(file.IsOpen());
  ASSERT_TRUE(file.Open(first.GetPath().c_str(), &error)) << error.GetDescription();
  EXPECT_TRUE(file.IsOpen());
  EXPECT_EQ(get_contents(file), first_contents);

  // Opening again replaces the previous mapping.
  ASSERT_TRUE(file.Open(second.GetPath().c_str(), &error)) << error.GetDescription();
  EXPECT_EQ(get_contents(file), second_contents);

  file.Close();
  EXPECT_FALSE(file.IsOpen());
  EXPECT_EQ(file.GetSize(), 0u);

  EXPECT_FALSE(file.Open(empty.GetPath().c_str(), &error));
  EXPECT_TRUE(error.IsValid());
  error.Clear();
  EXPECT_FALSE(file.Open((first.GetPath() + ".missing").c_str(), &error));
  EXPECT_TRUE(error.IsValid());
  EXPECT_FALSE(file.IsOpen());
}
