// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "disctool.h"

#include "core/bios.h"
#include "core/system.h"

#include "common/align.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/json_writer.h"
#include "common/path.h"
#include "common/progress_callback.h"
#include "common/string_util.h"

#include "fmt/format.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

namespace DiscTool {

namespace {

struct ScanResult
{
  const char* type;
  size_t offset;
  size_t size;
  std::string description;
  std::vector<std::string> names;
};

struct SearchBuffer
{
  std::vector<u8> data;
  std::vector<size_t> sector_starts;

  void Clear()
  {
    data.clear();
    sector_starts.clear();
  }
};

struct DiffRange
{
  u32 start;
  u32 end;
};

} // namespace

static std::vector<size_t> FindAll(std::span<const u8> data, std::span<const u8> pattern);
static std::span<const u8> GetSectorPayload(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector);
static u32 GetFileSectorSize(const DiscFile& file, u32 lsn);
static u32 ReadBE32(const u8* ptr);
static std::optional<ScanResult> ScanAtOffset(std::span<const u8> data, size_t offset);
static bool ReadFileForScan(Disc& disc, const DiscFile& file, std::vector<u8>* data, std::vector<ScanResult>* results);
static void ScanForVideo(std::span<const u8> data, std::vector<ScanResult>* results);
static std::span<const u8> GetComparableData(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector, bool audio);
static bool DiffFile(Disc& disc1, const DiscFile& file1, Disc& disc2, const DiscFile& file2,
                     std::vector<DiffRange>* ranges, Error* error);

static bool FindCommand(const Args& args, Error* error);
static bool ScanCommand(const Args& args, Error* error);
static bool DiffCommand(const Args& args, Error* error);

static constexpr std::array s_find_options = {
  Option{"-hex", nullptr, "pattern is hex bytes"},
  JSON_OPTION,
};
static constexpr std::array s_scan_options = {
  Option{"-tim-names", nullptr, "display texture replacement names for TIM images"},
  Option{"-png", "dir", "save TIM images as PNG"},
  FORCE_OPTION,
  JSON_OPTION,
};
static constexpr std::array s_diff_options = {
  Option{"-all", nullptr, "print every differing range, instead of the first 10 in each file"},
  JSON_OPTION,
};

static constexpr Command s_search_commands[] = {
  {"find", "<image> <pattern>", "Searches for text or bytes", 2, 2, s_find_options, &FindCommand},
  {"scan", "<image> [file or directory]",
   "Searches files (the first 2048 bytes of each sector) for TIM/VAB/VAG/SEQ/STR/XA/PS-EXE data", 1, 2, s_scan_options,
   &ScanCommand},
  {"diff", "<image> <image>", "Compares the files of two images, fails if there are differences", 2, 2, s_diff_options,
   &DiffCommand},
};

const std::span<const Command> g_search_commands = s_search_commands;

} // namespace DiscTool

std::vector<size_t> DiscTool::FindAll(std::span<const u8> data, std::span<const u8> pattern)
{
  std::vector<size_t> ret;
  const std::string_view data_view(reinterpret_cast<const char*>(data.data()), data.size());
  const std::string_view pattern_view(reinterpret_cast<const char*>(pattern.data()), pattern.size());
  for (size_t pos = data_view.find(pattern_view); pos != std::string_view::npos;
       pos = data_view.find(pattern_view, pos + 1))
  {
    ret.push_back(pos);
  }

  return ret;
}

