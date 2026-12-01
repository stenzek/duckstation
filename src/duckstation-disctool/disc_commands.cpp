// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "disctool.h"

#include "core/bios.h"
#include "core/cdrom_subq_replacement.h"
#include "core/game_database.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/cd_image_hasher.h"

#include "common/bcdutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/json_writer.h"
#include "common/md5_digest.h"
#include "common/path.h"
#include "common/progress_callback.h"
#include "common/small_string.h"
#include "common/string_util.h"

#include "libchdr/cdrom.h" // EDC/ECC functions

#include "fmt/format.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>

namespace DiscTool {

static std::string GetPVDString(std::span<const char> str);
static std::string FormatTime(const IsoReader::ISODirectoryEntryDateTime& time);
static std::string FormatSubQ(const CDImage::SubChannelQ& subq);
static std::unique_ptr<CDROMSubQReplacement> LoadSubQReplacement(Disc& disc, Error* error);
static bool ExtractFile(const Args& args, Disc& disc, const DiscFile& file, const std::string& output_path,
                        Error* error);

static bool InfoCommand(const Args& args, Error* error);
static bool ListCommand(const Args& args, Error* error);
static bool ExtractCommand(const Args& args, Error* error);
static bool HashCommand(const Args& args, Error* error);
static bool VerifyCommand(const Args& args, Error* error);
static bool LBACommand(const Args& args, Error* error);
static bool SectorCommand(const Args& args, Error* error);
static bool CheckCommand(const Args& args, Error* error);

// Number of sectors to look at when listing files, reading everything would take too long.
static constexpr u32 LIST_FORM_SECTORS = 32;

static constexpr std::array s_json_options = {JSON_OPTION};
static constexpr std::array s_extract_options = {
  Option{"-out", "dir", "output directory, defaults to the current directory"},
  Option{"-mode", "mode", "auto, data (2048 bytes), mode2 (2336) or raw (2352), auto uses raw for Form 2/CDDA files"},
  FORCE_OPTION,
};
static constexpr std::array s_hash_options = {
  Option{"-tracks", nullptr, "also hash tracks"},
  JSON_OPTION,
};
static constexpr std::array s_sector_options = {
  Option{"-count", "n", "number of sectors"},
  Option{"-out", "file", "write raw sectors to a file instead"},
  FORCE_OPTION,
};
static constexpr std::array s_check_options = {
  Option{"-all", nullptr, "print every problem, instead of the first 10 of each type"},
  JSON_OPTION,
};

static constexpr Command s_disc_commands[] = {
  {"info", "<image>", "Displays tracks, filesystem, executable and game information", 1, 1, s_json_options,
   &InfoCommand},
  {"ls", "<image> [directory]", "Lists files, the form is from the first 32 sectors of each file", 1, 2, s_json_options,
   &ListCommand},
  {"extract", "<image> [file or directory]", "Extracts files", 1, 2, s_extract_options, &ExtractCommand},
  {"hash", "<image> [files...]", "Computes game and achievement hashes, or MD5s of files", 1,
   std::numeric_limits<u32>::max(), s_hash_options, &HashCommand},
  {"verify", "<image>", "Verifies tracks against the disc database", 1, 1, s_json_options, &VerifyCommand},
  {"lba", "<image> <sector or file[+offset]...>", "Translates between sectors and files", 2,
   std::numeric_limits<u32>::max(), s_json_options, &LBACommand},
  {"sector", "<image> <sector>", "Displays raw sectors and subchannel data", 2, 2, s_sector_options, &SectorCommand},
  {"check", "<image>", "Checks sector headers, EDC/ECC and subchannel data", 1, 1, s_check_options, &CheckCommand},
};

const std::span<const Command> g_disc_commands = s_disc_commands;

} // namespace DiscTool

std::string DiscTool::GetPVDString(std::span<const char> str)
{
  std::string_view view(str.data(), str.size());
  view = view.substr(0, view.find('\0'));
  return ToPrintable(StringUtil::StripWhitespace(view));
}

std::string DiscTool::FormatTime(const IsoReader::ISODirectoryEntryDateTime& time)
{
  // As stored on the disc, i.e. without converting the timezone.
  return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", 1900 + time.years_since_1900, time.month, time.day,
                     time.hour, time.minute, time.second);
}

