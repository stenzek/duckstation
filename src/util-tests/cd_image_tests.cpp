// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "util/cd_image.h"

#include "common-tests/temp_file.h"

#include "common/bcdutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/path.h"
#include "common/scoped_guard.h"
#include "common/types.h"

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::array<u8, CDImage::RAW_SECTOR_SIZE> MakePatternSector()
{
  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector = {};
  for (u32 i = 0; i < sector.size(); i++)
    sector[i] = static_cast<u8>(i * 3 + 7);

  return sector;
}

void ExpectSyncAndHeader(const std::array<u8, CDImage::RAW_SECTOR_SIZE>& sector, u32 mode, u32 lba = 0)
{
  const CDImage::Position position = CDImage::Position::FromLBA(lba);

  EXPECT_EQ(std::memcmp(sector.data(), CDImage::SECTOR_SYNC_DATA.data(), CDImage::SECTOR_SYNC_DATA.size()), 0);
  EXPECT_EQ(sector[12], BinaryToBCD(position.minute));
  EXPECT_EQ(sector[13], BinaryToBCD(position.second));
  EXPECT_EQ(sector[14], BinaryToBCD(position.frame));
  EXPECT_EQ(sector[15], mode);
}

} // namespace

TEST(CDImage, ConvertMode1ToRaw)
{
  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector = MakePatternSector();
  const std::array<u8, CDImage::DATA_SECTOR_SIZE> payload = [&sector] {
    std::array<u8, CDImage::DATA_SECTOR_SIZE> ret;
    std::memcpy(ret.data(), sector.data(), ret.size());
    return ret;
  }();

  CDImage::ConvertSectorToRaw(sector.data(), 0, CDImage::TrackMode::Mode1);

  ExpectSyncAndHeader(sector, 0x01);
  EXPECT_EQ(std::memcmp(&sector[16], payload.data(), payload.size()), 0);
  EXPECT_EQ(std::memcmp(&sector[2068], std::array<u8, 8>{}.data(), 8), 0);
}

TEST(CDImage, ConvertMode2ToRaw)
{
  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector = MakePatternSector();
  const std::array<u8, CDImage::MODE2_DATA_SECTOR_SIZE> payload = [&sector] {
    std::array<u8, CDImage::MODE2_DATA_SECTOR_SIZE> ret;
    std::memcpy(ret.data(), sector.data(), ret.size());
    return ret;
  }();

  CDImage::ConvertSectorToRaw(sector.data(), 0, CDImage::TrackMode::Mode2);

  ExpectSyncAndHeader(sector, 0x02);
  EXPECT_EQ(std::memcmp(&sector[16], payload.data(), payload.size()), 0);
}

TEST(CDImage, ConvertMode2FormsToRaw)
{
  std::array<u8, CDImage::RAW_SECTOR_SIZE> form1 = MakePatternSector();
  std::array<u8, CDImage::DATA_SECTOR_SIZE> form1_payload;
  std::memcpy(form1_payload.data(), form1.data(), form1_payload.size());

  CDImage::ConvertSectorToRaw(form1.data(), 0, CDImage::TrackMode::Mode2Form1);

  ExpectSyncAndHeader(form1, 0x02);
  EXPECT_EQ(form1[18], 0x08);
  EXPECT_EQ(form1[22], 0x08);
  EXPECT_EQ(std::memcmp(&form1[24], form1_payload.data(), form1_payload.size()), 0);

  std::array<u8, CDImage::RAW_SECTOR_SIZE> form2 = MakePatternSector();
  std::array<u8, 2324> form2_payload;
  std::memcpy(form2_payload.data(), form2.data(), form2_payload.size());

  CDImage::ConvertSectorToRaw(form2.data(), 0, CDImage::TrackMode::Mode2Form2);

  ExpectSyncAndHeader(form2, 0x02);
  EXPECT_EQ(form2[18], 0x28);
  EXPECT_EQ(form2[22], 0x28);
  EXPECT_EQ(std::memcmp(&form2[24], form2_payload.data(), form2_payload.size()), 0);
}