bool DiscTool::FindCommand(const Args& args, Error* error)
{
  std::vector<u8> pattern;
  if (args.Has("-hex"))
  {
    std::string hex = args.positional[1];
    std::erase_if(hex, [](char ch) { return StringUtil::IsWhitespace(ch); });
    const bool is_hex = std::ranges::all_of(
      hex, [](char ch) { return ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')); });
    std::optional<std::vector<u8>> decoded;
    if (is_hex && (hex.size() % 2) == 0)
      decoded = StringUtil::DecodeHex(hex);
    if (!decoded.has_value())
    {
      Error::SetStringFmt(error, "Invalid hex '{}'", args.positional[1]);
      return false;
    }

    pattern = std::move(decoded.value());
  }
  else
  {
    pattern.assign(args.positional[1].begin(), args.positional[1].end());
  }

  if (pattern.empty())
  {
    Error::SetStringView(error, "Pattern is empty.");
    return false;
  }

  Disc disc;
  if (!OpenDisc(args, args.positional[0], &disc, error))
    return false;

  // Matches in the executable can be translated to RAM.
  std::string exe_name;
  std::vector<u8> exe_data;
  BIOS::PSEXEHeader exe_header = {};
  if (System::ReadExecutableFromImage(disc.image.get(), &exe_name, &exe_data) && exe_data.size() >= sizeof(exe_header))
    std::memcpy(&exe_header, exe_data.data(), sizeof(exe_header));
  exe_name = NormalizeDiscPath(exe_name);

  JSONFileWriter json(stdout);
  const bool use_json = args.Has("-json");
  if (use_json)
    json.StartArray();

  bool found = false;
  const auto report = [&](const DiscFile* file, u32 lsn, u32 sector_offset, bool in_file) {
    const std::string_view path = file ? std::string_view(file->path) : std::string_view();
    const u32 offset =
      (file && in_file) ? ((lsn - file->GetLSN()) * IsoReader::SECTOR_SIZE + sector_offset) : sector_offset;
    std::optional<u32> address;
    if (in_file && offset >= sizeof(exe_header) && (offset - sizeof(exe_header)) < exe_header.file_size &&
        StringUtil::EqualNoCase(path, exe_name))
    {
      address = exe_header.load_address + static_cast<u32>(offset - sizeof(exe_header));
    }

    found = true;
    if (use_json)
    {
      json.StartObject();
      json.Key("file");
      json.String(ToPrintable(path));
      json.Key("offset");
      if (path.empty() || in_file)
        json.UInt(offset);
      else
        json.Null();
      json.Key("sectorOffset");
      json.UInt(sector_offset);
      json.Key("lsn");
      json.UInt(lsn);
      json.Key("address");
      if (address.has_value())
        json.UInt(address.value());
      else
        json.Null();
      json.EndObject();
      return;
    }

    if (path.empty())
    {
      Print("LSN {} ({}): not in a file, sector offset 0x{:X}\n", lsn, disc.FormatMSF(lsn), sector_offset);
    }
    else if (!in_file)
    {
      Print("LSN {} ({}): {}, Form 2 sector offset 0x{:X}\n", lsn, disc.FormatMSF(lsn), ToPrintable(path),
            sector_offset);
    }
    else if (address.has_value())
    {
      Print("LSN {} ({}): {}+0x{:X}, RAM 0x{:08X}\n", lsn, disc.FormatMSF(lsn), ToPrintable(path), offset,
            address.value());
    }
    else
    {
      Print("LSN {} ({}): {}+0x{:X}\n", lsn, disc.FormatMSF(lsn), ToPrintable(path), offset);
    }
  };

  // Keep enough of the previous sectors to find anything which crosses a sector.
  const size_t keep_sectors = (pattern.size() - 1 + IsoReader::SECTOR_SIZE - 1) / IsoReader::SECTOR_SIZE;
  const auto search_sector = [&](SearchBuffer& buffer, const DiscFile* file, u32 lsn, std::span<const u8> data,
                                 bool is_payload) {
    std::vector<size_t>& sector_starts = buffer.sector_starts;
    if (sector_starts.size() > keep_sectors)
    {
      const size_t num_dropped = sector_starts.size() - keep_sectors;
      const size_t dropped_size = (keep_sectors > 0) ? sector_starts[num_dropped] : buffer.data.size();
      buffer.data.erase(buffer.data.begin(), buffer.data.begin() + dropped_size);
      sector_starts.erase(sector_starts.begin(), sector_starts.begin() + num_dropped);
      for (size_t& start : sector_starts)
        start -= dropped_size;
    }

    const size_t keep_size = buffer.data.size();
    const u32 buffer_start_lsn = lsn - static_cast<u32>(sector_starts.size());
    sector_starts.push_back(keep_size);
    buffer.data.insert(buffer.data.end(), data.begin(), data.end());
    for (const size_t offset : FindAll(buffer.data, pattern))
    {
      // Otherwise, it has already been found.
      const size_t end = offset + pattern.size();
      if (end <= keep_size)
        continue;

      const size_t index =
        static_cast<size_t>(std::ranges::upper_bound(sector_starts, offset) - sector_starts.begin()) - 1;
      bool in_file = (file != nullptr);
      for (size_t i = index; in_file && i < sector_starts.size() && sector_starts[i] < end; i++)
      {
        const size_t file_end = sector_starts[i] + GetFileSectorSize(*file, buffer_start_lsn + static_cast<u32>(i));
        const size_t sector_end = (i + 1 < sector_starts.size()) ? sector_starts[i + 1] : buffer.data.size();
        in_file = (std::min(end, sector_end) <= file_end);
      }

      // Anything entirely within the file is found without the rest of the payload.
      if (!is_payload || !in_file)
      {
        report(file, buffer_start_lsn + static_cast<u32>(index), static_cast<u32>(offset - sector_starts[index]),
               in_file);
      }
    }
  };

  SearchBuffer file_buffer, payload_buffer;
  std::vector<DiscFile> files;
  disc.ListFiles({}, false, &files); // sectors of any which are missing are still searched

  const u32 sector_count = disc.GetSectorCount();
  std::vector<bool> covered(sector_count);
  ProgressCallback* const progress = GetProgress();
  progress->SetState("Searching files...", 0, static_cast<u32>(files.size()));

  for (const DiscFile& file : files)
  {
    progress->IncrementProgressValue();

    if (!disc.IsFileInImage(file))
    {
      Warn("{}: extends past the end of the image.", ToPrintable(file.path));
      continue;
    }

    for (u32 i = 0; i < file.GetSectorCount(); i++)
      covered[file.GetLSN() + i] = true;

    if (disc.GetTrackMode(file.GetLSN()) == CDImage::TrackMode::Audio)
      continue;

    file_buffer.Clear();
    payload_buffer.Clear();
    for (u32 i = 0; i < file.GetSectorCount(); i++)
    {
      const u32 lsn = file.GetLSN() + i;
      std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
      std::span<const u8> sector_data;
      if (!disc.ReadSector(lsn, sector) || (sector_data = GetSectorPayload(sector)).empty())
      {
        Warn("{}: failed to read sector {}.", ToPrintable(file.path), lsn);
        file_buffer.Clear();
        payload_buffer.Clear();
        continue;
      }

      // Form 2 sectors have more data than is visible in the file. Otherwise, ignore the padding after the end of it.
      const std::span<const u8> file_data = sector_data.first(GetFileSectorSize(file, lsn));
      search_sector(file_buffer, &file, lsn, file_data, false);
      search_sector(payload_buffer, &file, lsn, IsForm2Sector(sector) ? sector_data : file_data, true);
    }
  }

  payload_buffer.Clear();
  progress->SetState("Searching other sectors...", 0, sector_count);
  for (u32 lsn = 0; lsn < sector_count; lsn++)
  {
    if ((lsn % 1024) == 0)
      progress->SetProgressValue(lsn);

    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    std::span<const u8> sector_data;
    if (covered[lsn] || disc.GetTrackMode(lsn) == CDImage::TrackMode::Audio || !disc.ReadSector(lsn, sector) ||
        (sector_data = GetSectorPayload(sector)).empty())
    {
      payload_buffer.Clear();
      continue;
    }

    search_sector(payload_buffer, nullptr, lsn, sector_data, true);
  }

  if (use_json)
  {
    json.EndArray();
    if (!json.Flush(error))
      return false;
  }

  if (!found)
    Error::SetStringView(error, "Not found.");
  return found;
}

std::span<const u8> DiscTool::GetSectorPayload(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector)
{
  static constexpr u32 FORM2_DATA_OFFSET = CDImage::SECTOR_SYNC_SIZE + CDImage::MODE2_HEADER_SIZE;
  static constexpr u32 FORM2_DATA_SIZE = 2324;

  return IsForm2Sector(sector) ? sector.subspan(FORM2_DATA_OFFSET, FORM2_DATA_SIZE) :
                                 IsoReader::ExtractSectorData(sector, IsoReader::ReadMode::Data, nullptr);
}

u32 DiscTool::GetFileSectorSize(const DiscFile& file, u32 lsn)
{
  return std::min<u32>(file.entry.length_le - (lsn - file.GetLSN()) * IsoReader::SECTOR_SIZE, IsoReader::SECTOR_SIZE);
}

u32 DiscTool::ReadBE32(const u8* ptr)
{
  return (ZeroExtend32(ptr[0]) << 24) | (ZeroExtend32(ptr[1]) << 16) | (ZeroExtend32(ptr[2]) << 8) | ptr[3];
}

std::optional<DiscTool::ScanResult> DiscTool::ScanAtOffset(std::span<const u8> data, size_t offset)
{
  const std::span<const u8> current = data.subspan(offset);
  const auto has_magic = [&current](std::string_view magic) {
    return (current.size() >= magic.size() && std::memcmp(current.data(), magic.data(), magic.size()) == 0);
  };
  const auto read_u16 = [&current](size_t pos) {
    u16 ret;
    std::memcpy(&ret, &current[pos], sizeof(ret));
    return ret;
  };
  const auto read_u32 = [&current](size_t pos) {
    u32 ret;
    std::memcpy(&ret, &current[pos], sizeof(ret));
    return ret;
  };

  if (has_magic(std::string_view("\x10\0\0\0", 4)))
  {
    const std::optional<TIMImage> tim = TIMImage::Parse(current, true, nullptr);
    if (!tim.has_value())
      return std::nullopt;

    static constexpr std::array<const char*, 4> type_names = {{"4-bit", "8-bit", "16-bit", "24-bit"}};
    std::string description = fmt::format("{}, {}x{} halfwords at {},{}", type_names[tim->type], tim->pixels.width,
                                          tim->pixels.height, tim->pixels.x, tim->pixels.y);
    if (tim->clut.has_value())
    {
      description +=
        fmt::format(", CLUT {}x{} at {},{}", tim->clut->width, tim->clut->height, tim->clut->x, tim->clut->y);
    }

    return ScanResult{"TIM", offset, tim->size, std::move(description), {}};
  }
  else if (has_magic("pBAV") && current.size() >= 32)
  {
    const u32 size = read_u32(12);
    const u16 programs = read_u16(18), tones = read_u16(20), samples = read_u16(22);
    if (programs > 128 || tones > (128 * 16) || samples > 255)
      return std::nullopt;

    return ScanResult{
      "VAB",
      offset,
      size,
      fmt::format("version {}, {} programs, {} tones, {} samples", read_u32(4), programs, tones, samples),
      {}};
  }
  else if (has_magic("VAGp") && current.size() >= 48)
  {
    const u32 size = ReadBE32(&current[12]);
    const u32 sample_rate = ReadBE32(&current[16]);
    if (size > (current.size() - 48) || sample_rate < 1000 || sample_rate > 96000)
      return std::nullopt;

    std::string_view name(reinterpret_cast<const char*>(&current[32]), 16);
    name = name.substr(0, name.find('\0'));
    return ScanResult{"VAG", offset, size + size_t(48), fmt::format("{}Hz, '{}'", sample_rate, ToPrintable(name)), {}};
  }
  else if (has_magic("pQES") && current.size() >= 15)
  {
    // Size is not stored.
    return ScanResult{"SEQ", offset, 0, fmt::format("version {}", ReadBE32(&current[4])), {}};
  }
  else if (has_magic("PS-X EXE") && current.size() >= sizeof(BIOS::PSEXEHeader))
  {
    BIOS::PSEXEHeader header;
    std::memcpy(&header, current.data(), sizeof(header));
    return ScanResult{"PS-EXE",
                      offset,
                      sizeof(header) + static_cast<size_t>(header.file_size),
                      fmt::format("load 0x{:08X}, entry 0x{:08X}", header.load_address, header.initial_pc),
                      {}};
  }

  return std::nullopt;
}

bool DiscTool::ReadFileForScan(Disc& disc, const DiscFile& file, std::vector<u8>* data,
                               std::vector<ScanResult>* results)
{
  if (!disc.IsFileInImage(file))
  {
    Warn("{}: extends past the end of the image.", ToPrintable(file.path));
    return false;
  }

  data->reserve(static_cast<size_t>(file.GetSectorCount()) * IsoReader::SECTOR_SIZE);

  std::set<std::pair<u8, u8>> xa_channels;
  for (u32 i = 0; i < file.GetSectorCount(); i++)
  {
    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    std::span<const u8> sector_data;
    Error error;
    if (!disc.ReadSector(file.GetLSN() + i, sector) ||
        (sector_data = IsoReader::ExtractSectorData(sector, IsoReader::ReadMode::Data, &error)).empty())
    {
      Warn("{}: failed to read sector {}. {}", ToPrintable(file.path), file.GetLSN() + i, error.GetDescription());
      return false;
    }

    // Audio and realtime.
    if (IsForm2Sector(sector) && (sector[18] & 0x44) == 0x44 && xa_channels.emplace(sector[16], sector[17]).second)
    {
      results->push_back(
        ScanResult{"XA",
                   data->size(),
                   0,
                   fmt::format("file {} channel {}, {}Hz {}", sector[16], sector[17],
                               (sector[19] & 0x04) ? 18900 : 37800, (sector[19] & 0x01) ? "stereo" : "mono"),
                   {}});
    }

    data->insert(data->end(), sector_data.begin(), sector_data.end());
  }

  data->resize(std::min<size_t>(data->size(), file.entry.length_le));
  return true;
}

void DiscTool::ScanForVideo(std::span<const u8> data, std::vector<ScanResult>* results)
{
  struct Header
  {
    u16 id;
    u16 type;
    u16 chunk;
    u16 chunk_count;
    u32 frame;
    u32 frame_size;
    u16 width;
    u16 height;
  };

  std::optional<ScanResult> current;
  Header first = {}, last = {};
  const auto finish = [&]() {
    if (!current.has_value())
      return;

    current->description = fmt::format("{}x{}, frames {}-{}", first.width, first.height, first.frame, last.frame);
    results->push_back(std::move(current.value()));
    current.reset();
  };

  for (size_t offset = 0; (offset + sizeof(Header)) <= data.size(); offset += IsoReader::SECTOR_SIZE)
  {
    Header header;
    std::memcpy(&header, &data[offset], sizeof(header));
    if (header.id != 0x0160 || header.type != 0x8001 || header.chunk >= header.chunk_count)
      continue; // could be an interleaved audio sector

    if (current.has_value() &&
        (header.frame < last.frame || header.width != first.width || header.height != first.height))
    {
      finish();
    }

    if (!current.has_value())
    {
      first = header;
      current = ScanResult{"STR", offset, 0, {}, {}};
    }

    last = header;
    current->size = offset + IsoReader::SECTOR_SIZE - current->offset;
  }

  finish();
}

bool DiscTool::ScanCommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenDisc(args, args.positional[0], &disc, error))
    return false;

  std::optional<DiscFile> root = disc.FindFile((args.positional.size() > 1) ? args.positional[1] : "", error);
  if (!root.has_value())
    return false;

  std::vector<DiscFile> files;
  bool result = true;
  if (root->entry.IsDirectory())
    result = disc.ListFiles(root->path, false, &files);
  else
    files.push_back(std::move(root.value()));

  JSONFileWriter json(stdout);
  const bool use_json = args.Has("-json");
  if (use_json)
    json.StartArray();

  ProgressCallback* const progress = GetProgress();
  progress->SetState("Scanning files...", 0, static_cast<u32>(files.size()));
  for (const DiscFile& file : files)
  {
    progress->IncrementProgressValue();
    if (disc.GetTrackMode(file.GetLSN()) == CDImage::TrackMode::Audio)
      continue;

    std::vector<u8> data;
    std::vector<ScanResult> results;
    if (!ReadFileForScan(disc, file, &data, &results))
    {
      result = false;
      continue;
    }

    ScanForVideo(data, &results);

    for (size_t offset = 0; offset < data.size();)
    {
      std::optional<ScanResult> found = ScanAtOffset(data, offset);
      if (!found.has_value())
      {
        offset += sizeof(u32);
        continue;
      }

      // Only skip over TIMs, the other types can have something else inside them, or a bad size.
      const bool is_tim = (std::strcmp(found->type, "TIM") == 0);
      if (is_tim && (args.Has("-tim-names") || args.Has("-png")))
      {
        const std::optional<TIMImage> tim = TIMImage::Parse(std::span<const u8>(data).subspan(offset), true, nullptr);
        if (args.Has("-tim-names"))
          found->names = tim->GetReplacementNames(std::nullopt);
        if (args.Has("-png"))
        {
          Error png_error;
          const std::optional<std::string> path = GetOutputPath(args.Get("-png"), file.path, &png_error);
          if (!path.has_value() || !tim->SavePNG(args, fmt::format("{}_{:08X}", path.value(), offset), &png_error))
          {
            Warn("{}+0x{:X}: {}", ToPrintable(file.path), offset, png_error.GetDescription());
            result = false;
          }
        }
      }

      offset += is_tim ? Common::AlignUpPow2(found->size, sizeof(u32)) : sizeof(u32);
      results.push_back(std::move(found.value()));
    }

    std::ranges::stable_sort(results, {}, &ScanResult::offset);
    for (const ScanResult& it : results)
    {
      const u32 lsn = file.GetLSN() + static_cast<u32>(it.offset / IsoReader::SECTOR_SIZE);
      if (use_json)
      {
        json.StartObject();
        json.Key("type");
        json.String(it.type);
        json.Key("file");
        json.String(ToPrintable(file.path));
        json.Key("offset");
        json.UInt(it.offset);
        json.Key("lsn");
        json.UInt(lsn);
        json.Key("size");
        json.UInt(it.size);
        json.Key("description");
        json.String(it.description);
        json.Key("names");
        json.StartArray();
        for (const std::string& name : it.names)
          json.String(name);
        json.EndArray();
        json.EndObject();
      }
      else
      {
        Print("{:<6} {}+0x{:X} (LSN {}), {}\n", it.type, ToPrintable(file.path), it.offset, lsn, it.description);
        for (const std::string& name : it.names)
          Print("         {}\n", name);
      }
    }
  }

  if (use_json)
  {
    json.EndArray();
    return (json.Flush(error) && result);
  }

  return result;
}

