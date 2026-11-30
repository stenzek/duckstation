// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "common/error.h"
#include "common/file_system.h"
#include "common/json_writer.h"
#include "common/path.h"
#include "common/string_util.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

class TempFile
{
public:
  TempFile()
  {
    m_fp = FileSystem::OpenTemporaryManagedCFile(
      Path::Combine(FileSystem::GetWorkingDirectory(), "duckstation_test_json_writer"), &m_path);

    // temporary files aren't shareable on Windows, and GetContents() needs to open it again
    if (m_fp)
      Reopen("w+b");
  }

  ~TempFile()
  {
    m_fp.reset();
    if (!m_path.empty())
      FileSystem::DeleteFile(m_path.c_str());
  }

  std::FILE* GetFile() const { return m_fp.get(); }

  void Reopen(const char* mode)
  {
    m_fp.reset();
    m_fp = FileSystem::OpenManagedSharedCFile(m_path.c_str(), mode, FileSystem::FileShareMode::DenyNone);
  }

  // Uses a second handle, so only sees what has been flushed.
  std::optional<std::string> GetContents() const
  {
    const auto fp = FileSystem::OpenManagedSharedCFile(m_path.c_str(), "rb", FileSystem::FileShareMode::DenyNone);
    return fp ? FileSystem::ReadFileToString(fp.get()) : std::nullopt;
  }

private:
  std::string m_path;
  FileSystem::ManagedCFilePtr m_fp;
};

} // namespace

// Returns everything written by the callback.
template<typename F>
static std::optional<std::string> GetOutput(const F& callback)
{
  TempFile file;
  JSONFileWriter writer(file.GetFile());
  callback(writer);

  Error error;
  EXPECT_TRUE(writer.Flush(&error)) << error.GetDescription();
  EXPECT_TRUE(writer.IsGood());
  EXPECT_FALSE(writer.HasError());
  return file.GetContents();
}

TEST(JSONFileWriter, EmptyContainers)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter&) {}), "");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartObject();
              w.EndObject();
            }),
            "{}\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartArray();
              w.EndArray();
            }),
            "[]\n");
}

TEST(JSONFileWriter, NestingAndCommas)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartObject();
              w.Key("a");
              w.UInt(1);
              w.Key("b");
              w.StartObject();
              w.Key("c");
              w.StartArray();
              w.UInt(1);
              w.StartArray();
              w.EndArray();
              w.StartObject();
              w.EndObject();
              w.UInt(2);
              w.EndArray();
              w.Key("d");
              w.Null();
              w.EndObject();
              w.Key("e");
              w.Bool(true);
              w.EndObject();
            }),
            "{\"a\":1,\"b\":{\"c\":[1,[],{},2],\"d\":null},\"e\":true}\n");
}

TEST(JSONFileWriter, MultipleTopLevelValues)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              for (u32 i = 0; i < 2; i++)
              {
                w.StartObject();
                w.Key("frame");
                w.UInt(i);
                w.Key("ok");
                w.Bool(true);
                w.EndObject();
              }
              for (u32 i = 0; i < 2; i++)
              {
                w.StartArray();
                w.UInt(i);
                w.UInt(i);
                w.EndArray();
              }
              w.UInt(5);
              w.String("x");
              w.Hex("z", 1);
              w.Null();
            }),
            "{\"frame\":0,\"ok\":true}\n{\"frame\":1,\"ok\":true}\n[0,0]\n[1,1]\n5\n\"x\"\n\"7a\"\nnull\n");
}

TEST(JSONFileWriter, ArrayOfObjectsIsOneLine)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartArray();
              for (u32 i = 0; i < 2; i++)
              {
                w.StartObject();
                w.Key("a");
                w.UInt(i);
                w.EndObject();
              }
              w.EndArray();
            }),
            "[{\"a\":0},{\"a\":1}]\n");
}

TEST(JSONFileWriter, Escaping)
{
  using namespace std::string_view_literals;

  EXPECT_EQ(GetOutput([](JSONFileWriter& w) { w.String(""); }), "\"\"\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) { w.String("\"\\\n\r\t\b\x1f\x7f/"); }),
            "\"\\\"\\\\\\n\\r\\t\\u0008\\u001f\x7f/\"\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) { w.String("abc\"def\nghi"); }), "\"abc\\\"def\\nghi\"\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) { w.String("a\0b"sv); }), "\"a\\u0000b\"\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) { w.String("\xc3\xa9\xe3\x81\xac\xf0\x9f\x8d\xaa"); }),
            "\"\xc3\xa9\xe3\x81\xac\xf0\x9f\x8d\xaa\"\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartObject();
              w.Key("a\"\0\n\xc3\xa9"sv);
              w.String("\\");
              w.Key("");
              w.String("");
              w.EndObject();
            }),
            "{\"a\\\"\\u0000\\n\xc3\xa9\":\"\\\\\",\"\":\"\"}\n");
}

