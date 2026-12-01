// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "disctool.h"

#include "core/core.h"
#include "core/core_private.h"

#include "scmversion/scmversion.h"

#include "util/shiftjis.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/progress_callback.h"
#include "common/small_string.h"
#include "common/string_util.h"

#include "fmt/format.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace DiscTool {

namespace {

class ConsoleProgress final : public ProgressCallback
{
protected:
  void StateChanged(StateChange changed) override
  {
    // Nested states are flattened.
    const u32 percent = static_cast<u32>((static_cast<u64>(m_progress_value) * 100) / std::max(m_progress_range, 1u));
    if (percent == m_last_percent && !(changed & STATE_CHANGE_STATUS_TEXT))
      return;

    m_last_percent = percent;
    std::fprintf(stderr, "\r\033[K%s %u%%", m_status_text.c_str(), percent);
    m_active = true;
  }

public:
  void Finish()
  {
    if (!m_active)
      return;

    std::fputs("\r\033[K", stderr);
    m_active = false;
  }

private:
  u32 m_last_percent = 0;
  bool m_active = false;
};

struct Locals
{
  ConsoleProgress progress;
  bool is_interactive = false;
};

} // namespace

static void LogCallback(void* param, Log::MessageCategory category, const char* function_name,
                        std::string_view message);
static void PrintUsage(const char* program);
static void PrintCommandUsage(const char* program, const Command& command);
static const Command* FindCommand(std::string_view name);
static bool ParseArgs(const Command& command, int argc, char* argv[], Args* args, Error* error);
static bool Initialize(Error* error);

static constexpr std::array s_common_options = {DISC_OPTION, PPF_OPTION};

static Locals s_locals;

static std::array<std::span<const Command>, 5> GetCommandGroups()
{
  return {g_disc_commands, g_audio_commands, g_tim_commands, g_search_commands, g_exe_commands};
}

} // namespace DiscTool

//////////////////////////////////////////////////////////////////////////
// Arguments
//////////////////////////////////////////////////////////////////////////

bool DiscTool::Args::Has(std::string_view name) const
{
  return std::ranges::any_of(options, [&name](const auto& it) { return it.first == name; });
}

std::string_view DiscTool::Args::Get(std::string_view name, std::string_view default_value) const
{
  const auto iter = std::ranges::find_if(options, [&name](const auto& it) { return it.first == name; });
  return (iter != options.end()) ? std::string_view(iter->second) : default_value;
}

bool DiscTool::Args::GetNumber(std::string_view name, u32* value, Error* error) const
{
  if (!Has(name))
    return true;

  std::string_view end;
  const std::optional<u32> parsed = StringUtil::FromCharsWithOptionalBase<u32>(Get(name), -1, &end);
  if (!parsed.has_value() || !end.empty())
  {
    Error::SetStringFmt(error, "Invalid value for {}: {}", name, Get(name));
    return false;
  }

  *value = parsed.value();
  return true;
}

const DiscTool::Command* DiscTool::FindCommand(std::string_view name)
{
  for (const std::span<const Command>& group : GetCommandGroups())
  {
    const auto iter = std::ranges::find_if(group, [&name](const Command& it) { return name == it.name; });
    if (iter != group.end())
      return &*iter;
  }

  return nullptr;
}

bool DiscTool::ParseArgs(const Command& command, int argc, char* argv[], Args* args, Error* error)
{
  bool no_more_options = false;
  for (int i = 2; i < argc; i++)
  {
    const std::string_view arg = argv[i];
    if (no_more_options || arg.size() < 2 || arg[0] != '-')
    {
      args->positional.emplace_back(arg);
      continue;
    }

    if (arg == "--")
    {
      no_more_options = true;
      continue;
    }

    const auto matches = [&arg](const Option& it) { return arg == it.name; };
    const Option* option = nullptr;
    if (const auto iter = std::ranges::find_if(command.options, matches); iter != command.options.end())
      option = &*iter;
    else if (const auto iter2 = std::ranges::find_if(s_common_options, matches); iter2 != s_common_options.end())
      option = &*iter2;

    if (!option)
    {
      Error::SetStringFmt(error, "Unknown option {}", arg);
      return false;
    }

    std::string value;
    if (option->value_name)
    {
      if ((i + 1) >= argc)
      {
        Error::SetStringFmt(error, "Missing value for {}", arg);
        return false;
      }

      value = argv[++i];
    }

    args->options.emplace_back(option->name, std::move(value));
  }

  if (args->positional.size() < command.min_args || args->positional.size() > command.max_args)
  {
    Error::SetStringFmt(error, "Incorrect number of arguments, see '{} -help'", command.name);
    return false;
  }

  return true;
}

