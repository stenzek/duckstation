// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "disctool.h"

#include "core/gpu_helpers.h"
#include "core/gpu_hw_texture_cache.h"
#include "core/gpu_types.h"

#include "util/image.h"

#include "common/error.h"
#include "common/path.h"

#include "fmt/format.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace DiscTool {

static bool ParseTIMSection(std::span<const u8> data, size_t* pos, const char* name, bool strict, TIMSection* section,
                            Error* error);
static bool TIMCommand(const Args& args, Error* error);

static constexpr std::array<const char*, 3> s_tim_mode_names = {{"P4", "P8", "C16"}};
static constexpr u32 TIM_TYPE_24BIT = 3;

static constexpr std::array s_tim_options = {
  Option{"-image", "image", "read the files from a disc image"},
  Option{"-offset", "n", "offset of the TIM in the file"},
  Option{"-mode", "mode", "P4, P8 or C16, if the game uses a different mode to the header"},
  Option{"-verbose", nullptr, "display the header"},
  Option{"-png", "dir", "also save as PNG"},
  FORCE_OPTION,
};

static constexpr Command s_tim_commands[] = {
  {"tim", "<files...>", "Displays texture replacement names for TIM images (see tim_texture_hash.py for caveats)", 1,
   std::numeric_limits<u32>::max(), s_tim_options, &TIMCommand},
};

const std::span<const Command> g_tim_commands = s_tim_commands;

} // namespace DiscTool

bool DiscTool::ParseTIMSection(std::span<const u8> data, size_t* pos, const char* name, bool strict,
                               TIMSection* section, Error* error)
{
  struct Header
  {
    u32 size;
    u16 x, y, width, height;
  };
  static_assert(sizeof(Header) == 12);

  Header header;
  if (data.size() < *pos || (data.size() - *pos) < sizeof(header))
  {
    Error::SetStringFmt(error, "{} section header truncated at offset 0x{:X}", name, *pos);
    return false;
  }

  std::memcpy(&header, &data[*pos], sizeof(header));
  const size_t data_size = static_cast<size_t>(header.width) * header.height * sizeof(u16);
  const size_t expected_size = sizeof(header) + data_size;
  if (expected_size > (data.size() - *pos))
  {
    Error::SetStringFmt(error, "{} data truncated ({}x{} needs {} bytes, {} available)", name, header.width,
                        header.height, data_size, data.size() - *pos - sizeof(header));
    return false;
  }

  if (strict)
  {
    if (header.size != expected_size || header.width == 0 || header.height == 0 ||
        (static_cast<u32>(header.x) + header.width) > VRAM_WIDTH ||
        (static_cast<u32>(header.y) + header.height) > VRAM_1MB_HEIGHT)
    {
      Error::SetStringFmt(error, "Invalid {} section", name);
      return false;
    }
  }
  else if (header.size != expected_size)
  {
    Warn("warning: {} section size is {}, expected {}", name, header.size, expected_size);
  }

  section->x = header.x;
  section->y = header.y;
  section->width = header.width;
  section->height = header.height;
  section->data.resize(data_size / sizeof(u16));
  if (data_size > 0)
    std::memcpy(section->data.data(), &data[*pos + sizeof(header)], data_size);

  *pos += expected_size;
  return true;
}

std::optional<DiscTool::TIMImage> DiscTool::TIMImage::Parse(std::span<const u8> data, bool strict, Error* error)
{
  struct Header
  {
    u8 id;
    u8 version;
    u16 reserved;
    u32 flags;
  };
  static_assert(sizeof(Header) == 8);

  Header header;
  if (data.size() < sizeof(header))
  {
    Error::SetStringView(error, "File too small for a TIM header");
    return std::nullopt;
  }

  std::memcpy(&header, data.data(), sizeof(header));
  if (header.id != 0x10 || header.version != 0)
  {
    Error::SetStringFmt(error, "Not a TIM (ID {:02X}h, version {:02X}h)", header.id, header.version);
    return std::nullopt;
  }
  if (header.reserved != 0)
  {
    Error::SetStringFmt(error, "Compressed TIM (reserved field {}) is not supported", header.reserved);
    return std::nullopt;
  }

  const bool has_clut = ((header.flags & 8) != 0);
  TIMImage ret = {};
  ret.type = header.flags & 7;
  if (strict)
  {
    if ((header.flags & ~0xFu) != 0 || ret.type > TIM_TYPE_24BIT || has_clut != (ret.type < 2))
    {
      Error::SetStringFmt(error, "Invalid flags {:08X}", header.flags);
      return std::nullopt;
    }
  }
  else if ((header.flags & ~0xFu) != 0)
  {
    Warn("warning: reserved flag bits are set ({:08X}h)", header.flags);
  }

  size_t pos = sizeof(header);
  if (has_clut && !ParseTIMSection(data, &pos, "CLUT", strict, &ret.clut.emplace(), error))
    return std::nullopt;

  if (strict && has_clut && ((ret.clut->x % 16) != 0 || (ret.clut->width % 16) != 0))
  {
    Error::SetStringView(error, "Invalid CLUT position");
    return std::nullopt;
  }

  if (!ParseTIMSection(data, &pos, "pixel", strict, &ret.pixels, error))
    return std::nullopt;

  ret.size = pos;
  return ret;
}