TEST(CDImage, ConvertMode2FormMixToRaw)
{
  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector = MakePatternSector();
  sector[2] = 0x20;
  sector[6] = 0x20;

  std::array<u8, 2332> payload;
  std::memcpy(payload.data(), sector.data(), payload.size());

  CDImage::ConvertSectorToRaw(sector.data(), 0, CDImage::TrackMode::Mode2FormMix);

  ExpectSyncAndHeader(sector, 0x02);
  EXPECT_EQ(std::memcmp(&sector[16], payload.data(), payload.size()), 0);
}

TEST(CDImage, CueMode1_2048ReadsAsRaw)
{
  TempFile bin("duckstation_cd_image_mode1", "bin");
  ASSERT_TRUE(bin.IsValid());
  std::array<u8, CDImage::DATA_SECTOR_SIZE> payload = {};
  for (u32 i = 0; i < payload.size(); i++)
    payload[i] = static_cast<u8>(i);
  ASSERT_TRUE(FileSystem::WriteBinaryFile(bin.GetPath().c_str(), payload));

  const std::string cue_path = Path::ReplaceExtension(bin.GetPath(), "cue");
  const ScopedGuard delete_cue = [&cue_path]() { FileSystem::DeleteFile(cue_path.c_str()); };
  const std::string cue_data =
    fmt::format("FILE \"{}\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n", Path::GetFileName(bin.GetPath()));
  ASSERT_TRUE(FileSystem::WriteStringToFile(cue_path.c_str(), cue_data));

  Error error;
  std::unique_ptr<CDImage> image = CDImage::Open(cue_path.c_str(), false, &error);
  ASSERT_TRUE(image) << error.GetDescription();

  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
  ASSERT_TRUE(image->ReadRawSector(sector.data(), nullptr));
  ExpectSyncAndHeader(sector, 0x01, 2 * CDImage::FRAMES_PER_SECOND);
  EXPECT_EQ(std::memcmp(&sector[16], payload.data(), payload.size()), 0);
}

TEST(CDImage, CcdZeroPaddedValuesAreDecimal)
{
  TempFile ccd("duckstation_cd_image_ccd", "ccd");
  ASSERT_TRUE(ccd.IsValid());
  ASSERT_TRUE(FileSystem::WriteStringToFile(ccd.GetPath().c_str(), "[CloneCD]\nVersion=3\n[Disc]\nTocEntries=03\n"
                                                                   "[Entry 0]\nPoint=0xa2\nControl=0x00\nPLBA=020\n"
                                                                   "[Entry 1]\nPoint=0x01\nControl=0x04\nPLBA=0\n"
                                                                   "[Entry 2]\nPoint=02\nControl=0x00\nPLBA=08\n"
                                                                   "[TRACK 1]\nMODE=02\nINDEX 1=00\n"
                                                                   "[TRACK 2]\nMODE=00\nINDEX 1=010\n"));

  // Must be deleted after the image is closed, otherwise it fails on Windows.
  const std::string img_path = Path::ReplaceExtension(ccd.GetPath(), "img");
  const ScopedGuard delete_img = [&img_path]() { FileSystem::DeleteFile(img_path.c_str()); };
  const std::vector<u8> img(20 * CDImage::RAW_SECTOR_SIZE);
  ASSERT_TRUE(FileSystem::WriteBinaryFile(img_path.c_str(), img));

  Error error;
  std::unique_ptr<CDImage> image = CDImage::Open(ccd.GetPath().c_str(), false, &error);
  ASSERT_TRUE(image) << error.GetDescription();
  ASSERT_EQ(image->GetTrackCount(), 2u);
  EXPECT_EQ(image->GetTrackLength(1), 2u * CDImage::FRAMES_PER_SECOND + 10u); // includes pregap
  EXPECT_EQ(image->GetTrackLength(2), 10u);
}

TEST(CDImage, Iso2048DetectedAsMode1)
{
  TempFile iso("duckstation_cd_image_mode1", "iso");
  ASSERT_TRUE(iso.IsValid());
  std::array<u8, CDImage::DATA_SECTOR_SIZE> payload = {};
  for (u32 i = 0; i < payload.size(); i++)
    payload[i] = static_cast<u8>(i + 1);
  ASSERT_TRUE(FileSystem::WriteBinaryFile(iso.GetPath().c_str(), payload));

  Error error;
  std::unique_ptr<CDImage> image = CDImage::Open(iso.GetPath().c_str(), false, &error);
  ASSERT_TRUE(image) << error.GetDescription();
  EXPECT_EQ(image->GetTrackMode(1), CDImage::TrackMode::Mode1);

  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
  ASSERT_TRUE(image->ReadRawSector(sector.data(), nullptr));
  ExpectSyncAndHeader(sector, 0x01, 2 * CDImage::FRAMES_PER_SECOND);
  EXPECT_EQ(std::memcmp(&sector[16], payload.data(), payload.size()), 0);
}