void DiscTool::PrintUsage(const char* program)
{
  Print("DuckStation Disc Tool Version {} ({})\n", g_scm_tag_str, g_scm_branch_str);
  Print("https://github.com/stenzek/duckstation\n\n");
  Print("Usage: {} <command> [options] <arguments>\n\nCommands:\n", Path::GetFileName(program));
  for (const std::span<const Command>& group : GetCommandGroups())
  {
    for (const Command& command : group)
      Print("  {:<9} {}\n", command.name, command.help);
  }

  Print(
    "\nUse '{} <command> -help' for the options of a command.\n"
    "Sectors are ISO LSNs (decimal or 0x hex), or MM:SS:FF, where LSN 0 is the start of track 1, usually 00:02:00.\n"
    "Use '--' before arguments that start with a dash.\n",
    Path::GetFileName(program));
}

void DiscTool::PrintCommandUsage(const char* program, const Command& command)
{
  Print("Usage: {} {} {}\n\n{}.\n\nOptions:\n", Path::GetFileName(program), command.name, command.usage, command.help);

  static constexpr auto print_option = [](const Option& option) {
    Print("  {:<20} {}\n",
          TinyString::from_format("{} {}", option.name, option.value_name ? option.value_name : "").view(),
          option.help);
  };
  for (const Option& option : command.options)
    print_option(option);
  for (const Option& option : s_common_options)
    print_option(option);
}

//////////////////////////////////////////////////////////////////////////
// Output
//////////////////////////////////////////////////////////////////////////

void DiscTool::WriteOutput(std::string_view str)
{
  s_locals.progress.Finish();
  std::fwrite(str.data(), 1, str.size(), stdout);
}

void DiscTool::WriteMessage(std::string_view str)
{
  s_locals.progress.Finish();
  std::fprintf(stderr, "%.*s\n", static_cast<int>(str.size()), str.data());
}

std::string DiscTool::VFormat(fmt::string_view fmt, fmt::format_args args)
{
  return fmt::vformat(fmt, args);
}

ProgressCallback* DiscTool::GetProgress()
{
  return s_locals.is_interactive ? &s_locals.progress : ProgressCallback::NullProgressCallback;
}

void DiscTool::LogCallback(void* param, Log::MessageCategory category, const char* function_name,
                           std::string_view message)
{
  WriteMessage(message);
}

std::string DiscTool::ToPrintable(std::string_view str)
{
  const bool is_ascii = std::ranges::none_of(str, [](char ch) { return (static_cast<u8>(ch) >= 0x80); });
  return StringUtil::StripControlCharacters(is_ascii ? std::string(str) : ShiftJIS::ConvertShiftJISToUTF8(str));
}

void DiscTool::PrintHexDump(std::span<const u8> data, u32 base)
{
  static constexpr size_t BYTES_PER_LINE = 16;
  for (size_t offset = 0; offset < data.size(); offset += BYTES_PER_LINE)
  {
    const std::span<const u8> line = data.subspan(offset, std::min(BYTES_PER_LINE, data.size() - offset));
    SmallString hex, text;
    for (const u8 value : line)
    {
      hex.append_format("{:02X} ", value);
      text.append((value >= 0x20 && value < 0x7F) ? static_cast<char>(value) : '.');
    }

    Print("  {:04X}  {:<48} {}\n", base + offset, hex.view(), text.view());
  }
}