std::string DiscTool::FormatSubQ(const CDImage::SubChannelQ& subq)
{
  return fmt::format("{} (track {:02X} index {:02X} relative {:02X}:{:02X}:{:02X} absolute {:02X}:{:02X}:{:02X}, CRC "
                     "{})",
                     StringUtil::EncodeHex(subq.data.data(), subq.data.size()), subq.track_number_bcd,
                     subq.index_number_bcd, subq.relative_minute_bcd, subq.relative_second_bcd, subq.relative_frame_bcd,
                     subq.absolute_minute_bcd, subq.absolute_second_bcd, subq.absolute_frame_bcd,
                     subq.IsCRCValid() ? "valid" : "invalid");
}

std::unique_ptr<CDROMSubQReplacement> DiscTool::LoadSubQReplacement(Disc& disc, Error* error)
{
  std::unique_ptr<CDROMSubQReplacement> ret;
  const std::string serial = GameDatabase::GetSerialForDisc(disc.image.get());
  const GameDatabase::Entry* const entry = GameDatabase::GetEntryForSerial(serial);
  CDROMSubQReplacement::LoadForImage(&ret, disc.image.get(), serial, entry ? entry->title : std::string_view(),
                                     entry ? entry->GetSaveTitle() : std::string_view(), error);
  return ret;
}