TEST(CDImage, IsoRawDetectedAsRaw)
{
  TempFile iso("duckstation_cd_image_raw", "iso");
  ASSERT_TRUE(iso.IsValid());
  std::array<u8, CDImage::RAW_SECTOR_SIZE> raw = MakePatternSector();
  std::memcpy(raw.data(), CDImage::SECTOR_SYNC_DATA.data(), CDImage::SECTOR_SYNC_DATA.size());
  raw[12] = 0x00;
  raw[13] = 0x00;
  raw[14] = 0x00;
  raw[15] = 0x02;
  ASSERT_TRUE(FileSystem::WriteBinaryFile(iso.GetPath().c_str(), raw));

  Error error;
  std::unique_ptr<CDImage> image = CDImage::Open(iso.GetPath().c_str(), false, &error);
  ASSERT_TRUE(image) << error.GetDescription();
  EXPECT_EQ(image->GetTrackMode(1), CDImage::TrackMode::Mode2Raw);

  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
  ASSERT_TRUE(image->ReadRawSector(sector.data(), nullptr));
  EXPECT_EQ(std::memcmp(sector.data(), raw.data(), raw.size()), 0);
}

TEST(CDImage, PpfStartsAtFirstTrack)
{
  TempFile iso("duckstation_cd_image_ppf", "iso");
  ASSERT_TRUE(iso.IsValid());
  std::array<u8, CDImage::RAW_SECTOR_SIZE> raw = MakePatternSector();
  std::memcpy(raw.data(), CDImage::SECTOR_SYNC_DATA.data(), CDImage::SECTOR_SYNC_DATA.size());
  raw[15] = 0x02;
  ASSERT_TRUE(FileSystem::WriteBinaryFile(iso.GetPath().c_str(), raw));

  // Version 1 is a 56 byte header, followed by the offset, size and data of each patch.
  std::vector<u8> patch(56);
  std::memcpy(patch.data(), "PPF1", 4);
  patch.insert(patch.end(), {0x64, 0x00, 0x00, 0x00, 0x02, 0x12, 0x34});
  const std::string ppf_path = Path::ReplaceExtension(iso.GetPath(), "ppf");
  const ScopedGuard delete_ppf([&ppf_path]() { FileSystem::DeleteFile(ppf_path.c_str()); });
  ASSERT_TRUE(FileSystem::WriteBinaryFile(ppf_path.c_str(), patch));

  Error error;
  std::unique_ptr<CDImage> image = CDImage::Open(iso.GetPath().c_str(), true, &error);
  ASSERT_TRUE(image) << error.GetDescription();
  EXPECT_EQ(image->GetLBACount(), 2u * CDImage::FRAMES_PER_SECOND + 1u); // includes pregap
  EXPECT_EQ(image->GetPositionOnDisc(), 2u * CDImage::FRAMES_PER_SECOND);

  // Can be read without seeking first, like other images.
  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
  ASSERT_TRUE(image->ReadRawSector(sector.data(), nullptr));
  raw[0x64] = 0x12;
  raw[0x65] = 0x34;
  EXPECT_EQ(sector, raw);
}