std::vector<std::string> DiscTool::TIMImage::GetReplacementNames(std::optional<u32> mode_override) const
{
  std::vector<std::string> ret;
  if (pixels.data.empty())
  {
    Warn("warning: TIM has no pixel data");
    return ret;
  }

  if (((pixels.x % VRAM_WIDTH) + pixels.width) > VRAM_WIDTH ||
      ((pixels.y % VRAM_1MB_HEIGHT) + pixels.height) > VRAM_1MB_HEIGHT)
  {
    Warn("warning: pixel rect ({},{} {}x{}) wraps around VRAM, names will not match", pixels.x, pixels.y, pixels.width,
         pixels.height);
  }

  ret.push_back(GPUTextureCache::GetVRAMWriteReplacementName(pixels.width, pixels.height, pixels.data.data()));

  const u32 mode_index = mode_override.value_or(type);
  if (mode_index >= s_tim_mode_names.size())
  {
    Warn("warning: TIM type {} has no texture mode, use -mode to generate texupload names", type);
    return ret;
  }

  const GPUTextureMode mode = static_cast<GPUTextureMode>(mode_index);
  if (!TextureModeHasPalette(mode))
  {
    ret.push_back(
      GPUTextureCache::GetTextureUploadReplacementName(mode, pixels.width, pixels.height, pixels.data.data(), {}, 0));
    return ret;
  }

  if (!clut.has_value())
  {
    Warn("warning: TIM has no CLUT, cannot generate texupload names for a palette texture");
    return ret;
  }

  if ((clut->x % 16) != 0)
    Warn("warning: CLUT X {} is not a multiple of 16, the GPU cannot use palettes at this position", clut->x);

  const u32 palette_width = (mode == GPUTextureMode::Palette4Bit) ? 16 : 256;
  for (u32 row = 0; row < clut->height; row++)
  {
    for (u32 start = 0; start < clut->width; start += palette_width)
    {
      const u32 count = std::min(palette_width, clut->width - start);
      const u32 vram_x = (clut->x + start) % VRAM_WIDTH;
      u32 hash_count = count;
      if (count == palette_width)
      {
        // HashPalette() only hashes up to the right edge of VRAM.
        hash_count = std::min(count, VRAM_WIDTH - vram_x);
      }
      else if ((vram_x + count) > VRAM_WIDTH)
      {
        Warn("warning: partial palette at ({},{}) crosses the edge of VRAM, skipping", vram_x, clut->y + row);
        continue;
      }

      std::string name = GPUTextureCache::GetTextureUploadReplacementName(
        mode, pixels.width, pixels.height, pixels.data.data(),
        std::span<const u16>(clut->data).subspan(static_cast<size_t>(row) * clut->width + start, hash_count),
        count - 1);
      if (std::ranges::find(ret, name) == ret.end())
        ret.push_back(std::move(name));
    }
  }

  return ret;
}

