// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "util/cd_image.h"
#include "util/iso_reader.h"

#include "common/types.h"

#include "fmt/base.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class Error;
class JSONFileWriter;
class ProgressCallback;

namespace DiscTool {

struct Args
{
  std::vector<std::string> positional;
  std::vector<std::pair<std::string_view, std::string>> options;

  bool Has(std::string_view name) const;
  std::string_view Get(std::string_view name, std::string_view default_value = {}) const;

  /// Fails if the option is present, but not a number. The value is unchanged if the option is not present.
  bool GetNumber(std::string_view name, u32* value, Error* error) const;
};

struct Option
{
  const char* name;
  const char* value_name; // null for flags
  const char* help;
};

struct Command
{
  const char* name;
  const char* usage;
  const char* help;
  u32 min_args;
  u32 max_args;
  std::span<const Option> options;
  bool (*function)(const Args& args, Error* error);
};

extern const std::span<const Command> g_disc_commands;
extern const std::span<const Command> g_audio_commands;
extern const std::span<const Command> g_search_commands;
extern const std::span<const Command> g_tim_commands;
extern const std::span<const Command> g_exe_commands;

/// Options which are used by many commands.
inline constexpr Option JSON_OPTION = {"-json", nullptr, "write the result as JSON"};
inline constexpr Option FORCE_OPTION = {"-force", nullptr, "overwrite existing files"};
inline constexpr Option DISC_OPTION = {"-disc", "n", "disc number, for images with multiple discs"};
inline constexpr Option PPF_OPTION = {"-ppf", nullptr, "apply the PPF patch next to the image"};

//////////////////////////////////////////////////////////////////////////
// Output
//////////////////////////////////////////////////////////////////////////

void WriteOutput(std::string_view str);
void WriteMessage(std::string_view str);
std::string VFormat(fmt::string_view fmt, fmt::format_args args);

/// Writes to standard output.
template<typename... T>
ALWAYS_INLINE void Print(fmt::format_string<T...> fmt, T&&... args)
{
  WriteOutput(VFormat(fmt.get(), fmt::make_format_args(args...)));
}

/// Writes a line to standard error.
template<typename... T>
ALWAYS_INLINE void Warn(fmt::format_string<T...> fmt, T&&... args)
{
  WriteMessage(VFormat(fmt.get(), fmt::make_format_args(args...)));
}

/// Progress on standard error, only displayed if it is a terminal.
ProgressCallback* GetProgress();

/// Text from the disc could be in any encoding, and contain control characters.
std::string ToPrintable(std::string_view str);

/// Offset, hex and text columns.
void PrintHexDump(std::span<const u8> data, u32 base);

//////////////////////////////////////////////////////////////////////////
// Discs and files
//////////////////////////////////////////////////////////////////////////

struct DiscFile
{
  std::string path;
  IsoReader::ISODirectoryEntry entry;

  ALWAYS_INLINE u32 GetLSN() const { return entry.location_le; }
  ALWAYS_INLINE u32 GetSectorCount() const { return entry.GetSizeInSectors(); }
};

enum class FileForm : u8
{
  Form1,
  Form2,
  Mixed,
  CDDA,
  Unreadable,
};

struct Disc
{
  std::unique_ptr<CDImage> image;
  IsoReader iso;

  /// Reads a raw sector, which can be in any track.
  bool ReadSector(u32 lsn, std::span<u8, CDImage::RAW_SECTOR_SIZE> sector, CDImage::SubChannelQ* subq = nullptr);

  /// LSNs are relative to the start of track 1, the same as extents in the filesystem.
  u32 GetLBA(u32 lsn) const;

  /// Position on the disc.
  std::string FormatMSF(u32 lsn) const;

  /// Parses a LSN, or a MSF with colons.
  std::optional<u32> ParseLSN(std::string_view str, Error* error) const;

  /// Number of sectors from the start of track 1, excluding lead-out.
  u32 GetSectorCount() const;

  /// Number of sectors in a track. Unlike the length from the image, this excludes the pregap.
  u32 GetTrackLength(u32 track_number) const;

  /// Returns the mode of the track containing the sector, or nothing if it is past the end of the disc.
  std::optional<CDImage::TrackMode> GetTrackMode(u32 lsn) const;

  /// Returns all files on the disc, sorted by path. Directories which cannot be read are reported and skipped, in which
  /// case false is returned.
  bool ListFiles(std::string_view directory, bool include_directories, std::vector<DiscFile>* files);

  /// Accepts either type of slash, and paths with a version.
  std::optional<DiscFile> FindFile(std::string_view path, Error* error);

  /// Checks that the file lies within the image.
  bool IsFileInImage(const DiscFile& file) const;

  /// Only looks at the start of the file if max_sectors is less than its size.
  FileForm GetFileForm(const DiscFile& file, u32 max_sectors);

  /// Reads the file as 2048 byte sectors. Fails for CDDA files.
  bool ReadFile(const DiscFile& file, std::vector<u8>* data, Error* error);
};

const char* GetFileFormName(FileForm form);

/// Removes leading slashes and the version, and replaces backslashes.
std::string NormalizeDiscPath(std::string_view path);

bool OpenImage(const Args& args, const std::string& path, Disc* disc, Error* error);
bool OpenDisc(const Args& args, const std::string& path, Disc* disc, Error* error);

/// Reads from the disc if the -image option is used, otherwise the host.
bool ReadInputFile(const Args& args, const std::string& path, std::vector<u8>* data, Error* error);

/// Sanitizes the components of a path on the disc, and places it in the specified directory.
std::optional<std::string> GetOutputPath(std::string_view directory, std::string_view disc_path, Error* error);

/// Creates the directory for the file, and checks that the file does not exist, unless -force is used.
bool PrepareOutputFile(const Args& args, const std::string& path, Error* error);

//////////////////////////////////////////////////////////////////////////
// Sectors
//////////////////////////////////////////////////////////////////////////

bool HasSectorSync(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector);
ALWAYS_INLINE u8 GetSectorMode(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector)
{
  return sector[15];
}
ALWAYS_INLINE bool IsForm2Sector(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector)
{
  return (GetSectorMode(sector) == 2 && (sector[18] & 0x20) != 0);
}

//////////////////////////////////////////////////////////////////////////
// TIM images
//////////////////////////////////////////////////////////////////////////

struct TIMSection
{
  u32 x, y, width, height; // in VRAM halfwords
  std::vector<u16> data;
};

struct TIMImage
{
  u32 type;
  size_t size; // in the file
  std::optional<TIMSection> clut;
  TIMSection pixels;

  /// If strict is set, anything unusual is rejected, for when it is not known that the data is a TIM.
  static std::optional<TIMImage> Parse(std::span<const u8> data, bool strict, Error* error);

  /// Mode overrides the mode from the header.
  std::vector<std::string> GetReplacementNames(std::optional<u32> mode_override) const;

  /// Saves one image per palette, using the base path with a suffix.
  bool SavePNG(const Args& args, const std::string& base_path, Error* error) const;
};

} // namespace DiscTool