TEST(JSONFileWriter, Hex)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) { w.Hex(nullptr, 0); }), "\"\"\n");

  std::vector<u8> data(1000);
  for (size_t i = 0; i < data.size(); i++)
    data[i] = static_cast<u8>(0xAB + i * 7);

  for (const size_t size : {1, 127, 128, 129, 255, 256, 257, 1000})
  {
    EXPECT_EQ(GetOutput([&](JSONFileWriter& w) {
                w.StartArray();
                w.Hex(data.data(), size);
                w.UInt(1);
                w.EndArray();
              }),
              "[\"" + StringUtil::EncodeHex(data.data(), size) + "\",1]\n");
  }
}

TEST(JSONFileWriter, Numbers)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartArray();
              w.UInt(0);
              w.UInt(std::numeric_limits<u64>::max());
              w.Int(std::numeric_limits<s64>::min());
              w.Int(std::numeric_limits<s64>::max());
              w.Int(-1);
              w.EndArray();
            }),
            "[0,18446744073709551615,-9223372036854775808,9223372036854775807,-1]\n");
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartArray();
              w.Double(1843.2);
              w.Double(-0.5);
              w.Double(0.0);
              w.Double(1e300);
              w.Double(std::numeric_limits<double>::quiet_NaN());
              w.Double(std::numeric_limits<double>::infinity());
              w.Double(-std::numeric_limits<double>::infinity());
              w.EndArray();
            }),
            "[1843.2,-0.5,0,1e+300,null,null,null]\n");
}

TEST(JSONFileWriter, BoolNullFormat)
{
  EXPECT_EQ(GetOutput([](JSONFileWriter& w) {
              w.StartArray();
              w.Bool(true);
              w.Bool(false);
              w.Null();
              w.Format("{:08x}", 0x88u);
              w.Format("\"{}\"", "a\nb");
              w.Format("{}", std::string(1000, 'x'));
              w.EndArray();
            }),
            "[true,false,null,\"00000088\",\"\\\"a\\nb\\\"\",\"" + std::string(1000, 'x') + "\"]\n");
}

TEST(JSONFileWriter, FlushMakesRecordVisible)
{
  TempFile file;
  ASSERT_NE(file.GetFile(), nullptr);

  JSONFileWriter writer(file.GetFile());
  writer.StartObject();
  writer.EndObject();
  ASSERT_TRUE(writer.Flush());
  EXPECT_EQ(file.GetContents(), "{}\n");
}

static void WriteAllTypes(JSONFileWriter& w)
{
  w.StartObject();
  w.Key("a");
  w.StartArray();
  w.String("a\n");
  w.Hex("abc", 3);
  w.UInt(1);
  w.Int(-1);
  w.Double(1.5);
  w.Bool(true);
  w.Null();
  w.Format("{}", 1);
  w.EndArray();
  w.EndObject();
}

static void ExpectFailure(JSONFileWriter& writer)
{
  Error error;
  EXPECT_FALSE(writer.Flush(&error));
  EXPECT_TRUE(error.IsValid());
  EXPECT_FALSE(writer.Flush());
  EXPECT_TRUE(writer.HasError());
  EXPECT_FALSE(writer.IsGood());
}

TEST(JSONFileWriter, DefaultConstructor)
{
  JSONFileWriter writer;
  EXPECT_FALSE(writer.IsOpen());
  WriteAllTypes(writer);
  ExpectFailure(writer);

  JSONFileWriter null_writer(nullptr);
  EXPECT_FALSE(null_writer.IsOpen());
  WriteAllTypes(null_writer);
  ExpectFailure(null_writer);
}

TEST(JSONFileWriter, StickyErrors)
{
  TempFile file;
  ASSERT_NE(file.GetFile(), nullptr);
  file.Reopen("rb");
  ASSERT_NE(file.GetFile(), nullptr);

  JSONFileWriter writer(file.GetFile());
  EXPECT_TRUE(writer.IsOpen());
  EXPECT_TRUE(writer.IsGood());
  WriteAllTypes(writer);
  ExpectFailure(writer);

  // still failed after another record
  WriteAllTypes(writer);
  ExpectFailure(writer);
  EXPECT_TRUE(writer.IsOpen());
}

TEST(JSONFileWriter, Move)
{
  TempFile file;
  ASSERT_NE(file.GetFile(), nullptr);

  // state has to move too, otherwise commas and newlines will be wrong
  JSONFileWriter first(file.GetFile());
  first.StartArray();
  first.UInt(1);

  JSONFileWriter second(std::move(first));
  EXPECT_FALSE(first.IsOpen());
  EXPECT_TRUE(first.HasError());
  EXPECT_TRUE(second.IsGood());
  second.UInt(2);

  JSONFileWriter third;
  third = std::move(second);
  EXPECT_FALSE(second.IsOpen());
  EXPECT_TRUE(second.HasError());
  EXPECT_TRUE(third.IsGood());
  third.UInt(3);
  third.EndArray();

  ASSERT_TRUE(third.Flush());
  EXPECT_EQ(file.GetContents(), "[1,2,3]\n");
}