//////////////////////////////////////////////////////////////////////////
// Discs and files
//////////////////////////////////////////////////////////////////////////

u32 DiscTool::Disc::GetTrackLength(u32 track_number) const
{
  u32 ret = 0;
  for (const CDImage::Index& index : image->GetIndices())
  {
    if (index.track_number == track_number && !index.is_pregap)
      ret += index.length;
  }

  return ret;
}

bool DiscTool::HasSectorSync(std::span<const u8, CDImage::RAW_SECTOR_SIZE> sector)
{
  return (std::memcmp(sector.data(), CDImage::SECTOR_SYNC_DATA.data(), CDImage::SECTOR_SYNC_SIZE) == 0);
}

bool DiscTool::Disc::ReadSector(u32 lsn, std::span<u8, CDImage::RAW_SECTOR_SIZE> sector, CDImage::SubChannelQ* subq)
{
  return (lsn < GetSectorCount() && image->Seek(GetLBA(lsn)) && image->ReadRawSector(sector.data(), subq));
}

u32 DiscTool::Disc::GetLBA(u32 lsn) const
{
  return image->GetTrackStartPosition(1) + lsn;
}

std::string DiscTool::Disc::FormatMSF(u32 lsn) const
{
  const CDImage::Position pos = CDImage::Position::FromLBA(GetLBA(lsn));
  return fmt::format("{:02}:{:02}:{:02}", pos.minute, pos.second, pos.frame);
}

std::optional<u32> DiscTool::Disc::ParseLSN(std::string_view str, Error* error) const
{
  if (str.find(':') != std::string_view::npos)
  {
    const std::vector<std::string_view> parts = StringUtil::SplitString(str, ':', false);
    if (parts.size() == 3)
    {
      const std::optional<u8> minute = StringUtil::FromCharsExact<u8>(parts[0]);
      const std::optional<u8> second = StringUtil::FromCharsExact<u8>(parts[1]);
      const std::optional<u8> frame = StringUtil::FromCharsExact<u8>(parts[2]);
      if (minute.has_value() && second.has_value() && frame.has_value() && second.value() < 60 && frame.value() < 75)
      {
        const u32 lba = CDImage::Position{minute.value(), second.value(), frame.value()}.ToLBA();
        if (lba >= GetLBA(0))
          return lba - GetLBA(0);
      }
    }
  }
  else
  {
    std::string_view end;
    const std::optional<u32> lsn = StringUtil::FromCharsWithOptionalBase<u32>(str, -1, &end);
    if (lsn.has_value() && end.empty())
      return lsn;
  }

  Error::SetStringFmt(error, "Invalid sector '{}'", str);
  return std::nullopt;
}

u32 DiscTool::Disc::GetSectorCount() const
{
  return image->GetLBACount() - GetLBA(0);
}

std::optional<CDImage::TrackMode> DiscTool::Disc::GetTrackMode(u32 lsn) const
{
  const CDImage::Index* const index = (lsn < GetSectorCount()) ? image->GetIndexForDiscPosition(GetLBA(lsn)) : nullptr;
  return index ? std::optional<CDImage::TrackMode>(index->mode) : std::nullopt;
}

bool DiscTool::Disc::ListFiles(std::string_view directory, bool include_directories, std::vector<DiscFile>* files)
{
  bool result = true;

  // Directories can be recursive on badly-mastered or protected discs.
  std::vector<u32> visited;
  std::vector<std::string> pending;
  pending.emplace_back(directory);
  while (!pending.empty())
  {
    const std::string current = std::move(pending.back());
    pending.pop_back();

    Error error;
    for (auto& [path, entry] : iso.GetEntriesInDirectory(current, &error))
    {
      if (entry.IsDirectory())
      {
        if (std::ranges::find(visited, entry.location_le) != visited.end())
          continue;

        visited.push_back(entry.location_le);
        pending.push_back(path);
        if (!include_directories)
          continue;
      }

      files->push_back(DiscFile{std::move(path), entry});
    }

    if (error.IsValid())
    {
      Warn("Failed to read directory '{}': {}", ToPrintable(current), error.GetDescription());
      result = false;
    }
  }

  std::ranges::sort(*files, {}, &DiscFile::path);
  return result;
}

