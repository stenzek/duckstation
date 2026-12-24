// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "util/compress_helpers.h"

#include "common/error.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <vector>

using CompressHelpers::CompressType;

TEST(CompressHelpers, DeflateDecompressToSpan)
{
  std::vector<u8> payload(4096);
  for (size_t i = 0; i < payload.size(); i++)
    payload[i] = static_cast<u8>(i);

  Error error;
  const CompressHelpers::OptionalByteBuffer compressed =
    CompressHelpers::CompressToBuffer(CompressType::Deflate, std::span<const u8>(payload), -1, &error);
  ASSERT_TRUE(compressed.has_value()) << error.GetDescription();

  // With and without the size being provided by the caller.
  for (const std::optional<size_t> size : {std::optional<size_t>(payload.size()), std::optional<size_t>()})
  {
    std::vector<u8> decompressed(payload.size());
    EXPECT_EQ(CompressHelpers::DecompressBuffer(decompressed, CompressType::Deflate, compressed->cspan(), size, &error),
              payload.size())
      << error.GetDescription();
    EXPECT_TRUE(std::ranges::equal(decompressed, payload));
  }

  // Expected size larger than the data.
  std::vector<u8> large_buffer(payload.size() + 1);
  EXPECT_FALSE(
    CompressHelpers::DecompressBuffer(large_buffer, CompressType::Deflate, compressed->cspan(), large_buffer.size())
      .has_value());

  // Destination too small for the data.
  std::vector<u8> small_buffer(payload.size() / 2);
  EXPECT_FALSE(CompressHelpers::DecompressBuffer(small_buffer, CompressType::Deflate, compressed->cspan()).has_value());

  // Truncated data should fail, not return a size.
  const std::span<const u8> truncated = compressed->cspan().first(compressed->size() / 2);
  std::vector<u8> decompressed(payload.size());
  EXPECT_FALSE(
    CompressHelpers::DecompressBuffer(decompressed, CompressType::Deflate, truncated, payload.size()).has_value());
  EXPECT_FALSE(CompressHelpers::DecompressBuffer(decompressed, CompressType::Deflate, truncated).has_value());
}
