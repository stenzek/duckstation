// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "core/gpu_hw_texture_cache.h"

#include "common/types.h"

#include <gtest/gtest.h>

#include <array>

// Expected names are from scripts/tim_texture_hash.py.

namespace {

struct TestData
{
  alignas(u16) std::array<u8, 16 * 16 * sizeof(u16)> pixels;
  alignas(u16) std::array<u8, 256 * sizeof(u16)> palette;

  TestData()
  {
    for (size_t i = 0; i < pixels.size(); i++)
      pixels[i] = static_cast<u8>(i * 7 + 3);
    for (size_t i = 0; i < palette.size(); i++)
      palette[i] = static_cast<u8>(i * 5 + 1);
  }

  std::span<const u16> GetPalette(size_t size) const
  {
    return std::span<const u16>(reinterpret_cast<const u16*>(palette.data()), size);
  }
};

} // namespace

TEST(GPUTextureCache, VRAMWriteReplacementName)
{
  const TestData data;
  EXPECT_EQ(GPUTextureCache::GetVRAMWriteReplacementName(8, 16, data.pixels.data()),
            "vram-write-77F21DB933350C7E3C38817F6D79C0DA");
  EXPECT_EQ(GPUTextureCache::GetVRAMWriteReplacementName(16, 16, data.pixels.data()),
            "vram-write-1AF3D0367BA5A0C4F58202B8D9019D1D");
}

TEST(GPUTextureCache, TextureUploadReplacementName)
{
  const TestData data;
  EXPECT_EQ(GPUTextureCache::GetTextureUploadReplacementName(GPUTextureMode::Palette4Bit, 8, 16, data.pixels.data(),
                                                             data.GetPalette(16), 15),
            "texupload-P4-3C38817F6D79C0DA-C9DAA043FA9B94D7-8x16-0-0-32x16-P0-15");
  EXPECT_EQ(GPUTextureCache::GetTextureUploadReplacementName(GPUTextureMode::Palette8Bit, 16, 16, data.pixels.data(),
                                                             data.GetPalette(256), 255),
            "texupload-P8-F58202B8D9019D1D-2C7E787E47D9365E-16x16-0-0-32x16-P0-255");
  EXPECT_EQ(
    GPUTextureCache::GetTextureUploadReplacementName(GPUTextureMode::Direct16Bit, 16, 8, data.pixels.data(), {}, 0),
    "texupload-C16-3C38817F6D79C0DA-16x8-0-0-16x8");

  // Palette at X=960, which is cut off by the right edge of VRAM.
  EXPECT_EQ(GPUTextureCache::GetTextureUploadReplacementName(GPUTextureMode::Palette8Bit, 16, 16, data.pixels.data(),
                                                             data.GetPalette(64), 255),
            "texupload-P8-F58202B8D9019D1D-C63483F7D3592B32-16x16-0-0-32x16-P0-255");
}