std::span<const u8> DiscTool::GetComparableData(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector, bool audio)
{
  // Exclude anything which depends on the position of the file. For mode 1, that includes the EDC.
  static constexpr u32 HEADER_END = CDImage::SECTOR_SYNC_SIZE + CDImage::SECTOR_HEADER_SIZE;
  static constexpr u32 SUBHEADER_SIZE = 8;
  static constexpr u32 FORM2_DATA_SIZE = 2324;
  if (audio)
    return sector;
  else if (IsForm2Sector(sector))
    return sector.subspan(HEADER_END, SUBHEADER_SIZE + FORM2_DATA_SIZE);
  else
    return sector.subspan(HEADER_END, ((GetSectorMode(sector) == 2) ? SUBHEADER_SIZE : 0) + CDImage::DATA_SECTOR_SIZE);
}

bool DiscTool::DiffFile(Disc& disc1, const DiscFile& file1, Disc& disc2, const DiscFile& file2,
                        std::vector<DiffRange>* ranges, Error* error)
{
  // Close enough together to be the same change.
  static constexpr u32 MERGE_DISTANCE = 16;

  const auto add_range = [ranges](u32 start, u32 end) {
    if (!ranges->empty() && start <= (ranges->back().end + MERGE_DISTANCE))
      ranges->back().end = end;
    else
      ranges->push_back(DiffRange{start, end});
  };

  if (!disc1.IsFileInImage(file1) || !disc2.IsFileInImage(file2))
  {
    Error::SetStringView(error, "File extends past the end of the image.");
    return false;
  }

  const bool audio1 = (disc1.GetTrackMode(file1.GetLSN()) == CDImage::TrackMode::Audio);
  const bool audio2 = (disc2.GetTrackMode(file2.GetLSN()) == CDImage::TrackMode::Audio);
  const u32 common_length = std::min(file1.entry.length_le, file2.entry.length_le);
  const u32 max_length = std::max(file1.entry.length_le, file2.entry.length_le);
  const u32 num_sectors = std::min(file1.GetSectorCount(), file2.GetSectorCount());
  for (u32 i = 0; i < num_sectors; i++)
  {
    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector1, sector2;
    if (!disc1.ReadSector(file1.GetLSN() + i, sector1) || !disc2.ReadSector(file2.GetLSN() + i, sector2))
    {
      Error::SetStringFmt(error, "Failed to read sector {} of file", i);
      return false;
    }

    const std::span<const u8> data1 = GetComparableData(sector1, audio1);
    const std::span<const u8> data2 = GetComparableData(sector2, audio2);
    if (std::ranges::equal(data1, data2))
      continue;

    // The contents can only be addressed by byte when all of it is visible in the file.
    const u32 base = i * IsoReader::SECTOR_SIZE;
    const u32 sector_end = std::min(common_length - base, static_cast<u32>(IsoReader::SECTOR_SIZE));
    const u32 subheader_size = static_cast<u32>(data1.size()) - CDImage::DATA_SECTOR_SIZE;
    if (audio1 || audio2 || data1.size() != data2.size() || IsForm2Sector(sector1) ||
        !std::ranges::equal(data1.first(subheader_size), data2.first(subheader_size)))
    {
      add_range(base, base + sector_end);
      continue;
    }

    for (u32 offset = 0; offset < sector_end; offset++)
    {
      if (data1[subheader_size + offset] != data2[subheader_size + offset])
        add_range(base + offset, base + offset + 1);
    }
  }

  if (common_length != max_length)
    add_range(common_length, max_length);

  return true;
}