bool DiscTool::InfoCommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenImage(args, args.positional[0], &disc, error))
    return false;

  Error iso_error;
  const bool has_iso = disc.iso.Open(disc.image.get(), 1, &iso_error);

  std::string serial, exe_name;
  GameHash hash = 0;
  std::optional<std::array<u8, 16>> achievements_hash;
  std::vector<u8> exe_data, system_cnf;
  const GameDatabase::Entry* game = nullptr;
  bool has_exe = false;
  if (has_iso)
  {
    disc.iso.ReadFile("SYSTEM.CNF", &system_cnf, IsoReader::ReadMode::Data);
    has_exe = (System::GetGameDetailsFromImage(disc.image.get(), &serial, &hash, &achievements_hash) &&
               System::ReadExecutableFromImage(disc.image.get(), &exe_name, &exe_data) && !exe_name.empty());
    if (has_exe)
      game = GameDatabase::GetEntryForGameDetails(serial, hash);
  }

  const DiscRegion region = System::GetRegionForImage(disc.image.get());
  const std::string_view system_cnf_str(reinterpret_cast<const char*>(system_cnf.data()), system_cnf.size());
  const IsoReader::ISOPrimaryVolumeDescriptor& pvd = disc.iso.GetPVD();
  const std::pair<const char*, std::string> pvd_strings[] = {
    {"system", GetPVDString(pvd.system_identifier)},
    {"volume", GetPVDString(pvd.volume_identifier)},
    {"volumeSet", GetPVDString(pvd.volume_set_identifier)},
    {"publisher", GetPVDString(pvd.publisher_identifier)},
    {"preparer", GetPVDString(pvd.data_preparer_identifier)},
    {"application", GetPVDString(pvd.application_identifier)},
    {"creationTime", GetPVDString(std::span<const char>(pvd.volume_creation_time.year, 16))},
  };

  BIOS::PSEXEHeader exe_header = {};
  const bool has_exe_header = (exe_data.size() >= sizeof(exe_header));
  if (has_exe_header)
    std::memcpy(&exe_header, exe_data.data(), sizeof(exe_header));
  const std::pair<const char*, u32> exe_fields[] = {
    {"pc", exe_header.initial_pc},
    {"gp", exe_header.initial_gp},
    {"loadAddress", exe_header.load_address},
    {"loadSize", exe_header.file_size},
    {"fillAddress", exe_header.memfill_start},
    {"fillSize", exe_header.memfill_size},
    {"sp", exe_header.initial_sp_base + exe_header.initial_sp_offset},
  };

  std::vector<const char*> traits;
  if (game)
  {
    for (u32 i = 0; i < static_cast<u32>(GameDatabase::Trait::MaxCount); i++)
    {
      const GameDatabase::Trait trait = static_cast<GameDatabase::Trait>(i);
      if (game->HasTrait(trait))
        traits.push_back(GameDatabase::GetTraitName(trait));
    }
  }

  if (args.Has("-json"))
  {
    JSONFileWriter json(stdout);
    json.StartObject();
    json.Key("region");
    json.String(Settings::GetDiscRegionName(region));
    json.Key("sectors");
    json.UInt(disc.GetSectorCount());
    json.Key("hasSubchannel");
    json.Bool(disc.image->HasSubchannelData());
    json.Key("tracks");
    json.StartArray();
    for (const CDImage::Track& track : disc.image->GetTracks())
    {
      json.StartObject();
      json.Key("number");
      json.UInt(track.track_number);
      json.Key("mode");
      json.String(CDImage::GetTrackModeDisplayName(track.mode));
      json.Key("lsn");
      json.UInt(track.start_lba - disc.GetLBA(0));
      json.Key("length");
      json.UInt(disc.GetTrackLength(track.track_number));
      json.EndObject();
    }
    json.EndArray();
    json.Key("pvd");
    if (has_iso)
    {
      json.StartObject();
      for (const auto& [name, value] : pvd_strings)
      {
        json.Key(name);
        json.String(value);
      }
      json.EndObject();
    }
    else
    {
      json.Null();
    }
    json.Key("systemCNF");
    json.String(ToPrintable(system_cnf_str));
    json.Key("serial");
    json.String(ToPrintable(serial));
    json.Key("executable");
    if (has_exe && has_exe_header)
    {
      json.StartObject();
      json.Key("name");
      json.String(ToPrintable(exe_name));
      json.Key("size");
      json.UInt(exe_data.size());
      for (const auto& [name, value] : exe_fields)
      {
        json.Key(name);
        json.UInt(value);
      }
      json.EndObject();
    }
    else
    {
      json.Null();
    }
    json.Key("hash");
    json.Format("{:016X}", hash);
    json.Key("achievementsHash");
    if (achievements_hash.has_value())
      json.Hex(achievements_hash->data(), achievements_hash->size());
    else
      json.Null();
    json.Key("title");
    json.String(game ? game->title : std::string_view());
    json.Key("traits");
    json.StartArray();
    for (const char* trait : traits)
      json.String(trait);
    json.EndArray();
    json.EndObject();
    return json.Flush(error);
  }

  Print("Region:      {}\n", Settings::GetDiscRegionName(region));
  Print("Sectors:     {} ({})\n", disc.GetSectorCount(), disc.FormatMSF(disc.GetSectorCount()));
  Print("Subchannel:  {}\n", disc.image->HasSubchannelData() ? "present" : "generated");
  if (disc.image->HasSubImages())
    Print("Disc:        {} of {}\n", disc.image->GetCurrentSubImage() + 1, disc.image->GetSubImageCount());

  Print("\nTracks:\n");
  for (const CDImage::Index& index : disc.image->GetIndices())
  {
    if (index.track_number == CDImage::LEAD_OUT_TRACK_NUMBER || index.start_lba_on_disc < disc.GetLBA(0))
      continue;

    const u32 lsn = index.start_lba_on_disc - disc.GetLBA(0);
    Print("  Track {:2} Index {}: {:<14} LSN {:6} ({}), {:6} sectors{}\n", index.track_number, index.index_number,
          CDImage::GetTrackModeDisplayName(index.mode), lsn, disc.FormatMSF(lsn), index.length,
          index.is_pregap ? " (pregap)" : "");
  }

  if (!has_iso)
  {
    Print("\nNo filesystem: {}\n", iso_error.GetDescription());
    return true;
  }

  Print("\nVolume descriptor:\n");
  for (const auto& [name, value] : pvd_strings)
    Print("  {:<13} {}\n", name, value);

  if (!system_cnf.empty())
  {
    Print("\nSYSTEM.CNF:\n");
    for (const std::string_view line : StringUtil::SplitString(system_cnf_str, '\n'))
      Print("  {}\n", ToPrintable(StringUtil::StripWhitespace(line.substr(0, line.find('\0')))));
  }

  if (!has_exe)
  {
    Print("\nNo executable found.\n");
    return true;
  }

  Print("\nExecutable {} ({} bytes):\n", ToPrintable(exe_name), exe_data.size());
  for (const auto& [name, value] : exe_fields)
    Print("  {:<13} {:08X}\n", name, value);

  Print("\nSerial:      {}\n", ToPrintable(serial));
  Print("Game hash:   {:016X}\n", hash);
  if (achievements_hash.has_value())
    Print("RA hash:     {}\n", StringUtil::EncodeHex(achievements_hash->data(), achievements_hash->size()));
  Print("Title:       {}\n", game ? game->title : std::string_view("not in database"));
  for (const char* trait : traits)
    Print("Trait:       {}\n", trait);

  return true;
}