TEST(CDImage, PbpMultiDisc)
{
  static constexpr u32 NUM_SECTORS = 32;
  static constexpr u32 BLOCK_SIZE = CDImage::RAW_SECTOR_SIZE * 16;
  static constexpr u32 PSAR_OFFSET = 0x100;
  static constexpr u32 DISC_OFFSET = 0x400;
  static constexpr u32 ISO_OFFSET = 0x104000;

  // The second disc points at sector data instead of a header, so fails to open.
  std::vector<u8> data(PSAR_OFFSET + DISC_OFFSET + ISO_OFFSET + NUM_SECTORS * CDImage::RAW_SECTOR_SIZE);
  const auto put = [&data](size_t offset, const auto& value) { std::memcpy(&data[offset], &value, sizeof(value)); };
  const auto put_str = [&data](size_t offset, std::string_view str) {
    std::memcpy(&data[offset], str.data(), str.size());
  };

  // Header, then SFO with three keys.
  put_str(0, std::string_view("\0PBP", 4));
  put(0x08, u32(0x28));
  put(0x24, PSAR_OFFSET);
  put_str(0x28, std::string_view("\0PSF", 4));
  put(0x30, std::array<u32, 3>{0x44, 0x60, 3});
  put(0x3C, std::array<u16, 8>{0, 0x0404, 4, 0, 4, 0, 0, 0});
  put(0x4C, std::array<u16, 8>{9, 0x0204, 3, 0, 4, 0, 4, 0});
  put(0x5C, std::array<u16, 8>{18, 0x0204, 5, 0, 8, 0, 8, 0});
  put_str(0x6C, std::string_view("BOOTABLE\0CATEGORY\0TITLE", 23));
  put(0x88, u32(1));
  put_str(0x8C, "ME");
  put_str(0x90, "Test");

  put_str(PSAR_OFFSET, "PSTITLEIMG000000");
  put(PSAR_OFFSET + 0x200, std::array<u32, 2>{DISC_OFFSET, DISC_OFFSET + ISO_OFFSET});

  // Single track with two second pregap, and stored blocks.
  const size_t disc = PSAR_OFFSET + DISC_OFFSET;
  put_str(disc, "PSISOIMG0000");
  put(disc + 0x800, std::array<u8, 40>{0x41, 0, 0xA0, 0, 0, 0, 0, 0x01, 0x20, 0,    //
                                       0x41, 0, 0xA1, 0, 0, 0, 0, 0x01, 0,    0,    //
                                       0x41, 0, 0xA2, 0, 0, 0, 0, 0,    0,    0x32, //
                                       0x41, 0, 0x01, 0, 0, 0, 0, 0,    0x02, 0});
  put(disc + 0xBFC, ISO_OFFSET);
  for (u32 i = 0; i < NUM_SECTORS / 16; i++)
  {
    put(disc + 0x4000 + i * 32, u32(i * BLOCK_SIZE));
    put(disc + 0x4004 + i * 32, static_cast<u16>(BLOCK_SIZE));
  }
  for (u32 i = 0; i < NUM_SECTORS; i++)
    std::memset(&data[disc + ISO_OFFSET + i * CDImage::RAW_SECTOR_SIZE], i + 1, CDImage::RAW_SECTOR_SIZE);

  TempFile pbp("duckstation_cd_image_pbp", "pbp");
  ASSERT_TRUE(pbp.IsValid());
  ASSERT_TRUE(FileSystem::WriteBinaryFile(pbp.GetPath().c_str(), data));

  Error error;
  std::unique_ptr<CDImage> image = CDImage::Open(pbp.GetPath().c_str(), false, &error);
  ASSERT_TRUE(image) << error.GetDescription();
  EXPECT_EQ(image->GetSubImageCount(), 2u);
  EXPECT_EQ(image->GetSubImageTitle(0), "Test (Disc 1)");
  EXPECT_EQ(image->GetLBACount(), 150u + NUM_SECTORS);

  const auto check_sector = [&image](CDImage::LBA lba, u8 expected) {
    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    ASSERT_TRUE(image->Seek(lba));
    ASSERT_TRUE(image->ReadRawSector(sector.data(), nullptr));
    EXPECT_EQ(sector.front(), expected) << "LBA " << lba;
    EXPECT_EQ(sector.back(), expected) << "LBA " << lba;
  };

  // Pregap is not in the file. Move between blocks to check the right one is used.
  check_sector(0, 0);
  for (const u32 sector : {0u, 1u, 16u, 31u, 15u})
    check_sector(150 + sector, static_cast<u8>(sector + 1));

  // Failing to switch should leave the current disc usable.
  EXPECT_FALSE(image->SwitchSubImage(1, &error));
  EXPECT_FALSE(error.GetDescription().empty());
  EXPECT_EQ(image->GetCurrentSubImage(), 0u);
  EXPECT_EQ(image->GetPositionOnDisc(), 150u + 16u);
  check_sector(150 + 14, 15);
  check_sector(150 + 20, 21);
}