bool DiscTool::TIMImage::SavePNG(const Args& args, const std::string& base_path, Error* error) const
{
  // Bit 15 depends on how the texture is drawn, so only transparent black is transparent.
  const auto convert_color = [](u16 color) { return (color != 0) ? VRAMRGBA5551ToRGBA8888(color | 0x8000u) : 0u; };

  if (type > TIM_TYPE_24BIT || (type < 2 && !clut.has_value()))
  {
    Error::SetStringFmt(error, "Cannot convert TIM type {}{}", type, clut.has_value() ? "" : " without CLUT");
    return false;
  }

  const u32 width = (type == TIM_TYPE_24BIT) ? ((pixels.width * 2) / 3) :
                                               ((type == 0) ? (pixels.width * 4) : (pixels.width << (2 - type)));
  if (width == 0 || pixels.height == 0)
  {
    Error::SetStringView(error, "TIM has no pixel data");
    return false;
  }

  const u32 palette_width = (type == 0) ? 16 : 256;
  const u32 palettes_per_row = (type < 2) ? std::max(clut->width / palette_width, 1u) : 1;
  const u32 num_palettes = (type < 2) ? (palettes_per_row * clut->height) : 1;
  for (u32 palette = 0; palette < num_palettes; palette++)
  {
    Image image(width, pixels.height, ImageFormat::RGBA8);
    for (u32 y = 0; y < pixels.height; y++)
    {
      const u16* const row = &pixels.data[static_cast<size_t>(y) * pixels.width];
      const u8* const row_bytes = reinterpret_cast<const u8*>(row);
      u8* out = image.GetRowPixels(y);
      for (u32 x = 0; x < width; x++)
      {
        u32 color;
        if (type == TIM_TYPE_24BIT)
        {
          color = ZeroExtend32(row_bytes[x * 3]) | (ZeroExtend32(row_bytes[x * 3 + 1]) << 8) |
                  (ZeroExtend32(row_bytes[x * 3 + 2]) << 16) | 0xFF000000u;
        }
        else if (type == 2)
        {
          color = convert_color(row[x]);
        }
        else
        {
          const u32 index = (type == 0) ? ((row[x / 4] >> ((x % 4) * 4)) & 0x0F) : row_bytes[x];
          const u32 column = (palette % palettes_per_row) * palette_width + index;
          color = (column < clut->width) ?
                    convert_color(clut->data[static_cast<size_t>(palette / palettes_per_row) * clut->width + column]) :
                    0;
        }

        std::memcpy(out, &color, sizeof(color));
        out += sizeof(color);
      }
    }

    const std::string path =
      (num_palettes > 1) ? fmt::format("{}_p{}.png", base_path, palette) : fmt::format("{}.png", base_path);
    if (!PrepareOutputFile(args, path, error) || !image.SaveToFile(path.c_str(), Image::DEFAULT_SAVE_QUALITY, error))
      return false;
  }

  return true;
}

bool DiscTool::TIMCommand(const Args& args, Error* error)
{
  u32 offset = 0;
  if (!args.GetNumber("-offset", &offset, error))
    return false;

  std::optional<u32> mode;
  if (args.Has("-mode"))
  {
    const auto iter = std::ranges::find(s_tim_mode_names, args.Get("-mode"));
    if (iter == s_tim_mode_names.end())
    {
      Error::SetStringFmt(error, "Invalid mode '{}'", args.Get("-mode"));
      return false;
    }

    mode = static_cast<u32>(std::distance(s_tim_mode_names.begin(), iter));
  }

  bool result = true;
  for (const std::string& path : args.positional)
  {
    if (args.positional.size() > 1)
      Print("# {}\n", path);

    Error file_error;
    std::vector<u8> data;
    std::optional<TIMImage> tim;
    if (ReadInputFile(args, path, &data, &file_error))
      tim =
        TIMImage::Parse(std::span<const u8>(data).subspan(std::min<size_t>(offset, data.size())), false, &file_error);

    if (!tim.has_value())
    {
      Warn("ERROR: {}: {}", path, file_error.GetDescription());
      result = false;
      continue;
    }

    if (args.Has("-verbose"))
    {
      Warn("type {}, pixels {}x{} halfwords at ({},{})", tim->type, tim->pixels.width, tim->pixels.height,
           tim->pixels.x, tim->pixels.y);
      if (tim->clut.has_value())
        Warn("CLUT {}x{} at ({},{})", tim->clut->width, tim->clut->height, tim->clut->x, tim->clut->y);
    }

    for (const std::string& name : tim->GetReplacementNames(mode))
      Print("{}\n", name);

    if (args.Has("-png"))
    {
      const std::string name = Path::SanitizeFileName(Path::GetFileTitle(NormalizeDiscPath(path)));
      if (!tim->SavePNG(args, Path::Combine(args.Get("-png"), name), &file_error))
      {
        Warn("ERROR: {}: {}", path, file_error.GetDescription());
        result = false;
      }
    }
  }

  return result;
}