bool DiscTool::ListCommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenDisc(args, args.positional[0], &disc, error))
    return false;

  std::string directory;
  if (args.positional.size() > 1)
  {
    const std::optional<DiscFile> file = disc.FindFile(args.positional[1], error);
    if (!file.has_value())
      return false;

    if (!file->entry.IsDirectory())
    {
      Error::SetStringFmt(error, "'{}' is not a directory", args.positional[1]);
      return false;
    }

    directory = file->path;
  }

  JSONFileWriter json(stdout);
  const bool use_json = args.Has("-json");
  if (use_json)
    json.StartArray();
  else
    Print("{:>7}  {:<8}  {:>10}  {:<19}  {:<10}  {}\n", "LSN", "MSF", "Size", "Date", "Form", "Path");

  std::vector<DiscFile> files;
  const bool result = disc.ListFiles(directory, true, &files);
  for (const DiscFile& file : files)
  {
    const bool is_directory = file.entry.IsDirectory();
    const char* const form = is_directory ? "Directory" : GetFileFormName(disc.GetFileForm(file, LIST_FORM_SECTORS));
    if (use_json)
    {
      json.StartObject();
      json.Key("path");
      json.String(ToPrintable(file.path));
      json.Key("lsn");
      json.UInt(file.GetLSN());
      json.Key("size");
      json.UInt(file.entry.length_le);
      json.Key("date");
      json.String(FormatTime(file.entry.recoding_time));
      json.Key("form");
      json.String(form);
      json.EndObject();
    }
    else
    {
      Print("{:>7}  {}  {:>10}  {}  {:<10}  {}\n", file.GetLSN(), disc.FormatMSF(file.GetLSN()), file.entry.length_le,
            FormatTime(file.entry.recoding_time), form, ToPrintable(file.path));
    }
  }

  if (!use_json)
    return result;

  json.EndArray();
  return (json.Flush(error) && result);
}

bool DiscTool::ExtractFile(const Args& args, Disc& disc, const DiscFile& file, const std::string& output_path,
                           Error* error)
{
  if (!disc.IsFileInImage(file))
  {
    Error::SetStringView(error, "File extends past the end of the image.");
    return false;
  }

  const std::string_view mode_name = args.Get("-mode", "auto");
  const bool is_audio = (disc.GetTrackMode(file.GetLSN()) == CDImage::TrackMode::Audio);
  const bool is_auto = (mode_name == "auto");
  IsoReader::ReadMode mode;
  if (is_auto || mode_name == "data")
  {
    // Data is the only mode that loses anything, so have to check the whole file first.
    const FileForm form = disc.GetFileForm(file, std::numeric_limits<u32>::max());
    mode = (is_auto && (form == FileForm::Form2 || form == FileForm::Mixed || form == FileForm::CDDA)) ?
             IsoReader::ReadMode::Raw :
             IsoReader::ReadMode::Data;
    if (is_auto && mode == IsoReader::ReadMode::Raw)
      Warn("{}: {} file, extracting as raw sectors.", ToPrintable(file.path), GetFileFormName(form));
    else if (form == FileForm::Form2 || form == FileForm::Mixed)
      Warn("{}: Form 2 sectors are truncated to 2048 bytes.", ToPrintable(file.path));
  }
  else
  {
    mode = (mode_name == "raw") ? IsoReader::ReadMode::Raw : IsoReader::ReadMode::Mode2;
  }

  if (is_audio && mode != IsoReader::ReadMode::Raw)
  {
    Error::SetStringView(error, "File is in an audio track, use raw mode.");
    return false;
  }

  if (!PrepareOutputFile(args, output_path, error))
    return false;

  FileSystem::AtomicRenamedFile fp = FileSystem::CreateAtomicRenamedFile(output_path, error);
  if (!fp)
    return false;

  if (!disc.iso.WriteFileToStream(file.entry, fp.get(), mode, error, GetProgress()))
  {
    FileSystem::DiscardAtomicRenamedFile(fp);
    return false;
  }

  return FileSystem::CommitAtomicRenamedFile(fp, error);
}

bool DiscTool::ExtractCommand(const Args& args, Error* error)
{
  const std::string_view mode = args.Get("-mode", "auto");
  if (mode != "auto" && mode != "data" && mode != "mode2" && mode != "raw")
  {
    Error::SetStringFmt(error, "Invalid mode '{}'", mode);
    return false;
  }

  Disc disc;
  if (!OpenDisc(args, args.positional[0], &disc, error))
    return false;

  std::optional<DiscFile> file = disc.FindFile((args.positional.size() > 1) ? args.positional[1] : "", error);
  if (!file.has_value())
    return false;

  std::vector<DiscFile> files;
  bool listed = true;
  if (file->entry.IsDirectory())
    listed = disc.ListFiles(file->path, false, &files);
  else
    files.push_back(std::move(file.value()));

  u32 num_failed = 0;
  for (const DiscFile& current : files)
  {
    Error file_error;
    const std::optional<std::string> path = GetOutputPath(args.Get("-out"), current.path, &file_error);
    if (!path.has_value() || !ExtractFile(args, disc, current, path.value(), &file_error))
    {
      Warn("{}: {}", ToPrintable(current.path), file_error.GetDescription());
      num_failed++;
      continue;
    }

    Print("{}\n", path.value());
  }

  if (num_failed > 0 || !listed)
  {
    Error::SetStringFmt(error, "Failed to extract {} of {} files{}.", num_failed, files.size(),
                        listed ? "" : ", and some directories could not be read");
    return false;
  }

  return true;
}