std::optional<DiscTool::DiscFile> DiscTool::Disc::FindFile(std::string_view path, Error* error)
{
  std::string disc_path = NormalizeDiscPath(path);
  const std::optional<IsoReader::ISODirectoryEntry> entry = iso.LocateFile(disc_path, error);
  if (!entry.has_value())
  {
    Error::AddPrefixFmt(error, "'{}': ", path);
    return std::nullopt;
  }

  return DiscFile{std::move(disc_path), entry.value()};
}

bool DiscTool::Disc::IsFileInImage(const DiscFile& file) const
{
  const u32 sector_count = GetSectorCount();
  return (file.GetLSN() <= sector_count && file.GetSectorCount() <= (sector_count - file.GetLSN()));
}

DiscTool::FileForm DiscTool::Disc::GetFileForm(const DiscFile& file, u32 max_sectors)
{
  if (!IsFileInImage(file))
    return FileForm::Unreadable;

  if (GetTrackMode(file.GetLSN()) == CDImage::TrackMode::Audio)
    return FileForm::CDDA;

  bool has_form1 = false, has_form2 = false;
  const u32 count = std::min(file.GetSectorCount(), max_sectors);
  for (u32 i = 0; i < count; i++)
  {
    std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
    if (!ReadSector(file.GetLSN() + i, sector))
      return FileForm::Unreadable;

    (IsForm2Sector(sector) ? has_form2 : has_form1) = true;
  }

  if (has_form1 && has_form2)
    return FileForm::Mixed;
  else
    return has_form2 ? FileForm::Form2 : FileForm::Form1;
}

bool DiscTool::Disc::ReadFile(const DiscFile& file, std::vector<u8>* data, Error* error)
{
  if (!IsFileInImage(file))
  {
    Error::SetStringView(error, "File extends past the end of the image.");
    return false;
  }

  if (GetTrackMode(file.GetLSN()) == CDImage::TrackMode::Audio)
  {
    Error::SetStringView(error, "File is in an audio track.");
    return false;
  }

  return iso.ReadFile(file.entry, data, IsoReader::ReadMode::Data, error);
}

const char* DiscTool::GetFileFormName(FileForm form)
{
  static constexpr std::array<const char*, 5> names = {{"Form1", "Form2", "Mixed", "CDDA", "Unreadable"}};
  return names[static_cast<size_t>(form)];
}

std::string DiscTool::NormalizeDiscPath(std::string_view path)
{
  std::string ret(IsoReader::RemoveVersionIdentifierFromPath(path));
  std::ranges::replace(ret, '\\', '/');
  ret.erase(0, std::min(ret.find_first_not_of('/'), ret.size()));
  while (ret.ends_with('/'))
    ret.pop_back();
  return ret;
}

bool DiscTool::OpenImage(const Args& args, const std::string& path, Disc* disc, Error* error)
{
  disc->image = CDImage::Open(path.c_str(), args.Has(PPF_OPTION.name), error);
  if (!disc->image)
  {
    Error::AddPrefixFmt(error, "Failed to open '{}': ", path);
    return false;
  }

  u32 disc_number = 1;
  if (!args.GetNumber(DISC_OPTION.name, &disc_number, error))
    return false;

  const u32 disc_count = disc->image->HasSubImages() ? disc->image->GetSubImageCount() : 1;
  if (disc_number < 1 || disc_number > disc_count)
  {
    Error::SetStringFmt(error, "Disc {} does not exist, the image has {} disc(s)", disc_number, disc_count);
    return false;
  }

  return (disc_count == 1 || disc->image->SwitchSubImage(disc_number - 1, error));
}