bool DiscTool::DiffCommand(const Args& args, Error* error)
{
  static constexpr u32 SYSTEM_AREA_SECTORS = 16;
  static constexpr size_t MAX_PRINTED_RANGES = 10;

  Disc disc1, disc2;
  if (!OpenDisc(args, args.positional[0], &disc1, error) || !OpenDisc(args, args.positional[1], &disc2, error))
    return false;

  std::vector<std::string> notes;
  const bool same_tracks = std::ranges::equal(
    disc1.image->GetTracks(), disc2.image->GetTracks(), [](const CDImage::Track& lhs, const CDImage::Track& rhs) {
      return (lhs.start_lba == rhs.start_lba && lhs.length == rhs.length && lhs.mode == rhs.mode);
    });
  if (!same_tracks)
    notes.emplace_back("Track layout is different.");

  for (u32 lsn = 0; lsn < SYSTEM_AREA_SECTORS; lsn++)
  {
    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector1, sector2;
    if (!disc1.ReadSector(lsn, sector1) || !disc2.ReadSector(lsn, sector2) ||
        !std::ranges::equal(GetComparableData(sector1, false), GetComparableData(sector2, false)))
    {
      notes.emplace_back("System area is different.");
      break;
    }
  }

  if (std::memcmp(&disc1.iso.GetPVD(), &disc2.iso.GetPVD(), sizeof(IsoReader::ISOPrimaryVolumeDescriptor)) != 0)
    notes.emplace_back("Volume descriptor is different.");

  std::vector<DiscFile> files1, files2;
  bool result = disc1.ListFiles({}, false, &files1);
  result &= disc2.ListFiles({}, false, &files2);
  std::vector<const DiscFile*> removed, added;
  std::vector<std::pair<std::pair<const DiscFile*, const DiscFile*>, std::vector<DiffRange>>> changed;

  // Both lists are sorted.
  ProgressCallback* const progress = GetProgress();
  progress->SetState("Comparing files...", 0, static_cast<u32>(files1.size() + files2.size()));
  for (auto iter1 = files1.begin(), iter2 = files2.begin(); iter1 != files1.end() || iter2 != files2.end();)
  {
    progress->IncrementProgressValue();
    if (iter2 == files2.end() || (iter1 != files1.end() && iter1->path < iter2->path))
    {
      removed.push_back(&*(iter1++));
      continue;
    }
    else if (iter1 == files1.end() || iter2->path < iter1->path)
    {
      added.push_back(&*(iter2++));
      continue;
    }

    progress->IncrementProgressValue();
    std::vector<DiffRange> ranges;
    Error file_error;
    if (!DiffFile(disc1, *iter1, disc2, *iter2, &ranges, &file_error))
    {
      Warn("{}: {}", ToPrintable(iter1->path), file_error.GetDescription());
      result = false;
    }
    else if (!ranges.empty())
    {
      changed.emplace_back(std::make_pair(&*iter1, &*iter2), std::move(ranges));
    }

    ++iter1;
    ++iter2;
  }

  const bool is_same = (notes.empty() && removed.empty() && added.empty() && changed.empty());
  if (args.Has("-json"))
  {
    JSONFileWriter json(stdout);
    const auto write_files = [&json](const char* name, const std::vector<const DiscFile*>& files) {
      json.Key(name);
      json.StartArray();
      for (const DiscFile* file : files)
        json.String(ToPrintable(file->path));
      json.EndArray();
    };

    json.StartObject();
    json.Key("notes");
    json.StartArray();
    for (const std::string& note : notes)
      json.String(note);
    json.EndArray();
    write_files("removed", removed);
    write_files("added", added);
    json.Key("changed");
    json.StartArray();
    for (const auto& [files, ranges] : changed)
    {
      json.StartObject();
      json.Key("file");
      json.String(ToPrintable(files.first->path));
      json.Key("size1");
      json.UInt(files.first->entry.length_le);
      json.Key("size2");
      json.UInt(files.second->entry.length_le);
      json.Key("ranges");
      json.StartArray();
      for (const DiffRange& range : ranges)
      {
        json.StartArray();
        json.UInt(range.start);
        json.UInt(range.end);
        json.EndArray();
      }
      json.EndArray();
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    return (json.Flush(error) && result && is_same);
  }

  for (const std::string& note : notes)
    Print("{}\n", note);
  for (const DiscFile* file : removed)
    Print("Removed: {} ({} bytes)\n", ToPrintable(file->path), file->entry.length_le);
  for (const DiscFile* file : added)
    Print("Added:   {} ({} bytes)\n", ToPrintable(file->path), file->entry.length_le);
  for (const auto& [files, ranges] : changed)
  {
    Print("Changed: {} ({} -> {} bytes), {} range(s)\n", ToPrintable(files.first->path), files.first->entry.length_le,
          files.second->entry.length_le, ranges.size());

    const size_t num_printed = args.Has("-all") ? ranges.size() : std::min(ranges.size(), MAX_PRINTED_RANGES);
    for (size_t i = 0; i < num_printed; i++)
      Print("  0x{:08X}-0x{:08X} ({} bytes)\n", ranges[i].start, ranges[i].end - 1, ranges[i].end - ranges[i].start);
    if (num_printed != ranges.size())
      Print("  ...\n");
  }

  if (is_same && result)
    Print("No differences.\n");

  return (is_same && result);
}