bool DiscTool::HashCommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenImage(args, args.positional[0], &disc, error))
    return false;

  std::vector<std::pair<std::string, std::string>> hashes;
  const auto add_md5 = [&hashes](std::string name, std::span<const u8> data) {
    const std::array<u8, MD5Digest::DIGEST_SIZE> digest = MD5Digest::HashData(data);
    hashes.emplace_back(std::move(name), StringUtil::EncodeHex(digest.data(), digest.size()));
  };

  if (args.positional.size() > 1)
  {
    if (!disc.iso.Open(disc.image.get(), 1, error))
      return false;

    for (size_t i = 1; i < args.positional.size(); i++)
    {
      std::vector<u8> data;
      const std::optional<DiscFile> file = disc.FindFile(args.positional[i], error);
      if (!file.has_value() || !disc.ReadFile(file.value(), &data, error))
        return false;

      add_md5(ToPrintable(file->path), data);
    }
  }
  else
  {
    std::string serial, exe_name;
    GameHash hash;
    std::optional<std::array<u8, 16>> achievements_hash;
    std::vector<u8> exe_data;
    if (System::GetGameDetailsFromImage(disc.image.get(), &serial, &hash, &achievements_hash) &&
        System::ReadExecutableFromImage(disc.image.get(), &exe_name, &exe_data) && !exe_name.empty())
    {
      hashes.emplace_back("serial", ToPrintable(serial));
      hashes.emplace_back("game", fmt::format("{:016X}", hash));
      if (achievements_hash.has_value())
      {
        hashes.emplace_back("achievements",
                            StringUtil::EncodeHex(achievements_hash->data(), achievements_hash->size()));
      }
      add_md5(ToPrintable(exe_name), exe_data);
    }
    else if (!args.Has("-tracks"))
    {
      Error::SetStringView(error, "Image does not have an executable.");
      return false;
    }
  }

  if (args.Has("-tracks"))
  {
    for (const CDImage::Track& track : disc.image->GetTracks())
    {
      CDImageHasher::Hash hash;
      if (!CDImageHasher::GetTrackHash(disc.image.get(), static_cast<u8>(track.track_number), &hash, GetProgress(),
                                       error))
      {
        return false;
      }

      hashes.emplace_back(fmt::format("track{:02}", track.track_number), CDImageHasher::HashToString(hash));
    }
  }

  if (!args.Has("-json"))
  {
    for (const auto& [name, value] : hashes)
      Print("{}  {}\n", value, name);
    return true;
  }

  JSONFileWriter json(stdout);
  json.StartObject();
  for (const auto& [name, value] : hashes)
  {
    json.Key(name);
    json.String(value);
  }
  json.EndObject();
  return json.Flush(error);
}

bool DiscTool::VerifyCommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenImage(args, args.positional[0], &disc, error))
    return false;

  const std::string serial = GameDatabase::GetSerialForDisc(disc.image.get());
  GameDatabase::TrackVerificationResult result;
  if (!GameDatabase::VerifyImage(disc.image.get(), serial, &result, GetProgress(), error))
    return false;

  const bool all_match = (result.expected_track_count == result.track_hashes.size() &&
                          std::ranges::all_of(result.track_matches, [](bool value) { return value; }));
  if (args.Has("-json"))
  {
    JSONFileWriter json(stdout);
    json.StartObject();
    json.Key("serial");
    json.String(ToPrintable(serial));
    json.Key("matchedSerial");
    json.String(result.serial);
    json.Key("summary");
    json.String(result.summary);
    json.Key("expectedTrackCount");
    json.UInt(result.expected_track_count);
    json.Key("verified");
    json.Bool(all_match);
    json.Key("tracks");
    json.StartArray();
    for (size_t i = 0; i < result.track_hashes.size(); i++)
    {
      json.StartObject();
      json.Key("hash");
      json.String(CDImageHasher::HashToString(result.track_hashes[i]));
      json.Key("match");
      json.Bool(result.track_matches[i]);
      json.EndObject();
    }
    json.EndArray();
    json.EndObject();
    return (json.Flush(error) && all_match);
  }

  for (size_t i = 0; i < result.track_hashes.size(); i++)
  {
    Print("Track {:2}: {} {}\n", i + 1, CDImageHasher::HashToString(result.track_hashes[i]),
          result.track_matches[i] ? "OK" : "MISMATCH");
  }

  Print("Serial:   {}{}\n", result.serial.empty() ? std::string_view("unknown") : std::string_view(result.serial),
        (result.serial == serial) ? "" : " (does not match image)");
  if (!result.summary.empty())
    Print("{}\n", result.summary);

  return all_match;
}