bool DiscTool::OpenDisc(const Args& args, const std::string& path, Disc* disc, Error* error)
{
  if (!OpenImage(args, path, disc, error))
    return false;

  if (!disc->iso.Open(disc->image.get(), 1, error))
  {
    Error::AddPrefix(error, "Failed to open filesystem: ");
    return false;
  }

  return true;
}

bool DiscTool::ReadInputFile(const Args& args, const std::string& path, std::vector<u8>* data, Error* error)
{
  if (args.Has("-image"))
  {
    Disc disc;
    if (!OpenDisc(args, std::string(args.Get("-image")), &disc, error))
      return false;

    const std::optional<DiscFile> file = disc.FindFile(path, error);
    return (file.has_value() && disc.ReadFile(file.value(), data, error));
  }

  const std::optional<DynamicHeapArray<u8>> file_data = FileSystem::ReadBinaryFile(path.c_str(), error);
  if (!file_data.has_value())
  {
    Error::AddPrefixFmt(error, "Failed to read '{}': ", path);
    return false;
  }

  data->assign(file_data->cbegin(), file_data->cend());
  return true;
}

std::optional<std::string> DiscTool::GetOutputPath(std::string_view directory, std::string_view disc_path, Error* error)
{
  std::string ret(directory);
  for (const std::string_view component : StringUtil::SplitString(disc_path, '/', true))
  {
    std::string name = Path::SanitizeFileName(ToPrintable(component));
    if (name.empty() || name == "." || name == "..")
    {
      Error::SetStringFmt(error, "Invalid path on disc: '{}'", ToPrintable(disc_path));
      return std::nullopt;
    }

    ret = ret.empty() ? std::move(name) : Path::Combine(ret, name);
  }

  return ret;
}

bool DiscTool::PrepareOutputFile(const Args& args, const std::string& path, Error* error)
{
  if (FileSystem::FileExists(path.c_str()) && !args.Has(FORCE_OPTION.name))
  {
    Error::SetStringFmt(error, "'{}' already exists, use -force to overwrite", path);
    return false;
  }

  const std::string directory(Path::GetDirectory(path));
  if (!directory.empty() && !FileSystem::EnsureDirectoryExists(directory.c_str(), true, error))
  {
    Error::AddPrefixFmt(error, "Failed to create '{}': ", directory);
    return false;
  }

  return true;
}

//////////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////////

bool DiscTool::Initialize(Error* error)
{
  // Anything logged to the console would end up in the output.
  if (!Core::SetCriticalFolders(error) || !Core::InitializeBaseSettingsLayer({}, error))
    return false;

  Log::SetConsoleOutputParams(false);
  Log::SetLogLevel(Log::Level::Warning);
  Log::RegisterCallback(&LogCallback, nullptr);
  return true;
}

int main(int argc, char* argv[])
{
  using namespace DiscTool;

#ifdef _WIN32
  s_locals.is_interactive = (_isatty(_fileno(stderr)) != 0);
#else
  s_locals.is_interactive = (isatty(STDERR_FILENO) != 0);
#endif

  if (argc < 2 || std::strcmp(argv[1], "-help") == 0)
  {
    PrintUsage(argv[0]);
    return (argc < 2) ? EXIT_FAILURE : EXIT_SUCCESS;
  }

  const Command* const command = FindCommand(argv[1]);
  if (!command)
  {
    Warn("ERROR: Unknown command '{}', use -help for a list.", argv[1]);
    return EXIT_FAILURE;
  }

  if (argc > 2 && std::strcmp(argv[2], "-help") == 0)
  {
    PrintCommandUsage(argv[0], *command);
    return EXIT_SUCCESS;
  }

  Args args;
  Error error;
  bool result =
    (ParseArgs(*command, argc, argv, &args, &error) && Initialize(&error) && command->function(args, &error));
  s_locals.progress.Finish();
  if (!result && error.IsValid())
    Warn("ERROR: {}", error.GetDescription());

  if (std::fflush(stdout) != 0 || std::ferror(stdout))
  {
    Warn("ERROR: Failed to write output.");
    result = false;
  }

  return result ? EXIT_SUCCESS : EXIT_FAILURE;
}
