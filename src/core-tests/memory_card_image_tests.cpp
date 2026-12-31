// SPDX-FileCopyrightText: 2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "core/memory_card_image.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>

using namespace MemoryCardImage;

static std::vector<u8> MakeSave(u32 num_blocks, std::string_view title, u8 fill)
{
  std::vector<u8> save(num_blocks * BLOCK_SIZE, fill);
  std::fill_n(save.begin(), FRAME_SIZE, u8(0));
  save[0] = 'S';
  save[1] = 'C';
  save[2] = 0x11; // one icon frame
  save[3] = static_cast<u8>(num_blocks);
  std::ranges::copy(title, save.begin() + 4);
  return save;
}

static std::unique_ptr<DataArray> MakeCard()
{
  std::unique_ptr<DataArray> card = std::make_unique<DataArray>();
  Format(card.get());
  return card;
}

TEST(MemoryCardImage, DeletedSaveBlocks)
{
  const std::unique_ptr<DataArray> card = MakeCard();
  ASSERT_TRUE(WriteFile(card.get(), "FIRST", MakeSave(3, "First", 1), nullptr));
  const DataArray original = *card;

  ASSERT_TRUE(DeleteFile(card.get(), EnumerateFiles(*card, false).at(0), false));
  const FileInfo deleted_first = EnumerateFiles(*card, true).at(0);
  EXPECT_TRUE(deleted_first.deleted);
  EXPECT_EQ(deleted_first.num_blocks, 3u);
  ASSERT_TRUE(UndeleteFile(card.get(), deleted_first));
  EXPECT_EQ(*card, original);

  // Reuse the second block for another save, by hiding the first from the allocator.
  ASSERT_TRUE(DeleteFile(card.get(), EnumerateFiles(*card, false).at(0), false));
  (*card)[FRAME_SIZE] = 0x51;
  ASSERT_TRUE(WriteFile(card.get(), "SECOND", MakeSave(1, "Second", 2), nullptr));
  (*card)[FRAME_SIZE] = 0xA1;

  // The first save can't be recovered anymore, so it should not be listed.
  std::vector<FileInfo> files = EnumerateFiles(*card, true);
  ASSERT_EQ(files.size(), 1u);
  EXPECT_EQ(files[0].filename, "SECOND");
  EXPECT_EQ(files[0].first_block, 2u);

  // Same when the link to the second block is missing.
  *card = original;
  ASSERT_TRUE(DeleteFile(card.get(), EnumerateFiles(*card, false).at(0), false));
  (*card)[FRAME_SIZE + 8] = 0xFF;
  (*card)[FRAME_SIZE + 9] = 0xFF;
  EXPECT_TRUE(EnumerateFiles(*card, true).empty());
}