bool DiscTool::LBACommand(const Args& args, Error* error)
{
  Disc disc;
  if (!OpenDisc(args, args.positional[0], &disc, error))
    return false;

  JSONFileWriter json(stdout);
  const bool use_json = args.Has("-json");
  if (use_json)
    json.StartArray();

  std::vector<DiscFile> files;
  disc.ListFiles({}, true, &files);
  for (size_t i = 1; i < args.positional.size(); i++)
  {
    const std::string& arg = args.positional[i];

    // Offsets are in terms of 2048 byte sectors, the same as the sizes in the filesystem.
    std::string file_path;
    u32 file_offset = 0;
    std::optional<u32> lsn = disc.ParseLSN(arg, nullptr);
    if (!lsn.has_value())
    {
      std::optional<DiscFile> file = disc.FindFile(arg, error);
      const std::string::size_type plus_pos = arg.rfind('+');
      if (!file.has_value() && plus_pos != std::string::npos)
      {
        std::string_view end;
        const std::optional<u32> offset =
          StringUtil::FromCharsWithOptionalBase<u32>(std::string_view(arg).substr(plus_pos + 1), -1, &end);
        if (!offset.has_value() || !end.empty())
        {
          Error::SetStringFmt(error, "Invalid offset in '{}'", arg);
          return false;
        }

        file = disc.FindFile(std::string_view(arg).substr(0, plus_pos), error);
        file_offset = offset.value();
      }

      if (!file.has_value())
        return false;

      if (file_offset >= std::max(file->entry.length_le, 1u))
      {
        Error::SetStringFmt(error, "Offset is past the end of '{}' ({} bytes)", file->path, file->entry.length_le);
        return false;
      }

      lsn = file->GetLSN() + (file_offset / IsoReader::SECTOR_SIZE);
      file_path = std::move(file->path);
    }
    else
    {
      const auto iter = std::ranges::find_if(files, [&lsn](const DiscFile& file) {
        return (lsn.value() >= file.GetLSN() && (lsn.value() - file.GetLSN()) < file.GetSectorCount());
      });
      if (iter != files.end())
      {
        file_path = iter->path;
        file_offset = (lsn.value() - iter->GetLSN()) * IsoReader::SECTOR_SIZE;
      }
    }

    if (use_json)
    {
      json.StartObject();
      json.Key("lsn");
      json.UInt(lsn.value());
      json.Key("msf");
      json.String(disc.FormatMSF(lsn.value()));
      json.Key("file");
      json.String(ToPrintable(file_path));
      json.Key("offset");
      json.UInt(file_offset);
      json.EndObject();
    }
    else
    {
      Print("LSN {} ({}): ", lsn.value(), disc.FormatMSF(lsn.value()));
      if (file_path.empty())
        Print("{}\n", (lsn.value() < disc.GetSectorCount()) ? "not in a file" : "past the end of the disc");
      else
        Print("{}+0x{:X}\n", ToPrintable(file_path), file_offset);
    }
  }

  if (!use_json)
    return true;

  json.EndArray();
  return json.Flush(error);
}

bool DiscTool::SectorCommand(const Args& args, Error* error)
{
  Disc disc;
  u32 count = 1;
  if (!OpenImage(args, args.positional[0], &disc, error) || !args.GetNumber("-count", &count, error))
    return false;

  const std::optional<u32> start_lsn = disc.ParseLSN(args.positional[1], error);
  if (!start_lsn.has_value())
    return false;

  if (start_lsn.value() >= disc.GetSectorCount() || count > (disc.GetSectorCount() - start_lsn.value()))
  {
    Error::SetStringFmt(error, "Sector is past the end of the disc ({} sectors)", disc.GetSectorCount());
    return false;
  }

  FileSystem::ManagedCFilePtr fp;
  std::unique_ptr<CDROMSubQReplacement> subq_replacement;
  if (args.Has("-out"))
  {
    const std::string path(args.Get("-out"));
    if (!PrepareOutputFile(args, path, error) || !(fp = FileSystem::OpenManagedCFile(path.c_str(), "wb", error)))
      return false;
  }
  else
  {
    Error subq_error;
    subq_replacement = LoadSubQReplacement(disc, &subq_error);
    if (subq_error.IsValid())
      Warn("{}", subq_error.GetDescription());
  }

  for (u32 i = 0; i < count; i++)
  {
    const u32 lsn = start_lsn.value() + i;
    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    CDImage::SubChannelQ subq;
    if (!disc.ReadSector(lsn, sector, &subq))
    {
      Error::SetStringFmt(error, "Failed to read sector {}", lsn);
      return false;
    }

    if (fp)
    {
      if (std::fwrite(sector.data(), sector.size(), 1, fp.get()) != 1)
      {
        Error::SetErrno(error, "fwrite() failed: ", errno);
        return false;
      }

      continue;
    }

    const CDImage::TrackMode track_mode = disc.GetTrackMode(lsn).value();
    Print("LSN {} ({}), {}:\n", lsn, disc.FormatMSF(lsn), CDImage::GetTrackModeDisplayName(track_mode));
    if (track_mode != CDImage::TrackMode::Audio)
    {
      Print("  Header:    {:02X}:{:02X}:{:02X} mode {}{}\n", sector[12], sector[13], sector[14], GetSectorMode(sector),
            HasSectorSync(sector) ? "" : " (sync is invalid)");
      if (GetSectorMode(sector) == 2)
      {
        Print("  Subheader: file {} channel {} submode 0x{:02X}", sector[16], sector[17], sector[18]);
        static constexpr const char* submode_names[] = {"EOR",     "video", "audio",    "data",
                                                        "trigger", "form2", "realtime", "EOF"};
        for (u32 bit = 0; bit < std::size(submode_names); bit++)
        {
          if (sector[18] & (1u << bit))
            Print(" {}", submode_names[bit]);
        }
        Print(" coding 0x{:02X}\n", sector[19]);
      }
    }

    Print("  SubQ:      {}\n", FormatSubQ(subq));
    if (const CDImage::SubChannelQ* replacement =
          subq_replacement ? subq_replacement->GetReplacementSubQ(disc.GetLBA(lsn)) : nullptr)
    {
      Print("  Replaced:  {}\n", FormatSubQ(*replacement));
    }

    PrintHexDump(sector, 0);
  }

  if (fp && std::fflush(fp.get()) != 0)
  {
    Error::SetErrno(error, "fflush() failed: ", errno);
    return false;
  }

  return true;
}

bool DiscTool::CheckCommand(const Args& args, Error* error)
{
  enum Problem : u8
  {
    ReadError,
    BadSync,
    BadHeader,
    BadMode,
    BadSubheader,
    BadEDC,
    BadECC,
    BadSubQ,
    ProblemCount,
  };
  static constexpr std::array<const char*, ProblemCount> problem_names = {
    {"read error", "invalid sync", "header position mismatch", "invalid mode", "subheader copies differ",
     "EDC mismatch", "ECC mismatch", "SubQ CRC mismatch"}};
  static constexpr size_t MAX_PRINTED_PROBLEMS = 10;

  Disc disc;
  if (!OpenImage(args, args.positional[0], &disc, error))
    return false;

  std::array<std::vector<u32>, ProblemCount> problems;
  u32 num_checked = 0, num_unchecked = 0, num_form2_without_edc = 0;
  const u32 sector_count = disc.GetSectorCount();
  const u32 update_interval = std::max(sector_count / 100u, 1u);
  ProgressCallback* const progress = GetProgress();
  progress->SetState("Checking sectors...", 0, sector_count);

  for (u32 lsn = 0; lsn < sector_count; lsn++)
  {
    if ((lsn % update_interval) == 0)
      progress->SetProgressValue(lsn);

    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    CDImage::SubChannelQ subq;
    if (!disc.ReadSector(lsn, sector, &subq))
    {
      problems[ReadError].push_back(lsn);
      continue;
    }

    if (disc.image->HasSubchannelData() && !subq.IsCRCValid())
      problems[BadSubQ].push_back(lsn);

    const CDImage::Index* const index = disc.image->GetIndexForDiscPosition(disc.GetLBA(lsn));
    if (index->mode == CDImage::TrackMode::Audio)
      continue;

    // Anything else has a generated header, and implicit pregaps have no data at all.
    if ((index->mode != CDImage::TrackMode::Mode1Raw && index->mode != CDImage::TrackMode::Mode2Raw) ||
        index->file_sector_size == 0)
    {
      num_unchecked++;
      continue;
    }

    num_checked++;
    if (!HasSectorSync(sector))
    {
      problems[BadSync].push_back(lsn);
      continue;
    }

    const auto [minute, second, frame] = CDImage::Position::FromLBA(disc.GetLBA(lsn)).ToBCD();
    if (sector[12] != minute || sector[13] != second || sector[14] != frame)
      problems[BadHeader].push_back(lsn);

    const auto check_edc = [&sector](u32 start, u32 size) {
      u32 edc;
      std::memcpy(&edc, &sector[start + size], sizeof(edc));
      return (edc == edc_compute(&sector[start], size));
    };

    const u8 mode = GetSectorMode(sector);
    bool has_ecc = true;
    if (mode == 1)
    {
      if (!check_edc(0, 2064))
        problems[BadEDC].push_back(lsn);
    }
    else if (mode == 2)
    {
      if (std::memcmp(&sector[16], &sector[20], 4) != 0)
        problems[BadSubheader].push_back(lsn);

      has_ecc = !IsForm2Sector(sector);
      if (has_ecc)
      {
        if (!check_edc(16, 2056))
          problems[BadEDC].push_back(lsn);
      }
      else if (std::all_of(&sector[2348], &sector[2348] + sizeof(u32), [](u8 value) { return value == 0; }))
      {
        // Optional for Form 2.
        num_form2_without_edc++;
      }
      else if (!check_edc(16, 2332))
      {
        problems[BadEDC].push_back(lsn);
      }
    }
    else
    {
      problems[BadMode].push_back(lsn);
      has_ecc = false;
    }

    if (has_ecc)
    {
      std::array<u8, CDImage::RAW_SECTOR_SIZE> expected = sector;
      ecc_generate(expected.data());
      if (expected != sector)
        problems[BadECC].push_back(lsn);
    }
  }

  Error subq_error;
  const std::unique_ptr<CDROMSubQReplacement> subq_replacement = LoadSubQReplacement(disc, &subq_error);
  if (subq_error.IsValid())
    Warn("{}", subq_error.GetDescription());

  std::vector<u32> replaced_subq;
  for (u32 lsn = 0; subq_replacement && lsn < sector_count; lsn++)
  {
    if (subq_replacement->GetReplacementSubQ(disc.GetLBA(lsn)))
      replaced_subq.push_back(lsn);
  }

  const bool result = std::ranges::all_of(problems, [](const std::vector<u32>& it) { return it.empty(); });
  if (args.Has("-json"))
  {
    JSONFileWriter json(stdout);
    const auto write_sectors = [&json](const char* name, const std::vector<u32>& sectors) {
      json.Key(name);
      json.StartArray();
      for (const u32 lsn : sectors)
        json.UInt(lsn);
      json.EndArray();
    };

    json.StartObject();
    json.Key("checked");
    json.UInt(num_checked);
    json.Key("notCheckable");
    json.UInt(num_unchecked);
    json.Key("form2WithoutEDC");
    json.UInt(num_form2_without_edc);
    json.Key("problems");
    json.StartObject();
    for (u32 i = 0; i < ProblemCount; i++)
      write_sectors(problem_names[i], problems[i]);
    json.EndObject();
    write_sectors("replacedSubQ", replaced_subq);
    json.EndObject();
    return (json.Flush(error) && result);
  }

  Print("Data sectors checked:        {}\n", num_checked);
  Print("Data sectors not checkable:  {}\n", num_unchecked);
  Print("Form 2 sectors without EDC:  {}\n", num_form2_without_edc);
  const size_t max_printed = args.Has("-all") ? std::numeric_limits<size_t>::max() : MAX_PRINTED_PROBLEMS;
  const auto print_sectors = [&disc, &max_printed](const char* name, const std::vector<u32>& sectors) {
    if (sectors.empty())
      return;

    Print("{} sectors: {}\n", sectors.size(), name);
    for (size_t i = 0; i < std::min(sectors.size(), max_printed); i++)
      Print("  LSN {} ({})\n", sectors[i], disc.FormatMSF(sectors[i]));
    if (sectors.size() > max_printed)
      Print("  ...\n");
  };
  for (u32 i = 0; i < ProblemCount; i++)
    print_sectors(problem_names[i], problems[i]);
  print_sectors("SubQ replaced by SBI/LSD", replaced_subq);
  Print("{}\n", result ? "No problems found." : "Problems were found.");
  return result;
}
