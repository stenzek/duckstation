// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cheats.h"
#include "achievements.h"
#include "bus.h"
#include "cheats_private.h"
#include "controller.h"
#include "core.h"
#include "cpu_code_cache.h"
#include "cpu_core.h"
#include "cpu_disasm.h"
#include "game_database.h"
#include "gpu.h"
#include "host.h"
#include "system.h"

#include "util/dyn_libzip.h"
#include "util/imgui_manager.h"
#include "util/translation.h"
#include "util/zip_helpers.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/gsvector.h"
#include "common/log.h"
#include "common/path.h"
#include "common/settings_interface.h"
#include "common/small_string.h"
#include "common/string_util.h"
#include "common/threading.h"

#include "IconsEmoji.h"
#include "IconsFontAwesome.h"
#include "fmt/format.h"

LOG_CHANNEL(Cheats);

namespace {
class CheatFileReader
{
public:
  explicit CheatFileReader(const std::string_view contents) : m_contents(contents) {}

  ALWAYS_INLINE size_t GetCurrentOffset() const { return m_current_offset; }
  ALWAYS_INLINE size_t GetCurrentLineOffset() const { return m_current_line_offset; }
  ALWAYS_INLINE u32 GetCurrentLineNumber() const { return m_current_line_number; }

  bool GetLine(std::string_view* line)
  {
    const size_t length = m_contents.length();
    if (m_current_offset == length)
    {
      m_current_line_offset = m_current_offset;
      return false;
    }

    size_t end_position = m_current_offset;
    for (; end_position < length; end_position++)
    {
      // ignore carriage returns
      if (m_contents[end_position] == '\r')
        continue;

      if (m_contents[end_position] == '\n')
        break;
    }

    m_current_line_number++;
    m_current_line_offset = m_current_offset;
    *line = m_contents.substr(m_current_offset, end_position - m_current_offset);
    m_current_offset = std::min(end_position + 1, length);
    return true;
  }

  std::optional<std::string_view> GetLine()
  {
    std::optional<std::string_view> ret = std::string_view();
    if (!GetLine(&ret.value()))
      ret.reset();
    return ret;
  }

  template<typename... T>
  bool LogError(Error* error, bool stop_on_error, fmt::format_string<T...> fmt, T&&... args)
  {
    if (!stop_on_error)
    {
      Log::WriteFmtArgs(Log::PackCategory(Log::Channel::Cheats, Log::Level::Warning, Log::Color::StrongOrange),
                        fmt.get(), fmt::make_format_args(args...));
      return true;
    }

    if (error)
      error->SetString(fmt::vformat(fmt.get(), fmt::make_format_args(args...)));

    return false;
  }

private:
  const std::string_view m_contents;
  size_t m_current_offset = 0;
  size_t m_current_line_offset = 0;
  u32 m_current_line_number = 0;
};

class CheatArchive
{
public:
#if defined(_DEBUG) || defined(_DEVEL)
  ~CheatArchive()
  {
    DebugAssert(!m_zip);
    DebugAssert(m_data.empty());
  }
#endif

  ALWAYS_INLINE bool IsOpen() const { return static_cast<bool>(m_zip); }

  bool Open(bool cheats)
  {
    if (m_zip)
      return true;

    const char* name = cheats ? "cheats.zip" : "patches.zip";

    Error error;
    std::optional<DynamicHeapArray<u8>> data =
      FileSystem::ReadBinaryFile(Path::Combine(EmuFolders::Resources, name).c_str(), &error);
    if (!data.has_value())
    {
      ERROR_LOG("Failed to read cheat archive {}: {}", name, error.GetDescription());
      return false;
    }

    m_data = std::move(data.value());
    if (!g_dyn_libzip.Open(&error) ||
        !(m_zip = ZipHelpers::OpenManagedZipBuffer(m_data.data(), m_data.size(), 0, false, &error))) [[unlikely]]
    {
      ERROR_LOG("Failed to open cheat archive {}: {}", name, error.GetDescription());
      return false;
    }

    return true;
  }

  std::optional<std::string> ReadFile(const char* name) const
  {
    Error error;
    std::optional<std::string> ret = ZipHelpers::ReadFileInZipToString(m_zip.get(), name, true, &error);
    if (!ret.has_value())
      DEV_LOG("Failed to read {} from zip: {}", name, error.GetDescription());
    return ret;
  }

  void Close()
  {
    // zip has to be destroyed before data
    m_zip.reset();
    m_data.deallocate();
  }

private:
  // Maybe counter-intuitive, but it ends up faster for reading a single game's cheats if we keep a
  // copy of the archive in memory, as opposed to reading from disk.
  DynamicHeapArray<u8> m_data;
  ZipHelpers::ManagedZipT m_zip;
};

} // namespace

namespace Cheats {

using CheatCodeList = std::vector<std::unique_ptr<CheatCode>>;
using ActiveCodeList = std::vector<const CheatCode*>;
using EnableCodeList = std::vector<std::string>;

static std::string GetChtTemplate(const std::string_view serial, std::optional<GameHash> hash, bool add_wildcard);
static std::vector<std::string> FindChtFilesOnDisk(const std::string_view serial, std::optional<GameHash> hash,
                                                   bool cheats);
static bool ExtractCodeInfo(CodeInfoList* dst, const std::string_view file_data, bool from_database, bool stop_on_error,
                            Error* error);
static void AppendCheatToList(CodeInfoList* dst, CodeInfo code);

static bool ShouldLoadDatabaseCheats();
const CheatCode* FindCodeByName(const CheatCodeList& codes, const std::string& name);
static std::optional<DisplayAspectRatio> GetWantedAspectRatio();
static bool HasRequiredMemorySize(const CheatCode& code);
static bool IsPatchActive(const std::string& name);
static bool AreAnyPatchesEnabled();
static void ReloadEnabledLists(bool reload_restart_patches, bool hc_mode_active);
static u32 EnablePatches(CheatCodeList& patches, const EnableCodeList& enable_list, const char* section);
static bool EnableWidescreenPatch(const CheatCodeList& patches, bool hc_mode_active, const DisplayAspectRatio& ar);
static bool IsAnyWidescreenPatchEnabled(bool hc_mode_active);
template<typename F>
static void AutoEnablePatches(std::string_view reason, bool hc_mode_active, const F& predicate);
static void UpdateActiveCodes(bool reload_enabled_list, bool reload_restart_patches, bool verbose,
                              bool verbose_if_changed, bool show_disabled_codes);

template<typename F>
static bool SearchCheatArchive(const CheatArchive& archive, std::string_view serial, std::optional<GameHash> hash,
                               const F& f);

template<typename F>
static void EnumerateChtFiles(const std::string_view serial, std::optional<GameHash> hash, bool cheats, bool for_ui,
                              bool load_from_disk, bool load_from_database, const F& f);

/// Parses a setting override key into the metadata. Returns false if the key is not a setting override.
static CPURAMSize MergeRAMSize(std::optional<CPURAMSize> a, CPURAMSize b);
static bool ParseSettingOverride(CodeMetadata* metadata, const std::string_view key, const std::string_view value,
                                 u32 line_number);
static void IgnoreConflictingOverrides(CodeMetadata* metadata);
static std::optional<CodeOption> ParseOption(const std::string_view value);
static bool ParseOptionRange(const std::string_view value, u16* out_range_start, u16* out_range_end);
static std::string_view StripComment(const std::string_view line);
static std::string EscapeComment(const std::string_view value);
static std::string UnescapeComment(const std::string_view value);
static void ParseFile(CheatCodeList* dst_list, const std::string_view file_contents);

static Cheats::FileFormat DetectFileFormat(const std::string_view file_contents);
static bool ImportPCSXFile(CodeInfoList* dst, const std::string_view file_contents, bool stop_on_error, Error* error);
static bool ImportLibretroFile(CodeInfoList* dst, const std::string_view file_contents, bool stop_on_error,
                               Error* error);
static bool ImportEPSXeFile(CodeInfoList* dst, const std::string_view file_contents, bool stop_on_error, Error* error);
static bool ImportOldChtFile(const std::string_view serial);

const char* PATCHES_CONFIG_SECTION = "Patches";
const char* CHEATS_CONFIG_SECTION = "Cheats";
const char* PATCH_ENABLE_CONFIG_KEY = "Enable";

namespace {

struct Locals
{
  CheatCodeList patch_codes;
  CheatCodeList cheat_codes;
  EnableCodeList enabled_cheats;
  EnableCodeList enabled_patches;

  ActiveCodeList frame_end_codes;
  ActiveCodeList vblank_end_codes;

  u32 active_patch_count = 0;
  u32 active_cheat_count = 0;
  u32 blocked_patch_count = 0;
  u32 restart_pending_patch_count = 0;
  bool patches_enabled = false;
  bool cheats_enabled = false;
  bool has_widescreen_patch = false;
  bool database_cheat_codes_enabled = false;

  std::array<u32, 256> registers; // Used for D7, 51 and 52 cheat types
};

struct ArchiveLocals
{
  Threading::Mutex zip_mutex;
  CheatArchive patches_zip;
  CheatArchive cheats_zip;
};

} // namespace

ALIGN_TO_CACHE_LINE static Locals s_locals;
ALIGN_TO_CACHE_LINE static ArchiveLocals s_archive_locals;

} // namespace Cheats

Cheats::CheatCode::CheatCode(CodeMetadata metadata) : m_metadata(std::move(metadata))
{
}

Cheats::CheatCode::~CheatCode() = default;

bool Cheats::CodeMetadata::HasAnySettingOverrides() const
{
  return (disable_widescreen_rendering || force_pgxp_preserve_projection_precision || force_vsync_timeout_scaling ||
          force_spu_immediate_key_on_off || override_ram_size.has_value() || override_vram_size.has_value() ||
          override_aspect_ratio.has_value() || override_video_timing.has_value() ||
          override_pgxp_cpu_mode.has_value() || override_cpu_overclock.has_value() ||
          !override_cpu_overclock_with.empty() || draw_oversized_polygons ||
          override_cdrom_max_read_speedup_cycles.has_value());
}

void Cheats::CheatCode::ApplySettingOverrides() const
{
  // Only ever increase the RAM size, so the largest size is used when multiple patches are enabled.
  if (m_metadata.override_ram_size.has_value())
  {
    const CPURAMSize new_size = MergeRAMSize(g_settings.cpu_ram_size, m_metadata.override_ram_size.value());
    if (new_size != g_settings.cpu_ram_size)
    {
      DEV_LOG("Setting RAM size to {} from {} patch.", Settings::GetCPURAMSizeName(new_size), GetName());
      g_settings.cpu_ram_size = new_size;
    }
  }
  if (m_metadata.override_vram_size.has_value() && g_settings.gpu_vram_size < m_metadata.override_vram_size.value())
  {
    DEV_LOG("Setting VRAM size to {} from {} patch.",
            Settings::GetGPUVRAMSizeName(m_metadata.override_vram_size.value()), GetName());
    g_settings.gpu_vram_size = m_metadata.override_vram_size.value();
  }
  if (m_metadata.disable_widescreen_rendering && g_settings.gpu_widescreen_hack)
  {
    DEV_LOG("Disabling widescreen rendering from {} patch.", GetName());
    g_settings.gpu_widescreen_hack = false;
  }
  if (m_metadata.force_pgxp_preserve_projection_precision && !g_settings.gpu_pgxp_preserve_proj_fp)
  {
    DEV_LOG("Enabling PGXP preserve projection precision from {} patch.", GetName());
    g_settings.gpu_pgxp_preserve_proj_fp = true;
  }
  if (m_metadata.override_pgxp_cpu_mode.has_value() && g_settings.gpu_pgxp_cpu_mode == SettingOverrideMode::Automatic)
  {
    DEV_LOG("{} PGXP CPU mode from {} patch.", m_metadata.override_pgxp_cpu_mode.value() ? "Enabling" : "Disabling",
            GetName());
    g_settings.gpu_pgxp_cpu = m_metadata.override_pgxp_cpu_mode.value();
  }
  if (m_metadata.force_vsync_timeout_scaling &&
      (!g_settings.cpu_idle_fast_forward || !g_settings.cpu_idle_timeout_scale))
  {
    DEV_LOG("Enabling idle timeout scaling from {} patch.", GetName());
    g_settings.cpu_idle_fast_forward = true;
    g_settings.cpu_idle_timeout_scale = true;
  }
  if (m_metadata.force_spu_immediate_key_on_off && !g_settings.spu_immediate_key_on_off)
  {
    DEV_LOG("Enabling SPU immediate key on/off from {} patch.", GetName());
    g_settings.spu_immediate_key_on_off = true;
  }
  if (m_metadata.draw_oversized_polygons && !g_settings.gpu_draw_oversized_polygons)
  {
    DEV_LOG("Enabling drawing of oversized polygons from {} patch.", GetName());
    g_settings.gpu_draw_oversized_polygons = true;
  }
  if (m_metadata.override_cdrom_max_read_speedup_cycles.has_value() && g_settings.cdrom_read_speedup <= 1)
  {
    // Zero is maximum speedup, one is none. Leave it alone if the user selected a specific speed.
    DEV_LOG("Enabling maximum CD-ROM read speedup with {} cycles from {} patch.",
            m_metadata.override_cdrom_max_read_speedup_cycles.value(), GetName());
    g_settings.cdrom_read_speedup = 0;
    g_settings.cdrom_max_read_speedup_cycles = m_metadata.override_cdrom_max_read_speedup_cycles.value();
  }
  if (m_metadata.override_aspect_ratio.has_value() && g_settings.display_aspect_ratio == DisplayAspectRatio::Auto())
  {
    DEV_LOG("Setting aspect ratio to {} from {} patch.",
            Settings::GetDisplayAspectRatioName(m_metadata.override_aspect_ratio.value()), GetName());
    g_settings.display_aspect_ratio = m_metadata.override_aspect_ratio.value();
  }
  if (m_metadata.override_video_timing.has_value() &&
      g_settings.gpu_force_video_timing == ForceVideoTimingMode::Disabled)
  {
    DEV_LOG("Setting video timing to {} from {} patch.",
            Settings::GetForceVideoTimingDisplayName(m_metadata.override_video_timing.value()), GetName());
    g_settings.gpu_force_video_timing = m_metadata.override_video_timing.value();
  }

  // The highest clock is used, including those that only apply when another patch is active.
  u32 cpu_overclock = m_metadata.override_cpu_overclock.value_or(0);
  for (const auto& [patch_name, percent] : m_metadata.override_cpu_overclock_with)
  {
    if (IsPatchActive(patch_name))
      cpu_overclock = std::max(cpu_overclock, percent);
  }
  if (cpu_overclock > (g_settings.cpu_overclock_active ? g_settings.GetCPUOverclockPercent() : 100u))
  {
    DEV_LOG("Setting CPU overclock to {} from {} patch.", cpu_overclock, GetName());
    g_settings.SetCPUOverclockPercent(cpu_overclock);
    g_settings.cpu_overclock_enable = true;
    g_settings.UpdateOverclockActive();
  }
}

static std::array<const char*, 2> s_cheat_code_type_names = {{"Gameshark", "Assembly"}};
static std::array<const char*, 2> s_cheat_code_type_display_names{
  {TRANSLATE_NOOP("Cheats", "Gameshark"), TRANSLATE_NOOP("Cheats", "Assembly")}};

const char* Cheats::GetTypeName(CodeType type)
{
  return s_cheat_code_type_names[static_cast<u32>(type)];
}

const char* Cheats::GetTypeDisplayName(CodeType type)
{
  return TRANSLATE("Cheats", s_cheat_code_type_display_names[static_cast<u32>(type)]);
}

std::optional<Cheats::CodeType> Cheats::ParseTypeName(const std::string_view str)
{
  for (size_t i = 0; i < s_cheat_code_type_names.size(); i++)
  {
    if (str == s_cheat_code_type_names[i])
      return static_cast<CodeType>(i);
  }

  return std::nullopt;
}

static std::array<const char*, 3> s_cheat_code_activation_names = {{
  "Manual",
  "EndFrame",
  "StartFrame",
}};
static std::array<const char*, 3> s_cheat_code_activation_display_names{{
  TRANSLATE_NOOP("Cheats", "Manual"),
  TRANSLATE_NOOP("Cheats", "Automatic (Frame End)"),
  TRANSLATE_NOOP("Cheats", "Automatic (Frame Start)"),
}};

const char* Cheats::GetActivationName(CodeActivation activation)
{
  return s_cheat_code_activation_names[static_cast<u32>(activation)];
}

const char* Cheats::GetActivationDisplayName(CodeActivation activation)
{
  return TRANSLATE("Cheats", s_cheat_code_activation_display_names[static_cast<u32>(activation)]);
}

std::optional<Cheats::CodeActivation> Cheats::ParseActivationName(const std::string_view str)
{
  for (u32 i = 0; i < static_cast<u32>(s_cheat_code_activation_names.size()); i++)
  {
    if (str == s_cheat_code_activation_names[i])
      return static_cast<CodeActivation>(i);
  }

  return std::nullopt;
}

std::string Cheats::GetChtTemplate(const std::string_view serial, std::optional<GameHash> hash, bool add_wildcard)
{
  if (!hash.has_value())
    return fmt::format("{}{}.cht", serial, add_wildcard ? "*" : "");
  else
    return fmt::format("{}_{:016X}{}.cht", serial, hash.value(), add_wildcard ? "*" : "");
}

std::vector<std::string> Cheats::FindChtFilesOnDisk(const std::string_view serial, std::optional<GameHash> hash,
                                                    bool cheats)
{
  std::vector<std::string> ret;
  FileSystem::FindResultsArray files;
  FileSystem::FindFiles(cheats ? EmuFolders::Cheats.c_str() : EmuFolders::Patches.c_str(),
                        GetChtTemplate(serial, std::nullopt, true).c_str(),
                        FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_HIDDEN_FILES, &files);
  ret.reserve(files.size());

  for (FILESYSTEM_FIND_DATA& fd : files)
  {
    // Skip mismatched hashes.
    if (hash.has_value())
    {
      if (const std::string_view filename = Path::GetFileTitle(fd.FileName); filename.length() >= serial.length() + 17)
      {
        const std::string_view filename_hash = filename.substr(serial.length() + 1, 16);
        const std::optional filename_parsed_hash = StringUtil::FromCharsExact<GameHash>(filename_hash, 16);
        if (filename_parsed_hash.has_value() && filename_parsed_hash.value() != hash.value())
          continue;
      }
    }
    ret.push_back(std::move(fd.FileName));
  }

  return ret;
}

template<typename F>
bool Cheats::SearchCheatArchive(const CheatArchive& archive, std::string_view serial, std::optional<GameHash> hash,
                                const F& f)
{
  // Prefer filename with hash.
  std::string zip_filename = GetChtTemplate(serial, hash, false);
  std::optional<std::string> data = archive.ReadFile(zip_filename.c_str());
  if (!data.has_value() && hash.has_value())
  {
    // Try without the hash.
    zip_filename = GetChtTemplate(serial, std::nullopt, false);
    data = archive.ReadFile(zip_filename.c_str());
  }
  if (data.has_value())
  {
    f(zip_filename, std::move(data.value()), true);
    return true;
  }

  return false;
}

template<typename F>
void Cheats::EnumerateChtFiles(const std::string_view serial, std::optional<GameHash> hash, bool cheats, bool for_ui,
                               bool load_from_files, bool load_from_database, const F& f)
{
  // Prefer files on disk over the zip, so we have to load the zip first.
  if (load_from_database)
  {
    const std::unique_lock lock(s_archive_locals.zip_mutex);
    CheatArchive& archive = cheats ? s_archive_locals.cheats_zip : s_archive_locals.patches_zip;
    if (!archive.IsOpen())
      archive.Open(cheats);

    if (archive.IsOpen())
    {
      if (!SearchCheatArchive(archive, serial, hash, f))
      {
        // Is this game part of a disc set? Try codes for the other discs.
        const GameDatabase::Entry* gentry = GameDatabase::GetEntryForSerial(serial);
        if (gentry && gentry->disc_set)
        {
          for (const std::string_view& set_serial : gentry->disc_set->serials)
          {
            if (set_serial == serial)
              continue;
            else if (SearchCheatArchive(archive, set_serial, std::nullopt, f))
              break;
          }
        }
      }
    }
  }

  if (load_from_files)
  {
    std::vector<std::string> disk_patch_files;
    if (for_ui || !Achievements::IsHardcoreModeActive())
    {
      disk_patch_files = FindChtFilesOnDisk(serial, hash, cheats);
      if (cheats && disk_patch_files.empty())
      {
        // Check if there's an old-format titled file.
        if (ImportOldChtFile(serial))
          disk_patch_files = FindChtFilesOnDisk(serial, hash, cheats);
      }

      if (disk_patch_files.empty())
      {
        // Is this game part of a disc set? Try codes for the other discs.
        const GameDatabase::Entry* gentry = GameDatabase::GetEntryForSerial(serial);
        if (gentry && gentry->disc_set)
        {
          for (const std::string_view& set_serial : gentry->disc_set->serials)
          {
            if (set_serial == serial)
              continue;

            disk_patch_files = FindChtFilesOnDisk(set_serial, std::nullopt, cheats);
            if (!disk_patch_files.empty())
              break;
          }
        }
      }
    }

    Error error;
    if (!disk_patch_files.empty())
    {
      for (const std::string& file : disk_patch_files)
      {
        const std::optional<std::string> contents = FileSystem::ReadFileToString(file.c_str(), &error);
        if (contents.has_value())
          f(file, std::move(contents.value()), false);
        else
          WARNING_LOG("Failed to read cht file '{}': {}", Path::GetFileName(file), error.GetDescription());
      }
    }
  }
}

void Cheats::UnloadDatabase()
{
  const std::unique_lock lock(s_archive_locals.zip_mutex);
  s_archive_locals.cheats_zip.Close();
  s_archive_locals.patches_zip.Close();
}

std::string_view Cheats::CodeInfo::GetNamePart() const
{
  const std::string::size_type pos = name.rfind('\\');
  std::string_view ret = name;
  if (pos != std::string::npos)
    ret = ret.substr(pos + 1);
  return ret;
}

std::string_view Cheats::CodeInfo::GetNameParentPart() const
{
  const std::string::size_type pos = name.rfind('\\');
  std::string_view ret;
  if (pos != std::string::npos)
    ret = std::string_view(name).substr(0, pos);
  return ret;
}

std::string_view Cheats::CodeInfo::MapOptionValueToName(u32 value) const
{
  std::string_view ret;
  if (!options.empty())
    ret = options.front().first;

  for (const Cheats::CodeOption& opt : options)
  {
    if (opt.second == value)
    {
      ret = opt.first;
      break;
    }
  }

  return ret;
}

std::string_view Cheats::CodeInfo::MapOptionValueToName(const std::string_view value) const
{
  const std::optional<u32> value_uint = StringUtil::FromCharsExact<u32>(value);
  return MapOptionValueToName(value_uint.value_or(options.empty() ? 0 : options.front().second));
}

u32 Cheats::CodeInfo::MapOptionNameToValue(const std::string_view opt_name) const
{
  for (const Cheats::CodeOption& opt : options)
  {
    if (opt.first == opt_name)
      return opt.second;
  }

  return options.empty() ? 0 : options.front().second;
}

Cheats::CodeInfoList Cheats::GetCodeInfoList(const std::string_view serial, std::optional<GameHash> hash, bool cheats,
                                             bool load_from_database, bool sort_by_name)
{
  CodeInfoList ret;

  EnumerateChtFiles(serial, hash, cheats, true, true, load_from_database,
                    [&ret](const std::string& filename, const std::string& data, bool from_database) {
                      ExtractCodeInfo(&ret, data, from_database, false, nullptr);
                    });

  if (sort_by_name)
  {
    std::sort(ret.begin(), ret.end(), [](const CodeInfo& lhs, const CodeInfo& rhs) {
      // ungrouped cheats go together first
      if (const int lhs_group = static_cast<int>(lhs.name.find('\\') != std::string::npos),
          rhs_group = static_cast<int>(rhs.name.find('\\') != std::string::npos);
          lhs_group != rhs_group)
      {
        return (lhs_group < rhs_group);
      }

      // sort special characters first
      static constexpr auto is_special = [](char ch) {
        return !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                 (ch >= 0x0A && ch <= 0x0D));
      };
      if (const int lhs_is_special = static_cast<int>(!lhs.name.empty() && is_special(lhs.name.front())),
          rhs_is_special = static_cast<int>(!rhs.name.empty() && is_special(rhs.name.front()));
          lhs_is_special != rhs_is_special)
      {
        return (lhs_is_special > rhs_is_special);
      }

      return lhs.name < rhs.name;
    });
  }

  return ret;
}

std::vector<std::string_view> Cheats::GetCodeListUniquePrefixes(const CodeInfoList& list, bool include_empty)
{
  std::vector<std::string_view> ret;
  for (const Cheats::CodeInfo& code : list)
  {
    const std::string_view prefix = code.GetNameParentPart();
    if (prefix.empty())
    {
      if (include_empty && (ret.empty() || !ret.front().empty()))
        ret.insert(ret.begin(), std::string_view());

      continue;
    }

    if (std::find(ret.begin(), ret.end(), prefix) == ret.end())
      ret.push_back(prefix);
  }
  return ret;
}

const Cheats::CodeInfo* Cheats::FindCodeInInfoList(const CodeInfoList& list, const std::string_view name)
{
  const auto it = std::find_if(list.cbegin(), list.cend(), [&name](const CodeInfo& rhs) { return name == rhs.name; });
  return (it != list.end()) ? &(*it) : nullptr;
}

Cheats::CodeInfo* Cheats::FindCodeInInfoList(CodeInfoList& list, const std::string_view name)
{
  const auto it = std::find_if(list.begin(), list.end(), [&name](const CodeInfo& rhs) { return name == rhs.name; });
  return (it != list.end()) ? &(*it) : nullptr;
}

std::string Cheats::FormatCodeForFile(const CodeInfo& code)
{
  fmt::memory_buffer buf;
  auto appender = std::back_inserter(buf);
  fmt::format_to(appender, "[{}]\n", code.name);
  if (!code.author.empty())
    fmt::format_to(appender, "Author = {}\n", EscapeComment(code.author));
  if (!code.description.empty())
    fmt::format_to(appender, "Description = {}\n", EscapeComment(code.description));
  fmt::format_to(appender, "Type = {}\n", GetTypeName(code.type));
  fmt::format_to(appender, "Activation = {}\n", GetActivationName(code.activation));
  if (code.HasOptionChoices())
  {
    for (const CodeOption& opt : code.options)
      fmt::format_to(appender, "Option = {}:{}\n", EscapeComment(opt.first), opt.second);
  }
  else if (code.HasOptionRange())
  {
    fmt::format_to(appender, "OptionRange = {}:{}\n", code.option_range_start, code.option_range_end);
  }
  if (code.override_aspect_ratio.has_value())
  {
    fmt::format_to(appender, "OverrideAspectRatio = {}\n",
                   Settings::GetDisplayAspectRatioName(code.override_aspect_ratio.value()));
  }
  if (code.override_video_timing.has_value())
  {
    fmt::format_to(appender, "OverrideVideoTiming = {}\n",
                   Settings::GetForceVideoTimingName(code.override_video_timing.value()));
  }
  if (code.override_cpu_overclock.has_value())
    fmt::format_to(appender, "OverrideCPUOverclock = {}\n", code.override_cpu_overclock.value());
  for (const CodeOption& opt : code.override_cpu_overclock_with)
    fmt::format_to(appender, "OverrideCPUOverclockWith = {}:{}\n", EscapeComment(opt.first), opt.second);
  if (code.disable_widescreen_rendering)
    fmt::format_to(appender, "DisableWidescreenRendering = true\n");
  if (code.force_pgxp_preserve_projection_precision)
    fmt::format_to(appender, "ForcePGXPPreserveProjectionPrecision = true\n");
  if (code.override_pgxp_cpu_mode.has_value())
    fmt::format_to(appender, "OverridePGXPCPUMode = {}\n", code.override_pgxp_cpu_mode.value());
  if (code.force_vsync_timeout_scaling)
    fmt::format_to(appender, "ForceVSyncTimeoutScaling = true\n");
  if (code.force_spu_immediate_key_on_off)
    fmt::format_to(appender, "ForceSPUImmediateKeyOnOff = true\n");
  if (code.draw_oversized_polygons)
    fmt::format_to(appender, "DrawOversizedPolygons = true\n");
  if (code.override_cdrom_max_read_speedup_cycles.has_value())
  {
    fmt::format_to(appender, "OverrideCDROMMaxReadSpeedupCycles = {}\n",
                   code.override_cdrom_max_read_speedup_cycles.value());
  }
  if (code.override_ram_size.has_value())
    fmt::format_to(appender, "OverrideRAMSize = {}\n", Settings::GetCPURAMSizeName(code.override_ram_size.value()));
  if (code.override_vram_size.has_value())
    fmt::format_to(appender, "OverrideVRAMSize = {}\n", Settings::GetGPUVRAMSizeName(code.override_vram_size.value()));
  if (code.disallow_for_achievements)
    fmt::format_to(appender, "DisallowForAchievements = true\n");
  if (code.enable_with_pgxp)
    fmt::format_to(appender, "EnableWithPGXP = true\n");
  if (code.enable_with_pgxp_depth)
    fmt::format_to(appender, "EnableWithPGXPDepth = true\n");
  if (code.enable_with_widescreen)
    fmt::format_to(appender, "EnableWithWidescreen = true\n");
  for (const std::string& name : code.required_patches)
    fmt::format_to(appender, "Requires = {}\n", EscapeComment(name));
  if (!code.exclusive_group.empty())
    fmt::format_to(appender, "ExclusiveGroup = {}\n", EscapeComment(code.exclusive_group));
  if (code.requires_restart)
    fmt::format_to(appender, "RequiresRestart = true\n");
  if (code.hidden)
    fmt::format_to(appender, "Hidden = true\n");

  // remove trailing whitespace
  std::string_view code_body = code.body;
  while (!code_body.empty() && StringUtil::IsWhitespace(code_body.back()))
    code_body = code_body.substr(0, code_body.length() - 1);
  if (!code_body.empty())
  {
    buf.append(code_body);
    buf.push_back('\n');
  }

  return std::string(buf.begin(), buf.end());
}

bool Cheats::UpdateCodeInFile(const char* path, const std::string_view name, const CodeInfo* code, Error* error)
{
  std::string file_contents;
  if (FileSystem::FileExists(path))
  {
    std::optional<std::string> ofile_contents = FileSystem::ReadFileToString(path, error);
    if (!ofile_contents.has_value())
    {
      Error::AddPrefix(error, "Failed to read existing file: ");
      return false;
    }
    file_contents = std::move(ofile_contents.value());
  }

  // This is a bit crap, we're allocating everything and then tossing it away.
  // Hopefully it won't fragment too much at least, because it's freed in reverse order...
  std::optional<size_t> replace_start, replace_end;
  if (!file_contents.empty() && !name.empty())
  {
    CodeInfoList existing_codes_in_file;
    ExtractCodeInfo(&existing_codes_in_file, file_contents, false, false, nullptr);

    const CodeInfo* existing_code = FindCodeInInfoList(existing_codes_in_file, name);
    if (existing_code)
    {
      replace_start = existing_code->file_offset_start;
      replace_end = existing_code->file_offset_end;
    }
  }

  if (replace_start.has_value())
  {
    const auto start = file_contents.begin() + replace_start.value();
    const auto end = file_contents.begin() + replace_end.value();
    if (code)
      file_contents.replace(start, end, FormatCodeForFile(*code));
    else
      file_contents.erase(start, end);
  }
  else if (code)
  {
    const std::string code_body = FormatCodeForFile(*code);
    file_contents.reserve(file_contents.length() + 1 + code_body.length());
    while (!file_contents.empty() && StringUtil::IsWhitespace(file_contents.back()))
      file_contents.pop_back();
    if (!file_contents.empty())
      file_contents.append("\n\n");
    file_contents.append(code_body);
  }

  INFO_LOG("Updating {}...", path);
  if (!FileSystem::WriteStringToFile(path, file_contents, error))
  {
    Error::AddPrefix(error, "Failed to rewrite file: ");
    return false;
  }

  return true;
}

bool Cheats::SaveCodesToFile(const char* path, const CodeInfoList& codes, Error* error)
{
  std::string file_contents;
  if (FileSystem::FileExists(path))
  {
    std::optional<std::string> ofile_contents = FileSystem::ReadFileToString(path, error);
    if (!ofile_contents.has_value())
    {
      Error::AddPrefix(error, "Failed to read existing file: ");
      return false;
    }
    file_contents = std::move(ofile_contents.value());
  }

  for (const CodeInfo& code : codes)
  {
    // This is _really_ crap.. but it's only on importing.
    std::optional<size_t> replace_start, replace_end;
    if (!file_contents.empty())
    {
      CodeInfoList existing_codes_in_file;
      ExtractCodeInfo(&existing_codes_in_file, file_contents, false, false, nullptr);

      const CodeInfo* existing_code = FindCodeInInfoList(existing_codes_in_file, code.name);
      if (existing_code)
      {
        replace_start = existing_code->file_offset_start;
        replace_end = existing_code->file_offset_end;
      }
    }

    if (replace_start.has_value())
    {
      const auto start = file_contents.begin() + replace_start.value();
      const auto end = file_contents.begin() + replace_end.value();
      file_contents.replace(start, end, FormatCodeForFile(code));
    }
    else
    {
      const std::string code_body = FormatCodeForFile(code);
      file_contents.reserve(file_contents.length() + 1 + code_body.length());
      while (!file_contents.empty() && StringUtil::IsWhitespace(file_contents.back()))
        file_contents.pop_back();
      if (!file_contents.empty())
        file_contents.append("\n\n");
      file_contents.append(code_body);
    }
  }

  INFO_LOG("Updating {}...", path);
  if (!FileSystem::WriteStringToFile(path, file_contents, error))
  {
    Error::AddPrefix(error, "Failed to rewrite file: ");
    return false;
  }

  return true;
}

void Cheats::RemoveAllCodes(const std::string_view serial, const std::string_view title, std::optional<GameHash> hash)
{
  Error error;
  std::string path = GetChtFilename(serial, hash, true);
  if (FileSystem::FileExists(path.c_str()))
  {
    if (!FileSystem::DeleteFile(path.c_str(), &error))
      ERROR_LOG("Failed to remove cht file '{}': {}", Path::GetFileName(path), error.GetDescription());
  }

  // check for a non-hashed path and remove that too
  path = GetChtFilename(serial, std::nullopt, true);
  if (FileSystem::FileExists(path.c_str()))
  {
    if (!FileSystem::DeleteFile(path.c_str(), &error))
      ERROR_LOG("Failed to remove cht file '{}': {}", Path::GetFileName(path), error.GetDescription());
  }

  // and a legacy cht file with the game title
  if (!title.empty())
  {
    path = fmt::format("{}" FS_OSPATH_SEPARATOR_STR "{}.cht", EmuFolders::Cheats, Path::SanitizeFileName(title));
    if (FileSystem::FileExists(path.c_str()))
    {
      if (!FileSystem::DeleteFile(path.c_str(), &error))
        ERROR_LOG("Failed to remove cht file '{}': {}", Path::GetFileName(path), error.GetDescription());
    }
  }
}

bool Cheats::ValidateCodeBody(std::string_view name, CodeType type, CodeActivation activation, std::string_view body,
                              Error* error)
{
  // don't need the full metadata, only enough to get through
  CodeMetadata metadata = {};
  metadata.name = name;
  metadata.type = type;
  metadata.activation = activation;

  std::unique_ptr<CheatCode> code = ParseCode(std::move(metadata), body, error);
  return static_cast<bool>(code);
}

bool Cheats::ValidateCodeBody(const CodeInfo& code, Error* error)
{
  return ValidateCodeBody(code.name, code.type, code.activation, code.body, error);
}

std::string Cheats::GetChtFilename(const std::string_view serial, std::optional<GameHash> hash, bool cheats)
{
  return Path::Combine(cheats ? EmuFolders::Cheats : EmuFolders::Patches, GetChtTemplate(serial, hash, false));
}

std::string Cheats::FindChtFileContainingCode(const std::string_view serial, std::optional<GameHash> hash, bool cheats,
                                              const std::string_view name)
{
  // later files override earlier ones when loading, so the last match is the one in use
  std::string ret;
  EnumerateChtFiles(serial, hash, cheats, true, true, false,
                    [&ret, &name](const std::string& filename, const std::string& data, bool from_database) {
                      CodeInfoList codes;
                      ExtractCodeInfo(&codes, data, false, false, nullptr);
                      if (FindCodeInInfoList(codes, name))
                        ret = filename;
                    });
  return ret;
}

bool Cheats::AreCheatsEnabled()
{
  if (Achievements::IsHardcoreModeActive() || g_settings.disable_all_enhancements)
    return false;

  // Only in the gameini.
  const SettingsInterface* sif = Core::GetGameSettingsLayer();
  return (sif && sif->GetBoolValue(CHEATS_CONFIG_SECTION, "EnableCheats", false));
}

bool Cheats::ShouldLoadDatabaseCheats()
{
  // Only in the gameini.
  const SettingsInterface* sif = Core::GetGameSettingsLayer();
  return (sif && sif->GetBoolValue(CHEATS_CONFIG_SECTION, "LoadCheatsFromDatabase", true));
}

const Cheats::CheatCode* Cheats::FindCodeByName(const CheatCodeList& codes, const std::string& name)
{
  for (const std::unique_ptr<CheatCode>& p : codes)
  {
    if (p->GetName() == name)
      return p.get();
  }

  return nullptr;
}

std::optional<DisplayAspectRatio> Cheats::GetWantedAspectRatio()
{
  if (!g_settings.gpu_widescreen_rendering || !g_settings.auto_enable_patches)
    return std::nullopt;

  const DisplayAspectRatio ar = System::GetConfigurationAspectRatio();
  return ((ar.IsValid() && ar != DisplayAspectRatio{4, 3}) || ar == DisplayAspectRatio::Stretch()) ?
           std::optional<DisplayAspectRatio>(ar) :
           std::nullopt;
}

bool Cheats::HasRequiredMemorySize(const CheatCode& code)
{
  // Nothing to check before the system starts: RAM/VRAM is allocated on boot taking patch overrides into account.
  if (!System::IsValid())
    return true;

  const CodeMetadata& metadata = code.GetMetadata();
  const std::optional<CPURAMSize>& ram_size = metadata.override_ram_size;
  const std::optional<GPUVRAMSize>& vram_size = metadata.override_vram_size;
  return ((!ram_size.has_value() || g_bus.ram_size >= Settings::GetCPURAMSizeBytes(ram_size.value())) &&
          (!vram_size.has_value() || vram_size.value() == GPUVRAMSize::Default || GPU::Is2MBVRAMEnabled()));
}

bool Cheats::IsPatchActive(const std::string& name)
{
  // The enabled list can't be used here, because it can contain patches that no longer exist.
  const CheatCode* cc = FindCodeByName(s_locals.patch_codes, name);
  if (!cc)
    return false;

  return (std::ranges::find(s_locals.frame_end_codes, cc) != s_locals.frame_end_codes.end() ||
          std::ranges::find(s_locals.vblank_end_codes, cc) != s_locals.vblank_end_codes.end());
}

bool Cheats::AreAnyPatchesEnabled()
{
  if (g_settings.disable_all_enhancements)
    return false;

  // Look for widescreen patches.
  if (GetWantedAspectRatio().has_value())
    return true;

  // Look for PGXP patches.
  if (g_settings.auto_enable_patches && g_settings.gpu_pgxp_enable)
    return true;

  // Only in the gameini.
  const SettingsInterface* sif = Core::GetGameSettingsLayer();
  return (sif && sif->ContainsValue(PATCHES_CONFIG_SECTION, "Enable"));
}

void Cheats::ReloadEnabledLists(bool reload_restart_patches, bool hc_mode_active)
{
  // no gameini => nothing is going to be enabled, other than patches that stay enabled until reset.
  const SettingsInterface* sif = Core::GetGameSettingsLayer();
  if (sif && AreCheatsEnabled())
    s_locals.enabled_cheats = sif->GetStringList(CHEATS_CONFIG_SECTION, PATCH_ENABLE_CONFIG_KEY);
  else
    s_locals.enabled_cheats = {};

  EnableCodeList prev_patches = std::move(s_locals.enabled_patches);
  s_locals.enabled_patches =
    sif ? sif->GetStringList(PATCHES_CONFIG_SECTION, PATCH_ENABLE_CONFIG_KEY) : EnableCodeList();
  s_locals.restart_pending_patch_count = 0;
  s_locals.blocked_patch_count = 0;

  // Remove user selections blocked by hardcore restrictions, auto-enabled patches are checked as they go.
  if (hc_mode_active)
  {
    for (auto it = s_locals.enabled_patches.begin(); it != s_locals.enabled_patches.end();)
    {
      const CheatCode* cc = FindCodeByName(s_locals.patch_codes, *it);
      if (cc && cc->GetMetadata().disallow_for_achievements)
      {
        WARNING_LOG("Disabling patch {} due to hardcore mode.", *it);
        it = s_locals.enabled_patches.erase(it);
        s_locals.blocked_patch_count++;
      }
      else
      {
        ++it;
      }
    }
  }

  // Automatically enabled patches.
  const std::optional<DisplayAspectRatio> wanted_ar = GetWantedAspectRatio();
  s_locals.has_widescreen_patch =
    wanted_ar.has_value() && EnableWidescreenPatch(s_locals.patch_codes, hc_mode_active, wanted_ar.value());

  // Patches that fix games under PGXP are enabled whenever PGXP is, or only with the depth buffer.
  if (g_settings.auto_enable_patches && g_settings.gpu_pgxp_enable)
  {
    AutoEnablePatches("PGXP", hc_mode_active,
                      [using_depth_buffer = g_settings.gpu_pgxp_depth_buffer](const CodeMetadata& md) {
                        return (md.enable_with_pgxp || (using_depth_buffer && md.enable_with_pgxp_depth));
                      });
  }

  // Patches that complement widescreen are enabled with widescreen rendering, or with any enabled widescreen patch.
  if (g_settings.auto_enable_patches && (wanted_ar.has_value() || IsAnyWidescreenPatchEnabled(hc_mode_active)))
    AutoEnablePatches("widescreen", hc_mode_active, [](const CodeMetadata& md) { return md.enable_with_widescreen; });

  // Only enable the first of exclusive-group patches.
  std::vector<std::string_view> exclusive_groups;
  for (auto it = s_locals.enabled_patches.begin(); it != s_locals.enabled_patches.end();)
  {
    const CheatCode* cc = FindCodeByName(s_locals.patch_codes, *it);
    if (!cc || cc->GetMetadata().exclusive_group.empty()) [[unlikely]]
    {
      ++it;
      continue;
    }

    // Only the first enabled patch of each exclusive group is used.
    const std::string_view group_name = cc->GetMetadata().exclusive_group;
    if (std::ranges::find(exclusive_groups, group_name) == exclusive_groups.end())
    {
      exclusive_groups.push_back(group_name);
      ++it;
    }
    else
    {
      WARNING_LOG("Not enabling patch '{}', another patch in exclusive group '{}' is enabled.", cc->GetName(),
                  group_name);
      it = s_locals.enabled_patches.erase(it);
    }
  }

  if (!reload_restart_patches)
  {
    // Defer new selections that require a restart.
    std::erase_if(s_locals.enabled_patches, [&prev_patches](const std::string& name) {
      const CheatCode* cc = FindCodeByName(s_locals.patch_codes, name);
      if (!cc)
        return false;

      // A save state can change the memory size even for patches that were already active.
      if (HasRequiredMemorySize(*cc))
      {
        if (!cc->GetMetadata().requires_restart)
          return false;
        if (g_settings.apply_patches_without_restart)
          return false;
        if (std::ranges::find(prev_patches, name) != prev_patches.end())
          return false;
      }

      WARNING_LOG("Not enabling patch '{}' until the system is restarted.", name);
      s_locals.restart_pending_patch_count++;
      return true;
    });

    // Keep deselected patches that require a restart while they're still allowed to run.
    for (std::string& name : prev_patches)
    {
      if (std::ranges::find(s_locals.enabled_patches, name) != s_locals.enabled_patches.end())
        continue;

      const CheatCode* cc = FindCodeByName(s_locals.patch_codes, name);
      if (!cc || !cc->GetMetadata().requires_restart)
        continue;
      if (g_settings.apply_patches_without_restart)
        continue;
      if (hc_mode_active && cc->GetMetadata().disallow_for_achievements)
        continue;
      if (!HasRequiredMemorySize(*cc))
        continue;

      WARNING_LOG("Keeping patch '{}' enabled until the system is restarted.", name);
      s_locals.enabled_patches.push_back(std::move(name));
      s_locals.restart_pending_patch_count++;
    }
  }

  // Indexed because we're mutating the list.
  // NOTE: We're deliberately not checking compatibility for parent patches here, because we assume the child flags it.
  for (size_t i = 0; i < s_locals.enabled_patches.size(); i++)
  {
    const CheatCode* cc = FindCodeByName(s_locals.patch_codes, s_locals.enabled_patches[i]);
    if (!cc) [[unlikely]]
      continue;

    // Enable patches required by enabled patches. The list grows as we go, so requirements of requirements are found.
    for (const std::string& required : cc->GetMetadata().required_patches)
    {
      if (std::ranges::find(s_locals.enabled_patches, required) != s_locals.enabled_patches.end())
        continue;

      const CheatCode* required_cc = FindCodeByName(s_locals.patch_codes, required);
      if (!required_cc)
      {
        WARNING_LOG("Patch '{}' requires missing patch '{}'.", cc->GetName(), required);
        continue;
      }

      INFO_LOG("Enabling patch '{}' required by '{}'.", required, cc->GetName());
      s_locals.enabled_patches.push_back(required);
    }
  }
}

u32 Cheats::EnablePatches(CheatCodeList& patches, const EnableCodeList& enable_list, const char* section)
{
  u32 count = 0;
  for (const std::string& code_name : enable_list)
  {
    const auto it = std::ranges::find_if(
      patches, [&code_name](const std::unique_ptr<CheatCode>& p) { return (p->GetMetadata().name == code_name); });
    if (it == patches.end())
    {
      WARNING_LOG("Trying to enable unknown {} {}", section, code_name);
      continue;
    }

    CheatCode* const p = (*it).get();

    if (p->HasOptions())
    {
      // need to extract the option from the ini
      SettingsInterface* sif = Core::GetGameSettingsLayer();
      if (sif) [[likely]]
      {
        if (const std::optional<u32> value = sif->GetOptionalUIntValue(section, p->GetName().c_str(), std::nullopt))
        {
          DEV_LOG("Setting {} option value to 0x{:X}", p->GetName(), value.value());
          p->SetOptionValue(value.value());
        }
      }
    }

    switch (p->GetActivation())
    {
      // ignore manually-activated codes
      case CodeActivation::Manual:
        continue;

      case CodeActivation::EndFrame:
        s_locals.frame_end_codes.push_back(p);
        break;

      case CodeActivation::StartFrame:
        s_locals.vblank_end_codes.push_back(p);
        break;

      default:
        break;
    }

    INFO_LOG("Enabled code from {}: {}", section, p->GetName());
    count++;
  }

  return count;
}

bool Cheats::EnableWidescreenPatch(const CheatCodeList& patches, bool hc_mode_active,
                                   const DisplayAspectRatio& wanted_ar)
{
  for (const std::unique_ptr<CheatCode>& p : patches)
  {
    // don't rely on the name, use the attribute instead
    if (!p->GetMetadata().override_aspect_ratio.has_value() ||
        p->GetMetadata().override_aspect_ratio.value() != wanted_ar)
    {
      continue;
    }

    // don't load banned patches
    if (p->GetMetadata().disallow_for_achievements && hc_mode_active)
      continue;

    // already enabled?
    if (std::ranges::find(s_locals.enabled_patches, p->GetName()) != s_locals.enabled_patches.end())
      return true;

    INFO_LOG("Enabling widescreen patch: {}", p->GetName());
    s_locals.enabled_patches.push_back(p->GetName());
    return true;
  }

  WARNING_LOG("No widescreen patch found for aspect ratio {}.", Settings::GetDisplayAspectRatioName(wanted_ar));
  return false;
}

bool Cheats::IsAnyWidescreenPatchEnabled(bool hc_mode_active)
{
  return std::ranges::any_of(s_locals.patch_codes, [hc_mode_active](const std::unique_ptr<CheatCode>& p) {
    const CodeMetadata& md = p->GetMetadata();
    return (md.override_aspect_ratio.has_value() && (!md.disallow_for_achievements || !hc_mode_active) &&
            std::ranges::find(s_locals.enabled_patches, p->GetName()) != s_locals.enabled_patches.end() &&
            HasRequiredMemorySize(*p));
  });
}

template<typename F>
void Cheats::AutoEnablePatches(std::string_view reason, bool hc_mode_active, const F& predicate)
{
  for (const std::unique_ptr<CheatCode>& p : s_locals.patch_codes)
  {
    if (hc_mode_active && p->GetMetadata().disallow_for_achievements)
      continue;

    if (predicate(p->GetMetadata()) &&
        std::ranges::find(s_locals.enabled_patches, p->GetName()) == s_locals.enabled_patches.end())
    {
      INFO_LOG("Enabling {} patch: {}", reason, p->GetName());
      s_locals.enabled_patches.push_back(p->GetName());
    }
  }
}

void Cheats::ReloadCheats(bool reload_files, bool reload_enabled_list, bool reload_restart_patches, bool verbose,
                          bool verbose_if_changed, bool show_disabled_codes)
{
  // Codes were never applied if the game hasn't started.
  if (System::IsGameStarted())
  {
    for (const CheatCode* code : s_locals.frame_end_codes)
      code->ApplyOnDisable(nullptr);
    for (const CheatCode* code : s_locals.vblank_end_codes)
      code->ApplyOnDisable(nullptr);
  }

  // Reload files if cheats or patches are enabled, and they were not previously.
  const bool patches_are_enabled = AreAnyPatchesEnabled();
  const bool cheats_are_enabled = AreCheatsEnabled();
  const bool cheatdb_is_enabled = cheats_are_enabled && ShouldLoadDatabaseCheats();
  reload_files = reload_files || (patches_are_enabled && !s_locals.patches_enabled);
  reload_files = reload_files || (s_locals.cheats_enabled != cheats_are_enabled);
  reload_files = reload_files || (s_locals.database_cheat_codes_enabled != cheatdb_is_enabled);

  if (reload_files)
  {
    s_locals.patch_codes.clear();
    s_locals.cheat_codes.clear();

    if (const std::string& serial = System::GetGameSerial(); !serial.empty())
    {
      const GameHash hash = System::GetGameHash();

      // The last deselected patch may still be active until reset.
      s_locals.patches_enabled = patches_are_enabled || (!reload_restart_patches && s_locals.active_patch_count > 0);
      if (s_locals.patches_enabled)
      {
        EnumerateChtFiles(serial, hash, false, false, !Achievements::IsHardcoreModeActive(), true,
                          [](const std::string& filename, const std::string& file_contents, bool from_database) {
                            ParseFile(&s_locals.patch_codes, file_contents);
                            if (s_locals.patch_codes.size() > 0)
                              INFO_LOG("Found {} game patches in {}.", s_locals.patch_codes.size(), filename);
                          });
      }

      s_locals.cheats_enabled = cheats_are_enabled;
      s_locals.database_cheat_codes_enabled = cheatdb_is_enabled;
      if (cheats_are_enabled)
      {
        EnumerateChtFiles(serial, hash, true, false, true, cheatdb_is_enabled,
                          [](const std::string& filename, const std::string& file_contents, bool from_database) {
                            ParseFile(&s_locals.cheat_codes, file_contents);
                            if (s_locals.cheat_codes.size() > 0)
                              INFO_LOG("Found {} cheats in {}.", s_locals.cheat_codes.size(), filename);
                          });
      }
    }
  }

  UpdateActiveCodes(reload_enabled_list, reload_restart_patches, verbose, verbose_if_changed, show_disabled_codes);

  // Wait until we know whether a patch must stay active until reset before unloading the files.
  if (!patches_are_enabled && s_locals.active_patch_count == 0)
  {
    s_locals.patch_codes.clear();
    s_locals.patches_enabled = false;
  }

  // Reapply frame end codes immediately. Otherwise you end up with a single frame where the old code is used.
  ApplyFrameEndCodes();
}

void Cheats::OnSystemReset()
{
  if (!s_locals.restart_pending_patch_count)
    return;

  const bool had_setting_overrides = Cheats::HasAnySettingOverrides();
  Cheats::ReloadCheats(true, true, true, false, true, false);
  if (had_setting_overrides || Cheats::HasAnySettingOverrides())
    System::ApplySettings(false);
}

void Cheats::UnloadAll()
{
  s_locals.active_cheat_count = 0;
  s_locals.active_patch_count = 0;
  s_locals.frame_end_codes = ActiveCodeList();
  s_locals.vblank_end_codes = ActiveCodeList();
  GPU::SetVBlankEndCheatsEnabled(false);
  s_locals.enabled_patches = EnableCodeList();
  s_locals.enabled_cheats = EnableCodeList();
  s_locals.restart_pending_patch_count = 0;
  s_locals.blocked_patch_count = 0;
  s_locals.cheat_codes = CheatCodeList();
  s_locals.patch_codes = CheatCodeList();
  s_locals.patches_enabled = false;
  s_locals.cheats_enabled = false;
  s_locals.has_widescreen_patch = false;
  s_locals.database_cheat_codes_enabled = false;
  s_locals.registers.fill(0);
}

bool Cheats::HasAnySettingOverrides()
{
  // we can simply check the active lists...
  for (const ActiveCodeList* list : {&s_locals.frame_end_codes, &s_locals.vblank_end_codes})
  {
    for (const CheatCode* cc : *list)
    {
      if (cc->HasAnySettingOverrides())
        return true;
    }
  }

  return false;
}

void Cheats::ApplySettingOverrides()
{
  for (const ActiveCodeList* list : {&s_locals.frame_end_codes, &s_locals.vblank_end_codes})
  {
    for (const CheatCode* cc : *list)
      cc->ApplySettingOverrides();
  }
}

void Cheats::UpdateActiveCodes(bool reload_enabled_list, bool reload_restart_patches, bool verbose,
                               bool verbose_if_changed, bool show_disabled_codes)
{
  const size_t prev_count = s_locals.frame_end_codes.size() + s_locals.vblank_end_codes.size();
  const u32 prev_restart_pending_patch_count = s_locals.restart_pending_patch_count;

  s_locals.frame_end_codes.clear();
  s_locals.vblank_end_codes.clear();

  s_locals.active_patch_count = 0;
  s_locals.active_cheat_count = 0;

  const bool hc_mode_active = Achievements::IsHardcoreModeActive();

  if (reload_enabled_list)
    ReloadEnabledLists(reload_restart_patches, hc_mode_active);

  if (!g_settings.disable_all_enhancements)
  {
    s_locals.active_patch_count = EnablePatches(s_locals.patch_codes, s_locals.enabled_patches, PATCHES_CONFIG_SECTION);
    s_locals.active_cheat_count =
      AreCheatsEnabled() ? EnablePatches(s_locals.cheat_codes, s_locals.enabled_cheats, CHEATS_CONFIG_SECTION) : 0;
  }

  GPU::SetVBlankEndCheatsEnabled(!s_locals.vblank_end_codes.empty());

  // Display message on first boot when we load patches.
  // Except when it's just GameDB.
  const size_t new_count = s_locals.frame_end_codes.size() + s_locals.vblank_end_codes.size();
  const bool changed =
    (prev_count != new_count || prev_restart_pending_patch_count != s_locals.restart_pending_patch_count);
  if (verbose || (verbose_if_changed && changed))
  {
    if (s_locals.restart_pending_patch_count > 0)
    {
      Host::AddIconOSDMessage(OSDMessageType::Warning, "PatchesPendingRestart", ICON_EMOJI_WARNING,
                              TRANSLATE_PLURAL_STR("Cheats", "%n game patch changes take effect after a restart.",
                                                   "OSD Message", s_locals.restart_pending_patch_count),
                              TRANSLATE_STR("Cheats", "Restart the game to apply them."));
    }
    else
    {
      Host::RemoveKeyedOSDMessage("PatchesPendingRestart");
    }

    if (s_locals.active_patch_count > 0)
    {
      System::SetTaint(System::Taint::Patches);

      // Hidden patches aren't listed in the UI, so don't include them in the count.
      const u32 visible_patch_count =
        static_cast<u32>(std::ranges::count_if(s_locals.patch_codes, [](const std::unique_ptr<CheatCode>& p) {
          return (!p->GetMetadata().hidden && IsPatchActive(p->GetName()));
        }));
      if (visible_patch_count > 0)
      {
        Host::AddIconOSDMessage(
          OSDMessageType::Info, "LoadCheats", ICON_FA_BANDAGE,
          TRANSLATE_PLURAL_STR("Cheats", "%n game patches are active.", "OSD Message", visible_patch_count));
      }
      else
      {
        Host::RemoveKeyedOSDMessage("LoadCheats");
      }
    }
    if (s_locals.active_cheat_count > 0)
    {
      System::SetTaint(System::Taint::Cheats);
      Host::AddIconOSDMessage(
        OSDMessageType::Warning, "LoadCheats", ICON_EMOJI_WARNING,
        TRANSLATE_PLURAL_STR("Cheats", "%n cheats are enabled.", "OSD Message", s_locals.active_cheat_count),
        TRANSLATE_STR("Cheats", "This may crash games."));
    }
    else if (s_locals.active_patch_count == 0)
    {
      if (s_locals.restart_pending_patch_count == 0)
      {
        Host::AddIconOSDMessage(OSDMessageType::Info, "LoadCheats", ICON_FA_BANDAGE,
                                TRANSLATE_STR("Cheats", "No cheats/patches are found or enabled."));
      }
      else
      {
        Host::RemoveKeyedOSDMessage("LoadCheats");
      }
    }
  }

  if (show_disabled_codes && (hc_mode_active || g_settings.disable_all_enhancements))
  {
    const SettingsInterface* sif = Core::GetGameSettingsLayer();
    const u32 requested_cheat_count = (sif && sif->GetBoolValue(CHEATS_CONFIG_SECTION, "EnableCheats", false)) ?
                                        static_cast<u32>(sif->GetStringListSize(CHEATS_CONFIG_SECTION, "Enable")) :
                                        0;
    if (requested_cheat_count > 0 || s_locals.blocked_patch_count > 0)
    {
      const SmallString blocked_cheats_msg =
        TRANSLATE_PLURAL_SSTR("Cheats", "%n cheats", "Cheats blocked by hardcore mode", requested_cheat_count);
      const SmallString blocked_patches_msg =
        TRANSLATE_PLURAL_SSTR("Cheats", "%n patches", "Patches blocked by hardcore mode", s_locals.blocked_patch_count);
      std::string message =
        (requested_cheat_count > 0 && s_locals.blocked_patch_count > 0) ?
          fmt::format(TRANSLATE_FS("Cheats", "{0} and {1} disabled by achievements hardcore mode/safe mode."),
                      blocked_cheats_msg.view(), blocked_patches_msg.view()) :
          fmt::format(TRANSLATE_FS("Cheats", "{} disabled by achievements hardcore mode/safe mode."),
                      (requested_cheat_count > 0) ? blocked_cheats_msg.view() : blocked_patches_msg.view());
      Host::AddIconOSDMessage(OSDMessageType::Warning, "CheatsBlocked", ICON_EMOJI_WARNING, std::move(message));
    }
  }
}

void Cheats::ApplyFrameEndCodes()
{
  // Writing to memory while the BIOS is running/loading the game can break booting.
  if (!System::IsGameStarted())
    return;

  for (const CheatCode* code : s_locals.frame_end_codes)
    code->Apply();
}

void Cheats::ApplyVBlankEndCodes()
{
  if (!System::IsGameStarted())
    return;

  for (const CheatCode* code : s_locals.vblank_end_codes)
    code->Apply();
}

Cheats::RollbackLog Cheats::ApplyOnDisableCodes()
{
  // Codes were never applied, so there's nothing to roll back.
  RollbackLog ret;
  if (!System::IsGameStarted())
    return ret;

  for (const CheatCode* code : s_locals.frame_end_codes)
    code->ApplyOnDisable(&ret);
  for (const CheatCode* code : s_locals.vblank_end_codes)
    code->ApplyOnDisable(&ret);
  return ret;
}

void Cheats::ReapplyOnDisableCodes(const RollbackLog& rollback_list)
{
  for (const RollbackEntry& entry : rollback_list)
  {
    switch (entry.size)
    {
      case MemoryAccessSize::Byte:
        CPU::SafeWriteMemoryByte(entry.address, Truncate8(entry.value));
        break;

      case MemoryAccessSize::HalfWord:
        CPU::SafeWriteMemoryHalfWord(entry.address, Truncate16(entry.value));
        break;

      case MemoryAccessSize::Word:
        CPU::SafeWriteMemoryWord(entry.address, Truncate32(entry.value));
        break;

        UnreachableCode();
    }
  }
}

void Cheats::ApplyAllOnDisableCodes()
{
  if (!System::IsGameStarted())
    return;

  for (const CheatCode* code : s_locals.frame_end_codes)
  {
    if (code->HasRestorableOnDisableEffects())
      code->Apply();
  }
  for (const CheatCode* code : s_locals.vblank_end_codes)
  {
    if (code->HasRestorableOnDisableEffects())
      code->Apply();
  }
}

bool Cheats::EnumerateManualCodes(MoveOnlyFunction<bool(const std::string& name)> callback)
{
  for (const std::unique_ptr<CheatCode>& code : s_locals.cheat_codes)
  {
    if (code->IsManuallyActivated())
    {
      if (!callback(code->GetName()))
        return false;
    }
  }
  return true;
}

bool Cheats::ApplyManualCode(const std::string_view name)
{
  for (const std::unique_ptr<CheatCode>& code : s_locals.cheat_codes)
  {
    if (code->IsManuallyActivated() && code->GetName() == name)
    {
      Host::AddIconOSDMessage(OSDMessageType::Quick, code->GetName(), ICON_FA_BANDAGE,
                              fmt::format(TRANSLATE_FS("Cheats", "Cheat '{}' applied."), code->GetName()));
      code->Apply();
      return true;
    }
  }

  return false;
}

u32 Cheats::GetActivePatchCount()
{
  return s_locals.active_patch_count;
}

u32 Cheats::GetActiveCheatCount()
{
  return s_locals.active_cheat_count;
}

bool Cheats::IsWidescreenPatchActive()
{
  return s_locals.has_widescreen_patch;
}

//////////////////////////////////////////////////////////////////////////
// File Parsing
//////////////////////////////////////////////////////////////////////////

bool Cheats::ExtractCodeInfo(CodeInfoList* dst, std::string_view file_data, bool from_database, bool stop_on_error,
                             Error* error)
{
  CodeInfo current_code;

  std::optional<std::string> legacy_group;
  std::optional<CodeType> legacy_type;
  std::optional<CodeActivation> legacy_activation;
  bool ignore_this_code = false;

  CheatFileReader reader(file_data);

  const auto finish_code = [&dst, &file_data, &stop_on_error, &error, &current_code, &ignore_this_code, &reader]() {
    if (current_code.file_offset_end > current_code.file_offset_body_start)
    {
      current_code.body = StringUtil::StripWhitespace(file_data.substr(
        current_code.file_offset_body_start, current_code.file_offset_end - current_code.file_offset_body_start));
    }
    else if (!current_code.HasAnySettingOverrides())
    {
      if (!reader.LogError(error, stop_on_error, "Empty body for cheat '{}'", current_code.name))
        return false;
    }

    if (!ignore_this_code)
    {
      IgnoreConflictingOverrides(&current_code);
      AppendCheatToList(dst, std::move(current_code));
    }

    return true;
  };

  std::string_view line;
  while (reader.GetLine(&line))
  {
    std::string_view linev = StringUtil::StripWhitespace(line);
    if (linev.empty())
      continue;

    // legacy metadata parsing
    if (linev.starts_with("#group="))
    {
      legacy_group = StringUtil::StripWhitespace(linev.substr(7));
      continue;
    }
    else if (linev.starts_with("#type="))
    {
      legacy_type = ParseTypeName(StringUtil::StripWhitespace(linev.substr(6)));
      if (!legacy_type.has_value()) [[unlikely]]
      {
        if (!reader.LogError(error, stop_on_error, "Unknown type at line {}: {}", reader.GetCurrentLineNumber(), line))
          return false;

        continue;
      }
    }
    else if (linev.starts_with("#activation="))
    {
      legacy_activation = ParseActivationName(StringUtil::StripWhitespace(linev.substr(12)));
      if (!legacy_activation.has_value()) [[unlikely]]
      {
        if (!reader.LogError(error, stop_on_error, "Unknown type at line {}: {}", reader.GetCurrentLineNumber(), line))
          return false;

        continue;
      }
    }

    // skip comments
    if (linev[0] == '#' || linev[0] == ';')
      continue;

    if (linev.front() == '[')
    {
      if (linev.size() < 3 || linev.back() != ']')
      {
        if (!reader.LogError(error, stop_on_error, "Malformed code at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      const std::string_view name = StringUtil::StripWhitespace(linev.substr(1, linev.length() - 2));
      if (name.empty())
      {
        if (!reader.LogError(error, stop_on_error, "Empty code name at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      // new code.
      if (!current_code.name.empty())
      {
        // overwrite existing codes with the same name.
        finish_code();
        current_code = CodeInfo();
        ignore_this_code = false;
      }

      current_code.name =
        legacy_group.has_value() ? fmt::format("{}\\{}", legacy_group.value(), name) : std::string(name);
      current_code.type = legacy_type.value_or(CodeType::Gameshark);
      current_code.activation = legacy_activation.value_or(CodeActivation::EndFrame);
      current_code.file_offset_start = static_cast<u32>(reader.GetCurrentLineOffset());
      current_code.file_offset_end = current_code.file_offset_start;
      current_code.file_offset_body_start = current_code.file_offset_start;
      current_code.from_database = from_database;
      continue;
    }

    // strip comments off end of lines
    linev = StripComment(linev);
    if (linev.empty())
      continue;

    // metadata?
    if (linev.find('=') != std::string_view::npos)
    {
      std::string_view key, value;
      if (!StringUtil::ParseAssignmentString(linev, &key, &value))
      {
        if (!reader.LogError(error, stop_on_error, "Malformed code at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      if (key == "Description")
      {
        current_code.description = UnescapeComment(value);
      }
      else if (key == "Author")
      {
        current_code.author = UnescapeComment(value);
      }
      else if (key == "Type")
      {
        const std::optional<CodeType> type = ParseTypeName(value);
        if (type.has_value()) [[unlikely]]
        {
          current_code.type = type.value();
        }
        else
        {
          if (!reader.LogError(error, stop_on_error, "Unknown code type at line {}: {}", reader.GetCurrentLineNumber(),
                               line))
          {
            return false;
          }
        }
      }
      else if (key == "Activation")
      {
        const std::optional<CodeActivation> activation = ParseActivationName(value);
        if (activation.has_value()) [[unlikely]]
        {
          current_code.activation = activation.value();
        }
        else
        {
          if (!reader.LogError(error, stop_on_error, "Unknown code activation at line {}: {}",
                               reader.GetCurrentLineNumber(), line))
          {
            return false;
          }
        }
      }
      else if (key == "Option")
      {
        if (std::optional<Cheats::CodeOption> opt = ParseOption(value))
        {
          current_code.options.push_back(std::move(opt.value()));
        }
        else
        {
          if (!reader.LogError(error, stop_on_error, "Invalid option declaration at line {}: {}",
                               reader.GetCurrentLineNumber(), line))
          {
            return false;
          }
        }
      }
      else if (key == "OptionRange")
      {
        if (!ParseOptionRange(value, &current_code.option_range_start, &current_code.option_range_end))
        {
          if (!reader.LogError(error, stop_on_error, "Invalid option range declaration at line {}: {}",
                               reader.GetCurrentLineNumber(), line))
          {
            return false;
          }
        }
      }
      else if (key == "Ignore")
      {
        ignore_this_code = StringUtil::FromChars<bool>(value).value_or(false);
      }
      else
      {
        ParseSettingOverride(&current_code, key, value, reader.GetCurrentLineNumber());
      }

      // include metadata in the range, in case there is no body
      if (current_code.file_offset_end == current_code.file_offset_body_start)
      {
        current_code.file_offset_body_start = static_cast<u32>(reader.GetCurrentOffset());
        current_code.file_offset_end = current_code.file_offset_body_start;
      }

      // ignore other keys when we're only grabbing info
      continue;
    }

    if (current_code.name.empty())
    {
      if (!reader.LogError(error, stop_on_error, "Code data specified without name at line {}: {}",
                           reader.GetCurrentLineNumber(), line))
      {
        return false;
      }

      continue;
    }

    if (current_code.file_offset_end == current_code.file_offset_body_start)
      current_code.file_offset_body_start = static_cast<u32>(reader.GetCurrentLineOffset());

    // if it's a code line, update the ending point
    current_code.file_offset_end = static_cast<u32>(reader.GetCurrentOffset());
  }

  // last code.
  if (!current_code.name.empty())
    return finish_code();
  else
    return true;
}

void Cheats::AppendCheatToList(CodeInfoList* dst, CodeInfo code)
{
  const auto iter =
    std::find_if(dst->begin(), dst->end(), [&code](const CodeInfo& rhs) { return code.name == rhs.name; });
  if (iter != dst->end())
    *iter = std::move(code);
  else
    dst->push_back(std::move(code));
}

void Cheats::ParseFile(CheatCodeList* dst_list, const std::string_view file_contents)
{
  CheatFileReader reader(file_contents);

  std::string_view next_code_group;
  CodeMetadata next_code_metadata = {};
  bool next_code_ignored = false;
  std::optional<size_t> code_body_start;

  const auto finish_code = [&dst_list, &file_contents, &reader, &next_code_group, &next_code_metadata,
                            &next_code_ignored, &code_body_start]() {
    if (!code_body_start.has_value() && !next_code_metadata.HasAnySettingOverrides())
    {
      WARNING_LOG("Empty cheat body at line {}", reader.GetCurrentLineNumber());
      next_code_metadata = {};
      return;
    }

    const SmallString code_name(next_code_metadata.name);
    const size_t code_body_offset = code_body_start.value_or(reader.GetCurrentLineOffset());
    const std::string_view code_body =
      file_contents.substr(code_body_offset, reader.GetCurrentLineOffset() - code_body_offset);

    if (!next_code_ignored)
      IgnoreConflictingOverrides(&next_code_metadata);

    Error error;
    std::unique_ptr<CheatCode> code = ParseCode(std::move(next_code_metadata), code_body, &error);
    if (!code)
    {
      WARNING_LOG("Failed to parse code ending on line {}: {}", reader.GetCurrentLineNumber(), error.GetDescription());

      Host::AddIconOSDMessage(OSDMessageType::Error, fmt::format("cheat_parse_error_{}", code_name), ICON_EMOJI_WARNING,
                              fmt::format("{} '{}':\n{}", TRANSLATE_SV("Cheats", "Failed to parse cheat code"),
                                          code_name, error.GetDescription()));
    }

    next_code_group = {};
    next_code_metadata = {};
    code_body_start.reset();
    if (std::exchange(next_code_ignored, false) || !code)
      return;

    // overwrite existing codes with the same name.
    const auto iter = std::find_if(dst_list->begin(), dst_list->end(), [&code](const std::unique_ptr<CheatCode>& rhs) {
      return code->GetName() == rhs->GetName();
    });
    if (iter != dst_list->end())
      *iter = std::move(code);
    else
      dst_list->push_back(std::move(code));
  };

  std::string_view line;
  while (reader.GetLine(&line))
  {
    std::string_view linev = StringUtil::StripWhitespace(line);
    if (linev.empty())
      continue;

    // legacy metadata parsing
    if (linev.starts_with("#group="))
    {
      next_code_group = StringUtil::StripWhitespace(linev.substr(7));
      continue;
    }
    else if (linev.starts_with("#type="))
    {
      const std::optional<CodeType> type = ParseTypeName(StringUtil::StripWhitespace(linev.substr(6)));
      if (!type.has_value())
        WARNING_LOG("Unknown type at line {}: {}", reader.GetCurrentLineNumber(), line);
      else
        next_code_metadata.type = type.value();

      continue;
    }
    else if (linev.starts_with("#activation="))
    {
      const std::optional<CodeActivation> activation =
        ParseActivationName(StringUtil::StripWhitespace(linev.substr(12)));
      if (!activation.has_value())
        WARNING_LOG("Unknown type at line {}: {}", reader.GetCurrentLineNumber(), line);
      else
        next_code_metadata.activation = activation.value();

      continue;
    }

    // skip comments
    if (linev[0] == '#' || linev[0] == ';')
      continue;

    if (linev.front() == '[')
    {
      if (linev.size() < 3 || linev.back() != ']')
      {
        WARNING_LOG("Malformed code at line {}: {}", reader.GetCurrentLineNumber(), line);
        continue;
      }

      const std::string_view name = StringUtil::StripWhitespace(linev.substr(1, linev.length() - 2));
      if (name.empty())
      {
        WARNING_LOG("Empty cheat code name at line {}: {}", reader.GetCurrentLineNumber(), line);
        continue;
      }

      if (!next_code_metadata.name.empty())
        finish_code();

      // new code.
      next_code_metadata.name =
        next_code_group.empty() ? std::string(name) : fmt::format("{}\\{}", next_code_group, name);
      continue;
    }

    // strip comments off end of lines
    linev = StripComment(linev);
    if (linev.empty())
      continue;

    // metadata?
    if (linev.find('=') != std::string_view::npos)
    {
      std::string_view key, value;
      if (!StringUtil::ParseAssignmentString(linev, &key, &value))
      {
        WARNING_LOG("Malformed code at line {}: {}", reader.GetCurrentLineNumber(), line);
        continue;
      }

      if (key == "Type")
      {
        const std::optional<CodeType> type = ParseTypeName(value);
        if (!type.has_value())
          WARNING_LOG("Unknown code type at line {}: {}", reader.GetCurrentLineNumber(), line);
        else
          next_code_metadata.type = type.value();
      }
      else if (key == "Activation")
      {
        const std::optional<CodeActivation> activation = ParseActivationName(value);
        if (!activation.has_value())
          WARNING_LOG("Unknown code activation at line {}: {}", reader.GetCurrentLineNumber(), line);
        else
          next_code_metadata.activation = activation.value();
      }
      else if (key == "Option" || key == "OptionRange")
      {
        // we don't care about the actual values, we load them from the config
        next_code_metadata.has_options = true;
      }
      else if (key == "Author" || key == "Description")
      {
        // ignored when loading
      }
      else if (key == "Ignore")
      {
        next_code_ignored = StringUtil::FromChars<bool>(value).value_or(false);
      }
      else if (!ParseSettingOverride(&next_code_metadata, key, value, reader.GetCurrentLineNumber()))
      {
        WARNING_LOG("Unknown parameter {} at line {}", key, reader.GetCurrentLineNumber());
      }

      continue;
    }

    if (!code_body_start.has_value())
      code_body_start = reader.GetCurrentLineOffset();
  }

  finish_code();
}

CPURAMSize Cheats::MergeRAMSize(std::optional<CPURAMSize> a, CPURAMSize b)
{
  // Largest size takes precedence, and the full mapping is forced if either side forces it.
  // nullopt compares less than any size.
  const CPURAMSize larger = (a.has_value() && a.value() > b) ? a.value() : b;
  return (Settings::IsCPURAMSizeForced(a.value_or(CPURAMSize::Default)) || Settings::IsCPURAMSizeForced(b)) ?
           Settings::GetForcedCPURAMSize(larger) :
           larger;
}

bool Cheats::ParseSettingOverride(CodeMetadata* metadata, const std::string_view key, const std::string_view value,
                                  u32 line_number)
{
  if (key == "OverrideAspectRatio")
  {
    const std::optional<DisplayAspectRatio> aspect_ratio = Settings::ParseDisplayAspectRatio(value);
    if (!aspect_ratio.has_value())
      WARNING_LOG("Unknown aspect ratio at line {}: {}", line_number, value);
    else
      metadata->override_aspect_ratio = aspect_ratio;
  }
  else if (key == "OverrideVideoTiming")
  {
    const std::optional<ForceVideoTimingMode> video_timing = Settings::ParseForceVideoTimingName(value);
    if (!video_timing.has_value())
      WARNING_LOG("Unknown video timing at line {}: {}", line_number, value);
    else
      metadata->override_video_timing = video_timing;
  }
  else if (key == "OverrideCPUOverclock")
  {
    const std::optional<u32> ocvalue = StringUtil::FromCharsExact<u32>(value);
    if (!ocvalue.has_value() || ocvalue.value() == 0)
      WARNING_LOG("Invalid CPU overclock at line {}: {}", line_number, value);
    else
      metadata->override_cpu_overclock = ocvalue.value();
  }
  else if (key == "OverrideCPUOverclockWith")
  {
    // OverrideCPUOverclockWith = Patch Name:200
    const std::string_view::size_type pos = value.rfind(':');
    if (pos == std::string_view::npos)
    {
      WARNING_LOG("Missing CPU overclock at line {}: {}", line_number, value);
      return true;
    }

    const std::string_view patch_name = StringUtil::StripWhitespace(value.substr(0, pos));
    const std::optional<u32> ocvalue =
      StringUtil::FromCharsExact<u32>(StringUtil::StripWhitespace(value.substr(pos + 1)));
    if (patch_name.empty())
      WARNING_LOG("Empty patch name at line {}: {}", line_number, value);
    else if (!ocvalue.has_value() || ocvalue.value() == 0)
      WARNING_LOG("Invalid CPU overclock at line {}: {}", line_number, value);
    else
      metadata->override_cpu_overclock_with.emplace_back(UnescapeComment(patch_name), ocvalue.value());
  }
  else if (key == "DisableWidescreenRendering")
  {
    metadata->disable_widescreen_rendering = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "ForcePGXPPreserveProjectionPrecision")
  {
    metadata->force_pgxp_preserve_projection_precision = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "OverridePGXPCPUMode")
  {
    const std::optional<bool> enabled = StringUtil::FromChars<bool>(value);
    if (!enabled.has_value())
      WARNING_LOG("Invalid PGXP CPU mode at line {}: {}", line_number, value);
    else
      metadata->override_pgxp_cpu_mode = enabled;
  }
  else if (key == "ForceVSyncTimeoutScaling")
  {
    metadata->force_vsync_timeout_scaling = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "ForceSPUImmediateKeyOnOff")
  {
    metadata->force_spu_immediate_key_on_off = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "DrawOversizedPolygons")
  {
    metadata->draw_oversized_polygons = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "OverrideCDROMMaxReadSpeedupCycles")
  {
    const std::optional<u32> cycles = StringUtil::FromCharsExact<u32>(value);
    if (!cycles.has_value() || cycles.value() == 0 || cycles.value() > Settings::MAX_CDROM_MAX_READ_SPEEDUP_CYCLES)
      WARNING_LOG("Invalid CD-ROM read speedup cycles at line {}: {}", line_number, value);
    else
      metadata->override_cdrom_max_read_speedup_cycles = cycles;
  }
  else if (key == "OverrideRAMSize")
  {
    // Largest size wins if multiple keys are present. nullopt compares less than any size.
    const std::optional<CPURAMSize> size = Settings::ParseCPURAMSize(value);
    if (!size.has_value())
      WARNING_LOG("Invalid RAM size at line {}: {}", line_number, value);
    else
      metadata->override_ram_size = MergeRAMSize(metadata->override_ram_size, size.value());
  }
  else if (key == "Enable8MBRAM" || key == "Enable16MBRAM")
  {
    const CPURAMSize size = (key == "Enable16MBRAM") ? CPURAMSize::Expanded16MB : CPURAMSize::Expanded8MB;
    if (StringUtil::FromChars<bool>(value).value_or(false))
      metadata->override_ram_size = MergeRAMSize(metadata->override_ram_size, size);
  }
  else if (key == "ForceFullRAMMapping")
  {
    // Old files wrote this after OverrideRAMSize, so it upgrades the size that has already been parsed.
    if (StringUtil::FromChars<bool>(value).value_or(false) && metadata->override_ram_size.has_value())
      metadata->override_ram_size = Settings::GetForcedCPURAMSize(metadata->override_ram_size.value());
  }
  else if (key == "OverrideVRAMSize")
  {
    // Largest size wins if multiple keys are present. nullopt compares less than any size.
    const std::optional<GPUVRAMSize> size = Settings::ParseGPUVRAMSize(value);
    if (!size.has_value())
      WARNING_LOG("Invalid VRAM size at line {}: {}", line_number, value);
    else if (metadata->override_vram_size < size)
      metadata->override_vram_size = size.value();
  }
  else if (key == "DisallowForAchievements")
  {
    metadata->disallow_for_achievements = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "EnableWithPGXP")
  {
    metadata->enable_with_pgxp = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "EnableWithPGXPDepth")
  {
    metadata->enable_with_pgxp_depth = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "EnableWithWidescreen")
  {
    metadata->enable_with_widescreen = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "RequiresRestart")
  {
    metadata->requires_restart = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else if (key == "Requires")
  {
    if (value.empty())
      WARNING_LOG("Empty required patch name at line {}", line_number);
    else
      metadata->required_patches.push_back(UnescapeComment(value));
  }
  else if (key == "ExclusiveGroup")
  {
    metadata->exclusive_group = UnescapeComment(value);
  }
  else if (key == "Hidden")
  {
    metadata->hidden = StringUtil::FromChars<bool>(value).value_or(false);
  }
  else
  {
    return false;
  }

  return true;
}

void Cheats::IgnoreConflictingOverrides(CodeMetadata* metadata)
{
  if (metadata->enable_with_widescreen && metadata->override_aspect_ratio.has_value())
  {
    WARNING_LOG("Ignoring OverrideAspectRatio conflicting with EnableWithWidescreen in '{}' patch.", metadata->name);
    metadata->override_aspect_ratio.reset();
  }
}

std::optional<Cheats::CodeOption> Cheats::ParseOption(const std::string_view value)
{
  // Option = Value1:0x1
  std::optional<CodeOption> ret;
  if (const std::string_view::size_type pos = value.rfind(':'); pos != std::string_view::npos)
  {
    const std::string_view opt_name = StringUtil::StripWhitespace(value.substr(0, pos));
    const std::optional<u32> opt_value =
      StringUtil::FromCharsWithOptionalBase<u32>(StringUtil::StripWhitespace(value.substr(pos + 1)));
    if (opt_value.has_value())
      ret = CodeOption(UnescapeComment(opt_name), opt_value.value());
  }
  return ret;
}

bool Cheats::ParseOptionRange(const std::string_view value, u16* out_range_start, u16* out_range_end)
{
  // OptionRange = 0:255
  if (const std::string_view::size_type pos = value.rfind(':'); pos != std::string_view::npos)
  {
    const std::optional<u32> start =
      StringUtil::FromCharsWithOptionalBase<u32>(StringUtil::StripWhitespace(value.substr(0, pos)));
    const std::optional<u32> end =
      StringUtil::FromCharsWithOptionalBase<u32>(StringUtil::StripWhitespace(value.substr(pos + 1)));
    if (start.has_value() && end.has_value() && start.value() <= std::numeric_limits<u16>::max() &&
        end.value() <= std::numeric_limits<u16>::max() && end.value() > start.value())
    {
      *out_range_start = static_cast<u16>(start.value());
      *out_range_end = static_cast<u16>(end.value());
      return true;
    }
  }

  return false;
}

std::string_view Cheats::StripComment(const std::string_view line)
{
  // comments start at the first # or ; that is not escaped with a backslash
  size_t pos = line.find_first_of("#;");
  while (pos != std::string_view::npos && pos > 0 && line[pos - 1] == '\\')
    pos = line.find_first_of("#;", pos + 1);

  return StringUtil::StripWhitespace(line.substr(0, pos));
}

std::string Cheats::EscapeComment(const std::string_view value)
{
  std::string ret(value);
  StringUtil::ReplaceAll(&ret, ";", "\\;");
  StringUtil::ReplaceAll(&ret, "#", "\\#");
  return ret;
}

std::string Cheats::UnescapeComment(const std::string_view value)
{
  std::string ret(value);
  StringUtil::ReplaceAll(&ret, "\\;", ";");
  StringUtil::ReplaceAll(&ret, "\\#", "#");
  return ret;
}

//////////////////////////////////////////////////////////////////////////
// File Importing
//////////////////////////////////////////////////////////////////////////

bool Cheats::ExportCodesToFile(std::string path, const CodeInfoList& codes, Error* error)
{
  if (codes.empty())
  {
    Error::SetStringView(error, "Code list is empty.");
    return false;
  }

  auto fp = FileSystem::CreateAtomicRenamedFile(std::move(path), error);
  if (!fp)
    return false;

  for (const CodeInfo& code : codes)
  {
    const std::string code_body = FormatCodeForFile(code);
    if (std::fwrite(code_body.data(), code_body.length(), 1, fp.get()) != 1 || std::fputc('\n', fp.get()) == EOF)
    {
      Error::SetErrno(error, "fwrite() failed: ", errno);
      FileSystem::DiscardAtomicRenamedFile(fp);
      return false;
    }
  }

  return FileSystem::CommitAtomicRenamedFile(fp, error);
}

bool Cheats::ImportCodesFromString(CodeInfoList* dst, const std::string_view file_contents, FileFormat file_format,
                                   bool stop_on_error, Error* error)
{
  if (file_format == FileFormat::Unknown)
    file_format = DetectFileFormat(file_contents);

  if (file_format == FileFormat::DuckStation)
  {
    if (!ExtractCodeInfo(dst, file_contents, false, stop_on_error, error))
      return false;
  }
  else if (file_format == FileFormat::PCSX)
  {
    if (!ImportPCSXFile(dst, file_contents, stop_on_error, error))
      return false;
  }
  else if (file_format == FileFormat::Libretro)
  {
    if (!ImportLibretroFile(dst, file_contents, stop_on_error, error))
      return false;
  }
  else if (file_format == FileFormat::EPSXe)
  {
    if (!ImportEPSXeFile(dst, file_contents, stop_on_error, error))
      return false;
  }
  else
  {
    Error::SetStringView(error, "Unknown file format.");
    return false;
  }

  if (dst->empty())
  {
    Error::SetStringView(error, "No codes found in file.");
    return false;
  }

  return true;
}

Cheats::FileFormat Cheats::DetectFileFormat(const std::string_view file_contents)
{
  CheatFileReader reader(file_contents);
  std::string_view line;
  while (reader.GetLine(&line))
  {
    // skip comments/empty lines
    std::string_view linev = StringUtil::StripWhitespace(line);
    if (linev.empty() || linev[0] == ';' || linev[0] == '#')
      continue;

    if (linev.starts_with("cheats"))
      return FileFormat::Libretro;

    // native if we see brackets and a type string
    if (linev[0] == '[' && file_contents.find("\nType ="))
      return FileFormat::DuckStation;

    // pcsxr if we see brackets
    if (linev[0] == '[')
      return FileFormat::PCSX;

    // otherwise if it's a code, it's probably epsxe
    if (StringUtil::IsHexDigit(linev[0]))
      return FileFormat::EPSXe;
  }

  return FileFormat::Unknown;
}

bool Cheats::ImportPCSXFile(CodeInfoList* dst, const std::string_view file_contents, bool stop_on_error, Error* error)
{
  CheatFileReader reader(file_contents);
  CodeInfo current_code;

  const auto finish_code = [&dst, &file_contents, &stop_on_error, &error, &current_code, &reader]() {
    if (current_code.file_offset_end <= current_code.file_offset_body_start)
    {
      if (!reader.LogError(error, stop_on_error, "Empty body for cheat '{}'", current_code.name))
        return false;
    }

    current_code.body =
      StringUtil::StripWhitespace(std::string_view(file_contents)
                                    .substr(current_code.file_offset_body_start,
                                            current_code.file_offset_end - current_code.file_offset_body_start));

    AppendCheatToList(dst, std::move(current_code));
    return true;
  };

  std::string_view line;
  while (reader.GetLine(&line))
  {
    std::string_view linev = StringUtil::StripWhitespace(line);
    if (linev.empty() || linev[0] == '#' || linev[0] == ';')
      continue;

    if (linev.front() == '[')
    {
      if (linev.size() < 3 || linev.back() != ']' || (linev[1] == '*' && linev.size() < 4))
      {
        if (!reader.LogError(error, stop_on_error, "Malformed code at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      std::string_view name_part = StringUtil::StripWhitespace(linev.substr(1, linev.length() - 2));
      if (!name_part.empty() && name_part.front() == '*')
        name_part = name_part.substr(1);
      if (name_part.empty())
      {
        if (!reader.LogError(error, stop_on_error, "Empty code name at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      // new code.
      if (!current_code.name.empty() && !finish_code())
        return false;

      current_code = CodeInfo();
      current_code.name = name_part;
      current_code.file_offset_start = static_cast<u32>(reader.GetCurrentLineOffset());
      current_code.file_offset_end = current_code.file_offset_start;
      current_code.file_offset_body_start = current_code.file_offset_start;
      current_code.type = CodeType::Gameshark;
      current_code.activation = CodeActivation::EndFrame;
      current_code.from_database = false;
      continue;
    }

    // strip comments off end of lines
    const std::string_view::size_type comment_pos = linev.find_last_of("#;");
    if (comment_pos != std::string_view::npos)
    {
      linev = StringUtil::StripWhitespace(linev.substr(0, comment_pos));
      if (linev.empty())
        continue;
    }

    if (current_code.name.empty())
    {
      if (!reader.LogError(error, stop_on_error, "Code data specified without name at line {}: {}",
                           reader.GetCurrentLineNumber(), line))
      {
        return false;
      }

      continue;
    }

    if (current_code.file_offset_body_start == current_code.file_offset_start)
      current_code.file_offset_body_start = static_cast<u32>(reader.GetCurrentLineOffset());

    // if it's a code line, update the ending point
    current_code.file_offset_end = static_cast<u32>(reader.GetCurrentOffset());
  }

  // last code.
  if (!current_code.name.empty() && !finish_code())
    return false;

  return true;
}

bool Cheats::ImportLibretroFile(CodeInfoList* dst, const std::string_view file_contents, bool stop_on_error,
                                Error* error)
{
  std::vector<std::pair<std::string_view, std::string_view>> kvp;

  static constexpr auto FindKey = [](const std::vector<std::pair<std::string_view, std::string_view>>& kvp,
                                     const std::string_view search) -> const std::string_view* {
    for (const auto& it : kvp)
    {
      if (StringUtil::EqualNoCase(search, it.first))
        return &it.second;
    }

    return nullptr;
  };

  static constexpr auto RemoveQuotes = [](const std::string_view sv) {
    if (sv.length() >= 2 && sv.front() == '"' && sv.back() == '"')
      return sv.substr(1, sv.length() - 2);
    else
      return sv;
  };

  CheatFileReader reader(file_contents);
  std::string_view line;
  while (reader.GetLine(&line))
  {
    const std::string_view linev = StringUtil::StripWhitespace(line);
    if (linev.empty())
      continue;

    // skip comments
    if (linev[0] == '#' || linev[0] == ';')
      continue;

    std::string_view key, value;
    if (!StringUtil::ParseAssignmentString(linev, &key, &value))
    {
      if (!reader.LogError(error, stop_on_error, "Malformed code at line {}: {}", reader.GetCurrentLineNumber(), line))
        return false;

      continue;
    }

    // remove quotes
    key = RemoveQuotes(key);
    value = RemoveQuotes(value);

    kvp.emplace_back(key, value);
  }

  if (kvp.empty())
  {
    reader.LogError(error, stop_on_error, "No key/values found.");
    return false;
  }

  const std::string_view* num_cheats_value = FindKey(kvp, "cheats");
  const u32 num_cheats = num_cheats_value ? StringUtil::FromChars<u32>(*num_cheats_value).value_or(0) : 0;
  if (num_cheats == 0)
    return false;

  u32 num_cheats_added = 0;
  for (u32 i = 0; i < num_cheats; i++)
  {
    const std::string_view* desc = FindKey(kvp, TinyString::from_format("cheat{}_desc", i));
    const std::string_view* code = FindKey(kvp, TinyString::from_format("cheat{}_code", i));
    if (!desc || desc->empty() || !code || code->empty())
    {
      // Some file exporters have fewer cheats in the file than the count key (e.g. gamehacking.org).
      WARNING_LOG("Missing desc/code for cheat {}", i);
      continue;
    }

    // Need to convert + to newlines.
    CodeInfo info;
    info.name = *desc;
    info.body = StringUtil::ReplaceAll(*code, '+', '\n');
    AppendCheatToList(dst, std::move(info));
    num_cheats_added++;
  }

  if (num_cheats_added == 0)
  {
    Error::SetStringView(error, "No cheats found.");
    return false;
  }

  return true;
}

bool Cheats::ImportEPSXeFile(CodeInfoList* dst, const std::string_view file_contents, bool stop_on_error, Error* error)
{
  CheatFileReader reader(file_contents);
  CodeInfo current_code;

  const auto finish_code = [&dst, &file_contents, &stop_on_error, &error, &current_code, &reader]() {
    if (current_code.file_offset_end <= current_code.file_offset_body_start)
    {
      if (!reader.LogError(error, stop_on_error, "Empty body for cheat '{}'", current_code.name))
        return false;
    }

    current_code.body =
      StringUtil::StripWhitespace(std::string_view(file_contents)
                                    .substr(current_code.file_offset_body_start,
                                            current_code.file_offset_end - current_code.file_offset_body_start));

    AppendCheatToList(dst, std::move(current_code));
    return true;
  };

  std::string_view line;
  while (reader.GetLine(&line))
  {
    std::string_view linev = StringUtil::StripWhitespace(line);
    if (linev.empty() || linev[0] == ';')
      continue;

    if (linev.front() == '#')
    {
      if (linev.size() < 2)
      {
        if (!reader.LogError(error, stop_on_error, "Malformed code at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      const std::string_view name_part = StringUtil::StripWhitespace(linev.substr(1));
      if (name_part.empty())
      {
        if (!reader.LogError(error, stop_on_error, "Empty code name at line {}: {}", reader.GetCurrentLineNumber(),
                             line))
        {
          return false;
        }

        continue;
      }

      if (!current_code.name.empty() && !finish_code())
        return false;

      // new code.
      current_code = CodeInfo();
      current_code.name = name_part;
      current_code.file_offset_start = static_cast<u32>(reader.GetCurrentOffset());
      current_code.file_offset_end = current_code.file_offset_start;
      current_code.file_offset_body_start = current_code.file_offset_start;
      current_code.type = CodeType::Gameshark;
      current_code.activation = CodeActivation::EndFrame;
      current_code.from_database = false;
      continue;
    }

    if (current_code.name.empty())
    {
      if (!reader.LogError(error, stop_on_error, "Code data specified without name at line {}: {}",
                           reader.GetCurrentLineNumber(), line))
      {
        return false;
      }

      continue;
    }

    // if it's a code line, update the ending point
    current_code.file_offset_end = static_cast<u32>(reader.GetCurrentOffset());
  }

  // last code.
  if (!current_code.name.empty() && !finish_code())
    return false;

  return true;
}

bool Cheats::ImportOldChtFile(const std::string_view serial)
{
  const GameDatabase::Entry* dbentry = GameDatabase::GetEntryForSerial(serial);
  if (!dbentry || dbentry->title.empty())
    return false;

  const std::string old_path =
    fmt::format("{}" FS_OSPATH_SEPARATOR_STR "{}.cht", EmuFolders::Cheats, dbentry->GetSaveTitle());
  if (!FileSystem::FileExists(old_path.c_str()))
    return false;

  Error error;
  std::optional<std::string> old_data = FileSystem::ReadFileToString(old_path.c_str(), &error);
  if (!old_data.has_value())
  {
    ERROR_LOG("Failed to open old cht file '{}' for importing: {}", Path::GetFileName(old_path),
              error.GetDescription());
    return false;
  }

  CodeInfoList new_codes;
  if (!ImportCodesFromString(&new_codes, old_data.value(), FileFormat::Unknown, false, &error) || new_codes.empty())
  {
    ERROR_LOG("Failed to import old cht file '{}': {}", Path::GetFileName(old_path), error.GetDescription());
    return false;
  }

  const std::string new_path = GetChtFilename(serial, std::nullopt, true);
  if (!SaveCodesToFile(new_path.c_str(), new_codes, &error))
  {
    ERROR_LOG("Failed to write new cht file '{}': {}", Path::GetFileName(new_path), error.GetDescription());
    return false;
  }

  INFO_LOG("Imported {} codes from {}.", new_codes.size(), Path::GetFileName(old_path));
  return true;
}

//////////////////////////////////////////////////////////////////////////
// Gameshark codes
//////////////////////////////////////////////////////////////////////////

namespace Cheats::GamesharkHandlers {

using Instruction = GamesharkCheatCode::Instruction;
using InstructionCode = GamesharkCheatCode::InstructionCode;
using InstructionList = std::vector<Instruction>;

static bool IsConditionalInstruction(InstructionCode code)
{
  switch (code)
  {
    case InstructionCode::CompareEqual16:       // D0
    case InstructionCode::CompareNotEqual16:    // D1
    case InstructionCode::CompareLess16:        // D2
    case InstructionCode::CompareGreater16:     // D3
    case InstructionCode::CompareEqual8:        // E0
    case InstructionCode::CompareNotEqual8:     // E1
    case InstructionCode::CompareLess8:         // E2
    case InstructionCode::CompareGreater8:      // E3
    case InstructionCode::CompareButtons:       // D4
    case InstructionCode::ExtCompareEqual32:    // A0
    case InstructionCode::ExtCompareNotEqual32: // A1
    case InstructionCode::ExtCompareLess32:     // A2
    case InstructionCode::ExtCompareGreater32:  // A3
      return true;

    default:
      return false;
  }
}

static u32 GetBlockPayloadLength(const Instruction& inst)
{
  switch (inst.code)
  {
    case InstructionCode::ExtBlockWrite:
      return (inst.value32 / 2) + (inst.value32 & 1);

    case InstructionCode::ExtBlockWriteIfMatchWithRestore:
    case InstructionCode::ExtBlockWriteIfMatch:
      return inst.value32;

    case InstructionCode::InternalMaskedWrite:
      return (inst.value32 * 2 + sizeof(Instruction) - 1) / sizeof(Instruction);

    case InstructionCode::InternalMatchWrite16:
    case InstructionCode::InternalMatchWriteWithRestore16:
    case InstructionCode::InternalMatchWriteWithRestore8:
      return (inst.value32 * 3 + sizeof(Instruction) - 1) / sizeof(Instruction);

    default:
      return 0;
  }
}

static u32 GetPayloadLength(const Instruction& inst)
{
  switch (inst.code)
  {
    case InstructionCode::ExtConstantForceRange16:
    case InstructionCode::Slide:
    case InstructionCode::ExtImprovedSlide:
    case InstructionCode::MemoryCopy:
      return 1;

    case InstructionCode::ExtFindAndReplace:
      return 4;

    default:
      return GetBlockPayloadLength(inst);
  }
}

static std::tuple<InstructionCode, u32> GetMergeCode(InstructionCode code)
{
  switch (code)
  {
    case InstructionCode::ConstantWrite8:
      return {InstructionCode::InternalMaskedWrite, static_cast<u32>(sizeof(u8))};

    case InstructionCode::ConstantWrite16:
      return {InstructionCode::InternalMaskedWrite, static_cast<u32>(sizeof(u16))};

    case InstructionCode::ExtConstantWrite32:
      return {InstructionCode::InternalMaskedWrite, static_cast<u32>(sizeof(u32))};

    case InstructionCode::ExtConstantWriteIfMatch16:
      return {InstructionCode::InternalMatchWrite16, static_cast<u32>(sizeof(u16))};

    case InstructionCode::ExtConstantWriteIfMatchWithRestore16:
      return {InstructionCode::InternalMatchWriteWithRestore16, static_cast<u32>(sizeof(u16))};

    case InstructionCode::ExtConstantWriteIfMatchWithRestore8:
      return {InstructionCode::InternalMatchWriteWithRestore8, static_cast<u32>(sizeof(u8))};

    default:
      return {InstructionCode::Nop, 0};
  }
}

} // namespace Cheats::GamesharkHandlers

Cheats::GamesharkCheatCode::GamesharkCheatCode(CodeMetadata metadata) : CheatCode(std::move(metadata))
{
}

Cheats::GamesharkCheatCode::~GamesharkCheatCode() = default;

static std::optional<u32> ParseHexOptionMask(const std::string_view str, u8* out_option_start, u8* out_option_count)
{
  if (str.length() > 8)
    return std::nullopt;

  const u32 num_nibbles = static_cast<u32>(str.size());
  std::array<char, 8> nibble_values;
  u32 option_nibble_start = 0;
  u32 option_nibble_count = 0;
  bool last_was_option = false;
  for (u32 i = 0; i < num_nibbles; i++)
  {
    if (str[i] == '?')
    {
      if (option_nibble_count == 0)
      {
        option_nibble_start = i;
      }
      else if (!last_was_option)
      {
        // ? must be consecutive
        return std::nullopt;
      }

      option_nibble_count++;
      last_was_option = true;
      nibble_values[i] = '0';
    }
    else if (StringUtil::IsHexDigit(str[i]))
    {
      last_was_option = false;
      nibble_values[i] = str[i];
    }
    else
    {
      // not a valid hex digit
      return std::nullopt;
    }
  }

  // use stringutil to decode it, it has zeros in the place
  const std::optional<u32> parsed = StringUtil::FromChars<u32>(std::string_view(nibble_values.data(), num_nibbles), 16);
  if (!parsed.has_value()) [[unlikely]]
    return std::nullopt;

  // LSB comes first, so reverse
  *out_option_start = static_cast<u8>((num_nibbles - option_nibble_start - option_nibble_count) * 4);
  *out_option_count = static_cast<u8>(option_nibble_count * 4);
  return parsed;
}

std::unique_ptr<Cheats::GamesharkCheatCode> Cheats::GamesharkCheatCode::Parse(CodeMetadata metadata,
                                                                              const std::string_view data, Error* error)
{
  std::unique_ptr<GamesharkCheatCode> code = std::make_unique<GamesharkCheatCode>(std::move(metadata));
  CheatFileReader reader(data);
  std::string_view line;
  while (reader.GetLine(&line))
  {
    // skip comments/empty lines
    const std::string_view linev = StripComment(line);
    if (linev.empty() || !StringUtil::IsHexDigit(linev[0]))
      continue;

    std::string_view next;
    const std::optional<u32> first = StringUtil::FromChars<u32>(linev, 16, &next);
    if (!first.has_value())
    {
      Error::SetStringFmt(error, "Malformed instruction at line {}: {}", reader.GetCurrentLineNumber(), linev);
      code.reset();
      break;
    }

    size_t next_offset = 0;
    while (next_offset < next.size() && next[next_offset] != '?' && !StringUtil::IsHexDigit(next[next_offset]))
      next_offset++;
    next = (next_offset < next.size()) ? next.substr(next_offset) : std::string_view();

    std::optional<u32> second;
    if (next.find('?') != std::string_view::npos)
    {
      u8 option_bitpos = 0, option_bitcount = 0;
      second = ParseHexOptionMask(next, &option_bitpos, &option_bitcount);
      if (second.has_value())
      {
        code->option_instruction_values.emplace_back(static_cast<u32>(code->instructions.size()), option_bitpos,
                                                     option_bitcount);
      }
    }
    else
    {
      second = StringUtil::FromChars<u32>(next, 16);
    }

    if (!second.has_value())
    {
      Error::SetStringFmt(error, "Malformed instruction at line {}: {}", reader.GetCurrentLineNumber(), linev);
      code.reset();
      break;
    }

    Instruction inst;
    inst.first = first.value();
    inst.second = second.value();
    code->instructions.push_back(inst);
  }

  // patches can consist of only setting overrides
  if (code && code->instructions.empty() && !code->HasAnySettingOverrides())
  {
    Error::SetStringFmt(error, "No instructions in code.");
    code.reset();
  }

  if (code && !code->DeinterleaveBlockInstructions(error))
    code.reset();

  if (code)
    code->MergeInstructions();

  return code;
}

bool Cheats::GamesharkCheatCode::DeinterleaveBlockInstructions(Error* error)
{
  // Repack block write payloads into a contiguous stream of words, so they can be compared/copied directly.
  const u32 count = static_cast<u32>(instructions.size());
  for (u32 index = 0; index < count;)
  {
    const Instruction& inst = instructions[index];
    switch (inst.code)
    {
      case InstructionCode::ExtBlockWrite:
      case InstructionCode::ExtBlockWriteIfMatchWithRestore:
      case InstructionCode::ExtBlockWriteIfMatch:
      {
        const u32 num_words = inst.value32;
        const u32 payload_length = GamesharkHandlers::GetBlockPayloadLength(inst);
        if (num_words == 0 || payload_length > (count - index - 1))
        {
          Error::SetStringFmt(error, "Incomplete block write instruction: {:08X} {:08X}", inst.first, inst.second);
          return false;
        }
        for (const auto& [option_index, bitpos_start, bit_count] : option_instruction_values)
        {
          if (option_index >= index && option_index <= (index + payload_length))
          {
            Error::SetStringFmt(error, "Options are not supported in block write instruction: {:08X} {:08X}",
                                inst.first, inst.second);
            return false;
          }
        }

        std::vector<u32> words;
        words.reserve(payload_length * 2);
        if (inst.code == InstructionCode::ExtBlockWrite)
        {
          for (u32 i = 0; i < payload_length; i++)
          {
            words.push_back(instructions[index + 1 + i].first);
            words.push_back(instructions[index + 1 + i].second);
          }
          if (num_words & 1) // BlockWrite has even operands, but can have an odd word count.
            words.back() = 0;
        }
        else
        {
          // compare words, then write words
          for (u32 i = 0; i < payload_length; i++)
            words.push_back(instructions[index + 1 + i].first);
          for (u32 i = 0; i < payload_length; i++)
            words.push_back(instructions[index + 1 + i].second);
        }
        std::memcpy(&instructions[index + 1], words.data(), words.size() * sizeof(u32));
        index += 1 + payload_length;
      }
      break;

      case InstructionCode::InternalMaskedWrite:
      case InstructionCode::InternalMatchWrite16:
      case InstructionCode::InternalMatchWriteWithRestore16:
      case InstructionCode::InternalMatchWriteWithRestore8:
      {
        Error::SetStringFmt(error, "Reserved instruction code: {:08X} {:08X}", inst.first, inst.second);
        return false;
      }

      default:
        index += 1 + GamesharkHandlers::GetPayloadLength(inst);
        break;
    }
  }

  return true;
}

void Cheats::GamesharkCheatCode::MergeInstructions()
{
  // Merge runs of constant/match writes to nearby addresses into masked block writes, applied with vectors.
  static constexpr u32 MAX_MERGE_GAP = 64;
  static constexpr u32 MIN_MERGE_LINES = 4;

  const u32 count = static_cast<u32>(instructions.size());
  std::vector<bool> has_option(count);
  for (const auto& [option_index, bitpos_start, bit_count] : option_instruction_values)
    has_option[option_index] = true;

  // Returns the internal code that a line can merge into, or Nop.
  // This runs before the bus is initialized, so it can't depend on the RAM size. Merges can't cross a 1MB boundary,
  // since that's the granularity of the RAM sizes and DRAM_CTRL windows, so a block is always contiguous in RAM.
  static constexpr u32 MERGE_BOUNDARY = 0x100000;
  const auto get_merge_code = [this, &has_option](u32 index) -> std::tuple<InstructionCode, u32> {
    const Instruction& inst = instructions[index];
    const auto& [merge_code, merge_width] = GamesharkHandlers::GetMergeCode(inst.code);

    // Must be in RAM, and not cross a merge boundary.
    const u32 address = inst.address;
    if (merge_code == InstructionCode::Nop || has_option[index] || (address + merge_width) > Bus::RAM_MAX_SIZE ||
        (address / MERGE_BOUNDARY) != ((address + merge_width - 1) / MERGE_BOUNDARY))
    {
      return {InstructionCode::Nop, 0};
    }

    return {merge_code, merge_width};
  };

  std::vector<Instruction> merged;
  std::vector<u32> new_index(count);
  merged.reserve(count);

  bool after_conditional = false;
  bool any_merged = false;
  for (u32 index = 0; index < count;)
  {
    const Instruction& inst = instructions[index];

    // Conditionals skip the next instruction, so it can't be merged.
    const auto& [merge_code, merge_width] =
      after_conditional ? std::make_tuple(InstructionCode::Nop, 0u) : get_merge_code(index);
    if (merge_code != InstructionCode::Nop)
    {
      // Constant writes can overlap, since they're applied in order. Match writes can't, since a later
      // line could compare against an earlier write, and lanes must be aligned for the vector compare.
      const u32 start = inst.address;
      u32 end = start + merge_width;
      u32 run_end = index + 1;
      for (; run_end < count; run_end++)
      {
        const u32 next_address = instructions[run_end].address;
        const auto& [next_merge_code, next_width] = get_merge_code(run_end);
        if (next_merge_code != merge_code ||
            (merge_code == InstructionCode::InternalMaskedWrite ?
               (next_address < start) :
               (next_address < end || ((next_address - start) % merge_width) != 0)) ||
            next_address > (end + MAX_MERGE_GAP) ||
            (start / MERGE_BOUNDARY) != ((next_address + next_width - 1) / MERGE_BOUNDARY))
        {
          break;
        }

        end = std::max(end, next_address + next_width);
      }

      if ((run_end - index) >= MIN_MERGE_LINES)
      {
        // FB: data, mask. FC-FE: compare, write, mask.
        const u32 size = end - start;
        Instruction header;
        header.bits = 0;
        header.code = merge_code;
        header.address = start;
        header.value32 = size;
        merged.push_back(header);

        const size_t payload_start = merged.size();
        merged.resize(payload_start + GamesharkHandlers::GetBlockPayloadLength(header));
        u8* const data = reinterpret_cast<u8*>(&merged[payload_start]);
        u8* const mask = data + size * ((merge_code == InstructionCode::InternalMaskedWrite) ? 1 : 2);
        for (; index < run_end; index++)
        {
          const Instruction& line = instructions[index];
          const u32 offset = line.address - start;
          switch (line.code)
          {
            case InstructionCode::ConstantWrite8:
              data[offset] = line.value8;
              mask[offset] = 0xFF;
              break;

            case InstructionCode::ConstantWrite16:
              std::memcpy(&data[offset], &line.second, sizeof(u16));
              std::memset(&mask[offset], 0xFF, sizeof(u16));
              break;

            case InstructionCode::ExtConstantWrite32:
              std::memcpy(&data[offset], &line.second, sizeof(u32));
              std::memset(&mask[offset], 0xFF, sizeof(u32));
              break;

            case InstructionCode::ExtConstantWriteIfMatch16:
            case InstructionCode::ExtConstantWriteIfMatchWithRestore16:
            {
              const u16 compare_value = line.value32h;
              const u16 write_value = line.value16;
              std::memcpy(&data[offset], &compare_value, sizeof(u16));
              std::memcpy(&data[size + offset], &write_value, sizeof(u16));
              std::memset(&mask[offset], 0xFF, sizeof(u16));
            }
            break;

            case InstructionCode::ExtConstantWriteIfMatchWithRestore8:
              data[offset] = line.value16h;
              data[size + offset] = line.value8;
              mask[offset] = 0xFF;
              break;

              DefaultCaseIsUnreachable();
          }

          new_index[index] = static_cast<u32>(payload_start - 1);
        }

        after_conditional = false;
        any_merged = true;
        continue;
      }
    }

    // Copy through, including any payload.
    after_conditional = GamesharkHandlers::IsConditionalInstruction(inst.code);
    const u32 end_index = std::min(index + 1 + GamesharkHandlers::GetPayloadLength(inst), count);
    for (; index < end_index; index++)
    {
      new_index[index] = static_cast<u32>(merged.size());
      merged.push_back(instructions[index]);
    }
  }

  if (!any_merged)
    return;

  for (auto& [option_index, bitpos_start, bit_count] : option_instruction_values)
    option_index = new_index[option_index];
  instructions = std::move(merged);
}

template<typename T>
NEVER_INLINE static T DoMemoryRead(VirtualMemoryAddress address)
{
  using UnsignedType = typename std::make_unsigned_t<T>;
  static_assert(std::is_same_v<UnsignedType, u8> || std::is_same_v<UnsignedType, u16> ||
                std::is_same_v<UnsignedType, u32>);

  T result;
  if constexpr (std::is_same_v<UnsignedType, u8>)
    return CPU::SafeReadMemoryByte(address, &result) ? result : static_cast<T>(0);
  else if constexpr (std::is_same_v<UnsignedType, u16>)
    return CPU::SafeReadMemoryHalfWord(address, &result) ? result : static_cast<T>(0);
  else // if constexpr (std::is_same_v<UnsignedType, u32>)
    return CPU::SafeReadMemoryWord(address, &result) ? result : static_cast<T>(0);
}

template<typename T>
NEVER_INLINE static void DoMemoryWrite(PhysicalMemoryAddress address, T value)
{
  using UnsignedType = typename std::make_unsigned_t<T>;
  static_assert(std::is_same_v<UnsignedType, u8> || std::is_same_v<UnsignedType, u16> ||
                std::is_same_v<UnsignedType, u32>);

  if constexpr (std::is_same_v<UnsignedType, u8>)
    CPU::SafeWriteMemoryByte(address, value);
  else if constexpr (std::is_same_v<UnsignedType, u16>)
    CPU::SafeWriteMemoryHalfWord(address, value);
  else // if constexpr (std::is_same_v<UnsignedType, u32>)
    CPU::SafeWriteMemoryWord(address, value);
}

static u8* GetBlockRAMPointer(PhysicalMemoryAddress address, u32 size)
{
  // Must be entirely within mapped RAM, no mirror wraparound.
  if (address >= g_bus.ram_mapped_size || (address + size) > g_bus.ram_mapped_size ||
      ((address & g_bus.ram_mask) + size) > g_bus.ram_size) [[unlikely]]
  {
    return nullptr;
  }

  return &g_bus.unprotected_ram[address & g_bus.ram_mask];
}

// The icache is only read by the interpreter. Blocks only use the tags for timing, and only if enabled.
static bool IsICacheInUse()
{
  return (CPU::g_state.using_interpreter || g_settings.cpu_recompiler_icache);
}

template<bool icache = true>
static void InvalidateCodeRange(PhysicalMemoryAddress address, u32 size)
{
  if constexpr (icache)
    CPU::InvalidateICacheForRAM(address, size);

  const u32 last_page_index = Bus::GetRAMCodePageIndex(address + size - 1);
  for (u32 page_index = Bus::GetRAMCodePageIndex(address); page_index <= last_page_index; page_index++)
  {
    if (Bus::IsRAMCodePage(page_index))
      CPU::CodeCache::InvalidateBlocksWithPageIndex(page_index);
  }
}

template<bool icache>
static void DoMaskedWrite(PhysicalMemoryAddress address, u32 size, const u8* data, const u8* mask)
{
  u8* ram = GetBlockRAMPointer(address, size);
  if (!ram) [[unlikely]]
  {
    ERROR_LOG("Block write at 0x{:06X} of {} bytes is outside RAM", address, size);
    return;
  }

  // RAM is unprotected, so store unconditionally. With the icache, only the lines of bytes that changed are
  // invalidated. Without it, only code pages need invalidating, so accumulate the changes and invalidate once.
  GSVector4i changed_bits = GSVector4i::zero();
  u8 tail_changed_bits = 0;
  u32 offset = 0;
  for (; (offset + sizeof(GSVector4i)) <= size; offset += sizeof(GSVector4i))
  {
    const GSVector4i value = GSVector4i::load<false>(ram + offset);
    const GSVector4i diff = (value ^ GSVector4i::load<false>(data + offset)) & GSVector4i::load<false>(mask + offset);
    GSVector4i::store<false>(ram + offset, value ^ diff);

    if constexpr (icache)
    {
      const u32 changed_bytes = static_cast<u32>(diff.eq8(GSVector4i::zero()).mask()) ^ 0xFFFFu;
      if (changed_bytes != 0)
      {
        const u32 first = CountTrailingZeros(changed_bytes);
        InvalidateCodeRange(address + offset + first, (32 - CountLeadingZeros(changed_bytes)) - first);
      }
    }
    else
    {
      changed_bits |= diff;
    }
  }
  for (; offset < size; offset++)
  {
    const u8 diff = (ram[offset] ^ data[offset]) & mask[offset];
    ram[offset] ^= diff;
    if constexpr (icache)
    {
      if (diff != 0)
        InvalidateCodeRange(address + offset, 1);
    }
    else
    {
      tail_changed_bits |= diff;
    }
  }

  if constexpr (!icache)
  {
    if (tail_changed_bits != 0 || !changed_bits.eq(GSVector4i::zero()))
      InvalidateCodeRange<false>(address, size);
  }
}

template<u32 width, bool icache>
static void DoMatchWrite(PhysicalMemoryAddress address, u32 size, const u8* compare_data, const u8* write_data,
                         const u8* mask, Cheats::RollbackLog* rollback_list)
{
  static_assert(width == sizeof(u8) || width == sizeof(u16));
  static constexpr MemoryAccessSize access_size =
    (width == sizeof(u8)) ? MemoryAccessSize::Byte : MemoryAccessSize::HalfWord;
  using ValueType = std::conditional_t<width == sizeof(u8), u8, u16>;

  u8* ram = GetBlockRAMPointer(address, size);
  if (!ram) [[unlikely]]
  {
    ERROR_LOG("Block write at 0x{:06X} of {} bytes is outside RAM", address, size);
    return;
  }

  // Lanes that matched are logged with the value they replace, matching the per-line codes.
  const auto log_lane = [address, compare_data, rollback_list](u32 offset) {
    ValueType value;
    std::memcpy(&value, compare_data + offset, sizeof(value));
    rollback_list->emplace_back(access_size, address + offset, value);
  };

  // RAM is unprotected, so store unconditionally. Like the per-line codes, matched lanes invalidate the icache even
  // if they're unchanged, but lanes that didn't match must not, since the game could be relying on stale cached code.
  // Without the icache, only code pages need invalidating, so accumulate the changes and invalidate once.
  GSVector4i changed_bits = GSVector4i::zero();
  bool tail_changed = false;
  u32 offset = 0;
  for (; (offset + sizeof(GSVector4i)) <= size; offset += sizeof(GSVector4i))
  {
    const GSVector4i value = GSVector4i::load<false>(ram + offset);
    const GSVector4i compare_value = GSVector4i::load<false>(compare_data + offset);
    const GSVector4i matched = ((width == sizeof(u8)) ? value.eq8(compare_value) : value.eq16(compare_value)) &
                               GSVector4i::load<false>(mask + offset);
    const GSVector4i diff = (value ^ GSVector4i::load<false>(write_data + offset)) & matched;
    GSVector4i::store<false>(ram + offset, value ^ diff);

    if constexpr (!icache)
    {
      changed_bits |= diff;
      if (!rollback_list)
        continue;
    }

    const u32 matched_bits = static_cast<u32>(matched.mask());
    if (matched_bits == 0)
      continue;

    if (rollback_list)
    {
      for (u32 bits = matched_bits; bits != 0;)
      {
        const u32 lane = CountTrailingZeros(bits);
        log_lane(offset + lane);
        bits &= ~(((1u << width) - 1) << lane);
      }
    }

    if constexpr (icache)
    {
      const u32 first = CountTrailingZeros(matched_bits);
      const u32 lanes_address = address + offset + first;
      const u32 lanes_size = (32 - CountLeadingZeros(matched_bits)) - first;
      if (diff.eq(GSVector4i::zero()))
        CPU::InvalidateICacheForRAM(lanes_address, lanes_size);
      else
        InvalidateCodeRange(lanes_address, lanes_size);
    }
  }
  for (; offset < size; offset += width)
  {
    if (!mask[offset] || std::memcmp(ram + offset, compare_data + offset, width) != 0)
      continue;

    if (rollback_list)
      log_lane(offset);

    if (std::memcmp(ram + offset, write_data + offset, width) != 0)
    {
      std::memcpy(ram + offset, write_data + offset, width);
      if constexpr (icache)
        InvalidateCodeRange(address + offset, width);
      else
        tail_changed = true;
    }
    else if constexpr (icache)
    {
      CPU::InvalidateICacheForRAM(address + offset, width);
    }
  }

  if constexpr (!icache)
  {
    if (tail_changed || !changed_bits.eq(GSVector4i::zero()))
      InvalidateCodeRange<false>(address, size);
  }
}

static u32 GetControllerButtonBits()
{
  static constexpr std::array<u16, 16> button_mapping = {{
    0x0100, // Select
    0x0200, // L3
    0x0400, // R3
    0x0800, // Start
    0x1000, // Up
    0x2000, // Right
    0x4000, // Down
    0x8000, // Left
    0x0001, // L2
    0x0002, // R2
    0x0004, // L1
    0x0008, // R1
    0x0010, // Triangle
    0x0020, // Circle
    0x0040, // Cross
    0x0080, // Square
  }};

  u32 bits = 0;
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    Controller* controller = System::GetController(i);
    if (!controller)
      continue;

    bits |= controller->GetButtonStateBits();
  }

  u32 translated_bits = 0;
  for (u32 i = 0, bit = 1; i < static_cast<u32>(button_mapping.size()); i++, bit <<= 1)
  {
    if (bits & bit)
      translated_bits |= button_mapping[i];
  }

  return translated_bits;
}

static u32 GetControllerAnalogBits()
{
  u32 bits = 0;
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    Controller* controller = System::GetController(i);
    if (!controller)
      continue;

    const std::optional<u32> analog = controller->GetAnalogInputBytes();
    if (!analog.has_value())
      continue;

    // 0x010000: Right Thumb Up
    // 0x020000: Right Thumb Right
    // 0x040000: Right Thumb Down
    // 0x080000: Right Thumb Left
    // 0x100000: Left Thumb Up
    // 0x200000: Left Thumb Right
    // 0x400000: Left Thumb Down
    // 0x800000: Left Thumb Left
    const u8 l_ypos = Truncate8((analog.value() & 0xFF000000u) >> 24);
    const u8 l_xpos = Truncate8((analog.value() & 0x00FF0000u) >> 16);
    const u8 r_ypos = Truncate8((analog.value() & 0x0000FF00u) >> 8);
    const u8 r_xpos = Truncate8(analog.value() & 0x000000FFu);

    if (l_ypos < 0x50)
      bits |= 0x100000u;
    else if (l_ypos > 0xA0)
      bits |= 0x400000u;

    if (l_xpos < 0x50)
      bits |= 0x800000u;
    else if (l_xpos > 0xA0)
      bits |= 0x200000u;

    if (r_ypos < 0x50)
      bits |= 0x10000u;
    else if (r_ypos > 0xA0)
      bits |= 0x40000u;

    if (r_xpos < 0x50)
      bits |= 0x80000u;
    else if (r_xpos > 0xA0)
      bits |= 0x20000u;
  }

  return bits;
}

namespace Cheats::GamesharkHandlers {

static constexpr u64 SEPARATOR_VALUE = UINT64_C(0x000000000000FFFF); // 00000000 FFFF

// Each handler applies the instruction at index, and returns the index of the next instruction to execute.
// Returning the instruction count stops the code.
using ApplyHandler = size_t (*)(const InstructionList& instructions, size_t index, const Instruction& inst);

enum class ModifyOp : u8
{
  Write,
  Set,
  Clear,
  Add,
  Sub,
};

template<typename T>
static T GetValue(const Instruction& inst)
{
  if constexpr (std::is_same_v<T, u8>)
    return inst.value8;
  else if constexpr (std::is_same_v<T, u16>)
    return inst.value16;
  else
    return inst.value32;
}

// Upper half of the value, used as the compare value by the 8/16-bit write if match codes.
template<typename T>
static T GetUpperValue(const Instruction& inst)
{
  if constexpr (std::is_same_v<T, u8>)
    return inst.value16h;
  else
    return inst.value32h;
}

template<typename T, ModifyOp op>
static void DoModify(u32 address, T value)
{
  if constexpr (op == ModifyOp::Write)
    DoMemoryWrite<T>(address, value);
  else if constexpr (op == ModifyOp::Set)
    DoMemoryWrite<T>(address, static_cast<T>(DoMemoryRead<T>(address) | value));
  else if constexpr (op == ModifyOp::Clear)
    DoMemoryWrite<T>(address, static_cast<T>(DoMemoryRead<T>(address) & ~value));
  else if constexpr (op == ModifyOp::Add)
    DoMemoryWrite<T>(address, static_cast<T>(DoMemoryRead<T>(address) + value));
  else // if constexpr (op == ModifyOp::Sub)
    DoMemoryWrite<T>(address, static_cast<T>(DoMemoryRead<T>(address) - value));
}

template<typename T, ModifyOp op>
static void DoSlide(u32 address, u32 value, u32 count, u32 address_step, u32 value_step)
{
  for (u32 i = 0; i < count; i++)
  {
    DoModify<T, op>(address, static_cast<T>(value));
    address += address_step;
    value += value_step;
  }
}

template<typename T, typename Compare>
static bool CompareMemory(const Instruction& inst)
{
  return Compare()(DoMemoryRead<T>(inst.address), GetValue<T>(inst));
}

static bool EvaluateBitCompareButtons(const Instruction& inst)
{
  const u32 frame_compare_value = inst.address & 0xFFFFu;
  u32& frame_count = s_locals.registers[Truncate8(inst.value32.GetValue() >> 24)];
  const bool bit_comparison_type = ((inst.address & 0x100000u) >> 20);
  const u8 frame_comparison = Truncate8((inst.address & 0xF0000u) >> 16);
  const u32 check_value = (inst.value32 & 0xFFFFFFu);
  const u32 value = GetControllerButtonBits() | GetControllerAnalogBits();

  if ((!bit_comparison_type && check_value == (value & check_value)) || // Check Bits are set
      (bit_comparison_type && check_value != (value & check_value)))    // Check Bits are clear
  {
    if (frame_comparison != 0x0) // Only count frames when comparing them
      frame_count++;

    switch (frame_comparison)
    {
      case 0x0: // No comparison on frame count, just do it
        return true;
      case 0x1: // Check if frame_compare_value == current count
        return (frame_count == frame_compare_value);
      case 0x2: // Check if current count < frame_compare_value
        return (frame_count < frame_compare_value);
      case 0x3: // Check if current count > frame_compare_value
        return (frame_count > frame_compare_value);
      case 0x4: // Check if frame_compare_value != current count
        return (frame_count != frame_compare_value);
      default:
        return false;
    }
  }

  if (frame_comparison != 0x0)
    frame_count = 0;

  return false;
}

// Conditions that can be used inside ExtMultiConditionals (F6).
static std::optional<bool> EvaluateMultiCondition(const Instruction& inst)
{
  switch (inst.code)
  {
    case InstructionCode::CompareEqual16: // D0
      return CompareMemory<u16, std::equal_to<>>(inst);
    case InstructionCode::CompareNotEqual16: // D1
      return CompareMemory<u16, std::not_equal_to<>>(inst);
    case InstructionCode::CompareLess16: // D2
      return CompareMemory<u16, std::less<>>(inst);
    case InstructionCode::CompareGreater16: // D3
      return CompareMemory<u16, std::greater<>>(inst);
    case InstructionCode::CompareEqual8: // E0
      return CompareMemory<u8, std::equal_to<>>(inst);
    case InstructionCode::CompareNotEqual8: // E1
      return CompareMemory<u8, std::not_equal_to<>>(inst);
    case InstructionCode::CompareLess8: // E2
      return CompareMemory<u8, std::less<>>(inst);
    case InstructionCode::CompareGreater8: // E3
      return CompareMemory<u8, std::greater<>>(inst);
    case InstructionCode::ExtCompareEqual32: // A0
      return CompareMemory<u32, std::equal_to<>>(inst);
    case InstructionCode::ExtCompareNotEqual32: // A1
      return CompareMemory<u32, std::not_equal_to<>>(inst);
    case InstructionCode::ExtCompareLess32: // A2
      return CompareMemory<u32, std::less<>>(inst);
    case InstructionCode::ExtCompareGreater32: // A3
      return CompareMemory<u32, std::greater<>>(inst);
    case InstructionCode::ExtCompareBitsSet8: // E4
      return (inst.value8 == (DoMemoryRead<u8>(inst.address) & inst.value8));
    case InstructionCode::ExtCompareBitsClear8: // E5
      return ((DoMemoryRead<u8>(inst.address) & inst.value8) == 0);
    case InstructionCode::ExtBitCompareButtons: // D7
      return EvaluateBitCompareButtons(inst);
    default:
      return std::nullopt;
  }
}

// Line conditionals skip the next non-conditional instruction when false.
static size_t GetNextNonConditionalInstruction(const InstructionList& instructions, size_t index)
{
  const size_t count = instructions.size();
  for (; index < count; index++)
  {
    if (!IsConditionalInstruction(instructions[index].code))
    {
      // we've found the first non conditional instruction in the chain, so skip over the instruction following it
      return index + 1 + GetPayloadLength(instructions[index]);
    }
  }

  return index;
}

// Block conditionals skip to after the next separator (00000000 FFFF) when false, or the end.
static size_t SkipToSeparator(const InstructionList& instructions, size_t index)
{
  const size_t count = instructions.size();
  while (index < count)
  {
    // we don't want to execute the separator instruction
    const Instruction& skipped = instructions[index++];
    if (skipped.bits == SEPARATOR_VALUE)
      break;

    // don't treat multi-line instruction data as instructions
    index += GetPayloadLength(skipped);
  }

  return index;
}

static size_t ApplyUnhandled(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  ERROR_LOG("Unhandled instruction code 0x{:02X} ({:08X} {:08X})", static_cast<u8>(inst.code.GetValue()), inst.first,
            inst.second);
  return index + 1;
}

static size_t ApplyNop(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  return index + 1;
}

template<typename T, ModifyOp op>
static size_t ApplyModify(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  DoModify<T, op>(inst.address, GetValue<T>(inst));
  return index + 1;
}

template<typename T>
static size_t ApplyScratchpadWrite(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  DoMemoryWrite<T>(CPU::SCRATCHPAD_ADDR | (inst.address & CPU::SCRATCHPAD_OFFSET_MASK), GetValue<T>(inst));
  return index + 1;
}

template<typename T, typename Compare>
static size_t ApplyLineConditional(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  return CompareMemory<T, Compare>(inst) ? (index + 1) : GetNextNonConditionalInstruction(instructions, index);
}

static size_t ApplyCompareButtons(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  return (inst.value16 == GetControllerButtonBits()) ? (index + 1) :
                                                       GetNextNonConditionalInstruction(instructions, index);
}

template<typename T, typename Compare>
static size_t ApplyBlockConditional(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  return CompareMemory<T, Compare>(inst) ? (index + 1) : SkipToSeparator(instructions, index + 1);
}

template<typename Compare>
static size_t ApplySkipIfButtons(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  return Compare()(GetControllerButtonBits(), inst.value16) ? (index + 1) : SkipToSeparator(instructions, index + 1);
}

static size_t ApplyBitCompareButtons(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  return EvaluateBitCompareButtons(inst) ? (index + 1) : SkipToSeparator(instructions, index + 1);
}

static size_t ApplyMultiConditionals(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const size_t count = instructions.size();
  index++;

  // Ensure any else if or else that are hit outside the if context are skipped
  bool activate_codes = false;
  if ((inst.value32 & 0xFFFFFF00u) == 0x1F000000)
  {
    for (;;)
    {
      const u8 totalConds = instructions[index - 1].value8;
      const u8 conditionType = Truncate8(instructions[index - 1].address & 0x000000FFu);
      if ((conditionType != 0x00 && conditionType != 0x01) || totalConds == 0)
      {
        ERROR_LOG("Incomplete multi conditional instruction");
        return count;
      }

      // 00 = AND, 01 = OR. All conditions are evaluated, since D7 updates its frame counter.
      const bool is_or = (conditionType == 0x01);
      bool conditions_check = !is_or;
      for (int i = 1; totalConds >= i && index < count; index++, i++)
      {
        const std::optional<bool> result = EvaluateMultiCondition(instructions[index]);
        if (!result.has_value())
        {
          ERROR_LOG("Incorrect conditional instruction (see cheat-format.md in chtdb for supported instructions)");
          return count;
        }

        conditions_check = is_or ? (conditions_check || result.value()) : (conditions_check && result.value());
      }

      if (conditions_check)
      {
        activate_codes = true;
        break;
      }

      // parse through to 00000000 FFFF and peek if next line is a F6 type associated with a ELSE
      activate_codes = false;

      // skip to the next separator (00000000 FFFF), or end
      constexpr u64 else_value = UINT64_C(0x00000000E15E0000);
      constexpr u64 elseif_value = UINT64_C(0x00000000E15E1F00);
      while (index < count)
      {
        const Instruction& skipped = instructions[index++];
        const u64 bits = skipped.bits;
        index += GetPayloadLength(skipped);
        if (bits == SEPARATOR_VALUE)
        {
          // Continue after the separator, unless an else-if or else follows, which is consumed.
          activate_codes = true;
          if (index < count && instructions[index].code == InstructionCode::ExtMultiConditionals)
          {
            const u64 bits_ahead = instructions[index].bits;
            if ((bits_ahead & 0xFFFFFF00u) == elseif_value)
            {
              index++;
              activate_codes = false;
            }
            else if ((bits_ahead & 0xFFFF0000u) == else_value)
            {
              index++;
            }
          }

          break;
        }

        // Only F6 lines are else-if/else, a write could have the same value.
        if (skipped.code == InstructionCode::ExtMultiConditionals && (bits & 0xFFFFFF00u) == elseif_value)
          break;

        if (skipped.code == InstructionCode::ExtMultiConditionals && (bits & 0xFFFFFFFFu) == else_value)
        {
          activate_codes = true;
          break;
        }
      }

      // Nothing left to evaluate.
      if (activate_codes || index >= count)
        break;
    }
  }

  return activate_codes ? index : SkipToSeparator(instructions, index);
}

static size_t ApplyCheatRegisters(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u32 poke_value = inst.value32;
  const u8 reg1_index = Truncate8(inst.address.GetValue());
  const u8 reg2_index = Truncate8(inst.address.GetValue() >> 8);
  u32& reg1 = s_locals.registers[reg1_index];
  const u32 reg2 = s_locals.registers[reg2_index];
  u32& reg3 = s_locals.registers[Truncate8(inst.value32.GetValue())];
  const u8 sub_type = Truncate8(inst.address >> 16);
  const u16 cht_offset = inst.value32h;

  switch (sub_type)
  {
    case 0x00: // Write the u8 from Reg1 to address
      DoMemoryWrite<u8>(inst.value32, Truncate8(reg1));
      break;
    case 0x01: // Read the u8 from address to Reg1
      reg1 = DoMemoryRead<u8>(inst.value32);
      break;
    case 0x02: // Write the u8 from address field to the address stored in Reg1
      DoMemoryWrite<u8>(reg1, Truncate8(poke_value));
      break;
    case 0x03: // Write the u8 from Reg2 + poke_value to Reg1
      reg1 = Truncate8(reg2 + poke_value);
      break;
    case 0x04: // Write the u8 from Reg2 + poke_value to the address stored in Reg1
      DoMemoryWrite<u8>(reg1, Truncate8(reg2) + Truncate8(poke_value));
      break;
    case 0x05: // Write the u8 poke value to Reg1
      reg1 = Truncate8(poke_value);
      break;
    case 0x06: // Read the u8 value from the address (Reg2 + poke_value) to Reg1
      reg1 = DoMemoryRead<u8>(reg2 + poke_value);
      break;
    case 0x07: // Write the u8 poke_value to a specific index of a single array in a series of consecutive arrays
      // This cheat type requires a separate cheat to set up 4 consecutive cht_arrays before this will work
      // Reg1 = the base address of the first element of the first array
      // Reg1+1 = the array size (basically the address diff between the start of each array)
      // Reg1+2 = the index of which array in the series to poke (this must be greater than 0)
      // Reg1+3 must == 0xD0D0 to ensure it only pokes when the above registers have been set (safety valve)
      // cht_offset = the index of the individual array to change (so must be 0 to Reg1+1)
      if ((reg1_index <= (std::size(s_locals.registers) - 4)) && s_locals.registers[reg1_index + 3] == 0xD0D0 &&
          s_locals.registers[reg1_index + 2] > 0 && s_locals.registers[reg1_index + 1] >= cht_offset)
      {
        DoMemoryWrite<u8>((reg1 - s_locals.registers[reg1_index + 1]) +
                            (s_locals.registers[reg1_index + 1] * s_locals.registers[reg1_index + 2]) + cht_offset,
                          Truncate8(poke_value));
      }
      break;

    case 0x40: // Write the u16 from Reg1 to address
      DoMemoryWrite<u16>(inst.value32, Truncate16(reg1));
      break;
    case 0x41: // Read the u16 from address to Reg1
      reg1 = DoMemoryRead<u16>(inst.value32);
      break;
    case 0x42: // Write the u16 from address field to the address stored in Reg1
      DoMemoryWrite<u16>(reg1, Truncate16(poke_value));
      break;
    case 0x43: // Write the u16 from Reg2 + poke_value to Reg1
      reg1 = Truncate16(reg2 + poke_value);
      break;
    case 0x44: // Write the u16 from Reg2 + poke_value to the address stored in Reg1
      DoMemoryWrite<u16>(reg1, Truncate16(reg2) + Truncate16(poke_value));
      break;
    case 0x45: // Write the u16 poke value to Reg1
      reg1 = Truncate16(poke_value);
      break;
    case 0x46: // Read the u16 value from the address (Reg2 + poke_value) to Reg1
      reg1 = DoMemoryRead<u16>(reg2 + poke_value);
      break;
    case 0x47: // Write the u16 poke_value to a specific index of a single array in a series of consecutive arrays
      // This cheat type requires a separate cheat to set up 4 consecutive cht_arrays before this will work
      // Reg1 = the base address of the first element of the first array
      // Reg1+1 = the array size (basically the address diff between the start of each array)
      // Reg1+2 = the index of which array in the series to poke (this must be greater than 0)
      // Reg1+3 must == 0xD0D0 to ensure it only pokes when the above registers have been set (safety valve)
      // cht_offset = the index of the individual array to change (so must be 0 to Reg1+1)
      if ((reg1_index <= (std::size(s_locals.registers) - 4)) && s_locals.registers[reg1_index + 3] == 0xD0D0 &&
          s_locals.registers[reg1_index + 2] > 0 && s_locals.registers[reg1_index + 1] >= cht_offset)
      {
        DoMemoryWrite<u16>((reg1 - s_locals.registers[reg1_index + 1]) +
                             (s_locals.registers[reg1_index + 1] * s_locals.registers[reg1_index + 2]) + cht_offset,
                           Truncate16(poke_value));
      }
      break;

    case 0x80: // Write the u32 from Reg1 to address
      DoMemoryWrite<u32>(inst.value32, reg1);
      break;
    case 0x81: // Read the u32 from address to Reg1
      reg1 = DoMemoryRead<u32>(inst.value32);
      break;
    case 0x82: // Write the u32 from address field to the address stored in Reg1
      DoMemoryWrite<u32>(reg1, poke_value);
      break;
    case 0x83: // Write the u32 from Reg2 + poke_value to Reg1
      reg1 = reg2 + poke_value;
      break;
    case 0x84: // Write the u32 from Reg2 + poke_value to the address stored in Reg1
      DoMemoryWrite<u32>(reg1, reg2 + poke_value);
      break;
    case 0x85: // Write the u32 poke value to Reg1
      reg1 = poke_value;
      break;
    case 0x86: // Read the u32 value from the address (Reg2 + poke_value) to Reg1
      reg1 = DoMemoryRead<u32>(reg2 + poke_value);
      break;
      // Do not use 0x87 as it's not possible to duplicate 0x07, 0x47 for a 32 bit write as not enough characters

    case 0xC0: // Reg3 = Reg2 + Reg1
      reg3 = reg2 + reg1;
      break;
    case 0xC1: // Reg3 = Reg2 - Reg1
      reg3 = reg2 - reg1;
      break;
    case 0xC2: // Reg3 = Reg2 * Reg1
      reg3 = reg2 * reg1;
      break;
    case 0xC3: // Reg3 = Reg2 / Reg1 with DIV0 handling
      if (reg1 == 0)
        reg3 = 0;
      else
        reg3 = reg2 / reg1;
      break;
    case 0xC4: // Reg3 = Reg2 % Reg1 (with DIV0 handling)
      if (reg1 == 0)
        reg3 = reg2;
      else
        reg3 = reg2 % reg1;
      break;
    case 0xC5: // Reg3 = Reg2 & Reg1
      reg3 = reg2 & reg1;
      break;
    case 0xC6: // Reg3 = Reg2 | Reg1
      reg3 = reg2 | reg1;
      break;
    case 0xC7: // Reg3 = Reg2 ^ Reg1
      reg3 = reg2 ^ reg1;
      break;
    case 0xC8: // Reg3 = ~Reg1
      reg3 = ~reg1;
      break;
    case 0xC9: // Reg3 = Reg1 << X, zero if X >= 32
      reg3 = (reg2_index < 32) ? (reg1 << reg2_index) : 0;
      break;
    case 0xCA: // Reg3 = Reg1 >> X, zero if X >= 32
      reg3 = (reg2_index < 32) ? (reg1 >> reg2_index) : 0;
      break;
    case 0xD0: // Reg1 = Reg2 & poke_value
      reg1 = reg2 & poke_value;
      break;
    case 0xD1: // Reg1 = Reg2 | poke_value
      reg1 = reg2 | poke_value;
      break;
    case 0xD2: // Reg1 = Reg2 ^ poke_value
      reg1 = reg2 ^ poke_value;
      break;
      // Lots of options exist for expanding into this space
    default:
      break;
  }
  return index + 1;
}

// 52 sub-types are WWSSOOOO: width (u8/u16/u32), operands, then comparison. See cheat-format.md in chtdb.
template<typename T>
static bool CompareCheatRegisters(u8 operands, u8 comparison, u32 reg1, u32 reg2, const Instruction& inst)
{
  // Comparisons 6-B of the memory operands compare against the value, like operands 1. Range comparisons take their
  // upper bound from the upper half of the value, so they need a value to compare against, and don't exist at 32
  // bits.
  const bool compare_value = (operands == 1 || (operands == 2 && comparison >= 0x6));
  if (comparison > 0xB || ((comparison == 0x8 || comparison == 0x9) && (!compare_value || std::is_same_v<T, u32>)))
    return false;

  T a, b;
  switch (operands)
  {
    case 0: // Reg2 vs Reg1
      a = static_cast<T>(reg2);
      b = static_cast<T>(reg1);
      break;
    case 1: // Reg1 vs value
      a = static_cast<T>(reg1);
      b = GetValue<T>(inst);
      break;
    case 2: // (Reg2) vs (Reg1), or (Reg1) vs value
      a = DoMemoryRead<T>(compare_value ? reg1 : reg2);
      b = compare_value ? GetValue<T>(inst) : DoMemoryRead<T>(reg1);
      break;
    default: // Reg1 vs (address)
      a = static_cast<T>(reg1);
      b = DoMemoryRead<T>(inst.value32);
      break;
  }

  const T upper = static_cast<T>(inst.value32h.GetValue());
  switch (comparison)
  {
    case 0x0:
      return (a == b);
    case 0x1:
      return (a != b);
    case 0x2:
      return (a > b);
    case 0x3:
      return (a >= b);
    case 0x4:
      return (a < b);
    case 0x5:
      return (a <= b);
    case 0x6:
      return ((a & b) == b);
    case 0x7:
      return ((a & b) != b);
    case 0x8:
      return (a > b && a < upper);
    case 0x9:
      return (a >= b && a <= upper);
    case 0xA:
      return ((a & b) == a);
    default:
      return ((a & b) != a);
  }
}

static size_t ApplyCheatRegistersCompare(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u32 reg1 = s_locals.registers[Truncate8(inst.address.GetValue())];
  const u32 reg2 = s_locals.registers[Truncate8(inst.address.GetValue() >> 8)];
  const u8 sub_type = Truncate8(inst.address.GetValue() >> 16);
  const u8 operands = (sub_type >> 4) & 0x3;
  const u8 comparison = sub_type & 0xF;

  bool activate_codes;
  switch (sub_type >> 6)
  {
    case 0:
      activate_codes = CompareCheatRegisters<u8>(operands, comparison, reg1, reg2, inst);
      break;
    case 1:
      activate_codes = CompareCheatRegisters<u16>(operands, comparison, reg1, reg2, inst);
      break;
    case 2:
      activate_codes = CompareCheatRegisters<u32>(operands, comparison, reg1, reg2, inst);
      break;
    default:
      activate_codes = false;
      break;
  }

  return activate_codes ? (index + 1) : SkipToSeparator(instructions, index + 1);
}

template<typename T>
static size_t ApplyWriteIfMatch(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  if (DoMemoryRead<T>(inst.address) == GetUpperValue<T>(inst))
  {
    DoMemoryWrite<T>(inst.address, GetValue<T>(inst));
    CPU::InvalidateICacheForRAM(inst.address, sizeof(T));
  }

  return index + 1;
}

template<typename T>
static void RestoreWriteIfMatch(const Instruction& inst, RollbackLog* rollback_list)
{
  const T compare_value = GetUpperValue<T>(inst);
  const T new_value = GetValue<T>(inst);
  if (DoMemoryRead<T>(inst.address) == new_value)
  {
    if (rollback_list)
    {
      rollback_list->emplace_back(std::is_same_v<T, u8> ? MemoryAccessSize::Byte : MemoryAccessSize::HalfWord,
                                  inst.address, new_value);
    }

    DoMemoryWrite<T>(inst.address, compare_value);
    CPU::InvalidateICacheForRAM(inst.address, sizeof(T));
  }
}

static size_t ApplyForceRange8(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u8 value = DoMemoryRead<u8>(inst.address);
  const u8 min = inst.value8;
  const u8 max = inst.value16h;
  const u8 overmin = Truncate8(inst.value32h.GetValue());
  const u8 overmax = Truncate8(inst.value32h.GetValue() >> 8);
  if (value < min)
    DoMemoryWrite<u8>(inst.address, overmin);
  else if (value > max)
    DoMemoryWrite<u8>(inst.address, overmax);
  return index + 1;
}

static size_t ApplyForceRangeLimits16(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u16 value = DoMemoryRead<u16>(inst.address);
  const u16 min = inst.value16;
  const u16 max = inst.value32h;
  if (value < min)
    DoMemoryWrite<u16>(inst.address, min);
  else if (value > max)
    DoMemoryWrite<u16>(inst.address, max);
  return index + 1;
}

static size_t ApplyForceRangeRollRound16(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u16 value = DoMemoryRead<u16>(inst.address);
  const u16 min = inst.value16;
  const u16 max = inst.value32h;
  if (value < min)
    DoMemoryWrite<u16>(inst.address, max);
  else if (value > max)
    DoMemoryWrite<u16>(inst.address, min);
  return index + 1;
}

static size_t ApplyForceRange16(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  if ((index + 1) >= instructions.size()) [[unlikely]]
  {
    ERROR_LOG("Incomplete ExtConstantForceRange16 instruction");
    return instructions.size();
  }

  const u16 min = inst.value16;
  const u16 max = inst.value32h;
  const u16 value = DoMemoryRead<u16>(inst.address);
  const Instruction& inst2 = instructions[index + 1];
  const u16 overmin = inst2.value16;
  const u16 overmax = inst2.value32h;
  if (value < min)
    DoMemoryWrite<u16>(inst.address, overmin);
  else if (value > max)
    DoMemoryWrite<u16>(inst.address, overmax);
  return index + 2;
}

static size_t ApplyConstantSwap16(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u16 value1 = inst.value16;
  const u16 value2 = inst.value32h;
  const u16 value = DoMemoryRead<u16>(inst.address);
  if (value == value1)
    DoMemoryWrite<u16>(inst.address, value2);
  else if (value == value2)
    DoMemoryWrite<u16>(inst.address, value1);
  return index + 1;
}

static size_t ApplyFindAndReplace(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  static constexpr u32 PATTERN_SIZE = 16;

  if ((index + 4) >= instructions.size()) [[unlikely]]
  {
    ERROR_LOG("Incomplete ExtFindAndReplace instruction");
    return instructions.size();
  }

  const u32 offset = static_cast<u32>(inst.value16) << 1;
  const u8 wildcard = Truncate8(inst.value32h.GetValue());
  const u32 minaddress = inst.address - std::min<u32>(inst.address, offset); // clamped to 0
  const u32 maxaddress = inst.address + offset;

  // The search bytes are packed MSB first into the two lines after the instruction, then the replacement bytes.
  std::array<u8, PATTERN_SIZE> search, replace;
  const auto get_pattern_byte = [&instructions](size_t line_index, u32 i) {
    const Instruction& line = instructions[line_index + (i / 8)];
    return Truncate8(((i & 4) ? line.second : line.first) >> (24 - (i & 3) * 8));
  };
  for (u32 i = 0; i < PATTERN_SIZE; i++)
  {
    search[i] = get_pattern_byte(index + 1, i);
    replace[i] = get_pattern_byte(index + 3, i);
  }

  for (u32 address = minaddress; address <= maxaddress; address += 2)
  {
    u32 i = 0;
    while (i < PATTERN_SIZE && (search[i] == wildcard || DoMemoryRead<u8>(address + i) == search[i]))
      i++;
    if (i != PATTERN_SIZE)
      continue;

    for (i = 0; i < PATTERN_SIZE; i++)
    {
      if (replace[i] != wildcard)
        DoMemoryWrite<u8>(address + i, replace[i]);
    }

    // Continue after the replaced bytes, the loop adds the other 2.
    address += PATTERN_SIZE - 2;
  }

  return index + 5;
}

static size_t ApplyBlockWrite(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u32 payload_length = GetBlockPayloadLength(inst);
  if (payload_length > (instructions.size() - index - 1)) [[unlikely]]
  {
    ERROR_LOG("Incomplete ExtBlockWrite instruction");
    return instructions.size();
  }

  const u32 size = inst.value32 * sizeof(u32);
  const u8* data = reinterpret_cast<const u8*>(&instructions[index + 1]);
  if (u8* ram = GetBlockRAMPointer(inst.address, size)) [[likely]]
  {
    if (std::memcmp(ram, data, size) != 0)
    {
      std::memcpy(ram, data, size);
      InvalidateCodeRange(inst.address, size);
    }
  }
  else
  {
    ERROR_LOG("Block write at 0x{:06X} of {} bytes is outside RAM", inst.address.GetValue(), size);
  }

  return index + 1 + payload_length;
}

static size_t ApplyBlockWriteIfMatch(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u32 payload_length = GetBlockPayloadLength(inst);
  if (payload_length > (instructions.size() - index - 1)) [[unlikely]]
  {
    ERROR_LOG("Incomplete ExtBlockWriteIfMatch instruction");
    return instructions.size();
  }

  const u32 size = inst.value32 * sizeof(u32);
  const u8* compare_data = reinterpret_cast<const u8*>(&instructions[index + 1]);
  const u8* write_data = compare_data + size;
  if (u8* ram = GetBlockRAMPointer(inst.address, size)) [[likely]]
  {
    if (std::memcmp(ram, compare_data, size) == 0)
    {
      std::memcpy(ram, write_data, size);
      InvalidateCodeRange(inst.address, size);
    }
  }
  else
  {
    ERROR_LOG("Block write at 0x{:06X} of {} bytes is outside RAM", inst.address.GetValue(), size);
  }

  return index + 1 + payload_length;
}

static size_t ApplyMaskedWrite(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u32 size = inst.value32;
  const u8* data = reinterpret_cast<const u8*>(&instructions[index + 1]);
  (IsICacheInUse() ? DoMaskedWrite<true> : DoMaskedWrite<false>)(inst.address, size, data, data + size);
  return index + 1 + GetBlockPayloadLength(inst);
}

template<u32 width>
static size_t ApplyMatchWrite(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  const u32 size = inst.value32;
  const u8* compare_data = reinterpret_cast<const u8*>(&instructions[index + 1]);
  (IsICacheInUse() ? DoMatchWrite<width, true> : DoMatchWrite<width, false>)(inst.address, size, compare_data,
                                                                             compare_data + size,
                                                                             compare_data + size * 2, nullptr);
  return index + 1 + GetBlockPayloadLength(inst);
}

static size_t ApplyDelayActivation(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  // A value of around 4000 or 5000 will usually give you a good 20-30 second delay before codes are activated.
  // Frame number * 0.3 -> (20 * 60) * 10 / 3 => 4000
  const u32 comp_value = (System::GetFrameNumber() * 10) / 3;
  return (comp_value < inst.value16) ? instructions.size() : (index + 1);
}

static size_t ApplySlide(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  if ((index + 1) >= instructions.size()) [[unlikely]]
  {
    ERROR_LOG("Incomplete Slide instruction");
    return instructions.size();
  }

  const u32 slide_count = (inst.first >> 8) & 0xFFu;
  const u32 address_increment = inst.first & 0xFFu;
  const u16 value_increment = inst.value16;
  const Instruction& inst2 = instructions[index + 1];
  switch (inst2.code)
  {
    case InstructionCode::ConstantWrite8:
      DoSlide<u8, ModifyOp::Write>(inst2.address, inst2.value32, slide_count, address_increment, value_increment);
      break;
    case InstructionCode::ConstantWrite16:
      DoSlide<u16, ModifyOp::Write>(inst2.address, inst2.value32, slide_count, address_increment, value_increment);
      break;
    case InstructionCode::ExtConstantWrite32:
      DoSlide<u32, ModifyOp::Write>(inst2.address, inst2.value32, slide_count, address_increment, value_increment);
      break;
    default:
      ERROR_LOG("Invalid command in second slide parameter 0x{:02X}", static_cast<unsigned>(inst2.code.GetValue()));
      break;
  }

  return index + 2;
}

static size_t ApplyImprovedSlide(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  if ((index + 1) >= instructions.size()) [[unlikely]]
  {
    ERROR_LOG("Incomplete ExtImprovedSlide instruction");
    return instructions.size();
  }

  const u32 slide_count = inst.first & 0xFFFFu;
  const u32 address_change = inst.value32h;
  const u32 value_change = inst.value16;
  const bool address_change_negative = (inst.first >> 20) & 0x1u;
  const bool value_change_negative = (inst.first >> 16) & 0x1u;
  const u32 address_step = address_change_negative ? (0u - address_change) : address_change;
  const u32 value_step = value_change_negative ? (0u - value_change) : value_change;
  const Instruction& inst2 = instructions[index + 1];
  const u32 address = inst2.address;
  const u32 value = inst2.value32;
  switch (inst2.code)
  {
    case InstructionCode::ConstantWrite8:
      DoSlide<u8, ModifyOp::Write>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ConstantWrite16:
      DoSlide<u16, ModifyOp::Write>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantWrite32:
      DoSlide<u32, ModifyOp::Write>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantBitClear8:
      DoSlide<u8, ModifyOp::Clear>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantBitSet8:
      DoSlide<u8, ModifyOp::Set>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantBitClear16:
      DoSlide<u16, ModifyOp::Clear>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantBitSet16:
      DoSlide<u16, ModifyOp::Set>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantBitClear32:
      DoSlide<u32, ModifyOp::Clear>(address, value, slide_count, address_step, value_step);
      break;
    case InstructionCode::ExtConstantBitSet32:
      DoSlide<u32, ModifyOp::Set>(address, value, slide_count, address_step, value_step);
      break;
    default:
      ERROR_LOG("Invalid command in second slide parameter 0x{:02X}", static_cast<unsigned>(inst2.code.GetValue()));
      break;
  }

  return index + 2;
}

static size_t ApplyMemoryCopy(const InstructionList& instructions, size_t index, const Instruction& inst)
{
  if ((index + 1) >= instructions.size())
  {
    ERROR_LOG("Incomplete MemoryCopy instruction");
    return instructions.size();
  }

  const Instruction& inst2 = instructions[index + 1];
  const u32 byte_count = inst.value16;
  u32 src_address = inst.address;
  u32 dst_address = inst2.address;

  for (u32 i = 0; i < byte_count; i++)
  {
    u8 value = DoMemoryRead<u8>(src_address);
    DoMemoryWrite<u8>(dst_address, value);
    src_address++;
    dst_address++;
  }

  return index + 2;
}

static constexpr std::array<ApplyHandler, 256> s_apply_handlers = []() {
  std::array<ApplyHandler, 256> handlers = {};
  handlers.fill(&ApplyUnhandled);

  const auto set = [&handlers](InstructionCode code, ApplyHandler handler) {
    handlers[static_cast<u8>(code)] = handler;
  };

  using enum InstructionCode;
  set(Nop, &ApplyNop);
  set(ConstantWrite8, &ApplyModify<u8, ModifyOp::Write>);
  set(ConstantWrite16, &ApplyModify<u16, ModifyOp::Write>);
  set(ExtConstantWrite32, &ApplyModify<u32, ModifyOp::Write>);
  set(ExtConstantBitSet8, &ApplyModify<u8, ModifyOp::Set>);
  set(ExtConstantBitSet16, &ApplyModify<u16, ModifyOp::Set>);
  set(ExtConstantBitSet32, &ApplyModify<u32, ModifyOp::Set>);
  set(ExtConstantBitClear8, &ApplyModify<u8, ModifyOp::Clear>);
  set(ExtConstantBitClear16, &ApplyModify<u16, ModifyOp::Clear>);
  set(ExtConstantBitClear32, &ApplyModify<u32, ModifyOp::Clear>);
  set(Increment8, &ApplyModify<u8, ModifyOp::Add>);
  set(Increment16, &ApplyModify<u16, ModifyOp::Add>);
  set(ExtIncrement32, &ApplyModify<u32, ModifyOp::Add>);
  set(Decrement8, &ApplyModify<u8, ModifyOp::Sub>);
  set(Decrement16, &ApplyModify<u16, ModifyOp::Sub>);
  set(ExtDecrement32, &ApplyModify<u32, ModifyOp::Sub>);
  set(ScratchpadWrite16, &ApplyScratchpadWrite<u16>);
  set(ExtScratchpadWrite32, &ApplyScratchpadWrite<u32>);

  set(CompareEqual16, &ApplyLineConditional<u16, std::equal_to<>>);
  set(CompareNotEqual16, &ApplyLineConditional<u16, std::not_equal_to<>>);
  set(CompareLess16, &ApplyLineConditional<u16, std::less<>>);
  set(CompareGreater16, &ApplyLineConditional<u16, std::greater<>>);
  set(CompareEqual8, &ApplyLineConditional<u8, std::equal_to<>>);
  set(CompareNotEqual8, &ApplyLineConditional<u8, std::not_equal_to<>>);
  set(CompareLess8, &ApplyLineConditional<u8, std::less<>>);
  set(CompareGreater8, &ApplyLineConditional<u8, std::greater<>>);
  set(ExtCompareEqual32, &ApplyLineConditional<u32, std::equal_to<>>);
  set(ExtCompareNotEqual32, &ApplyLineConditional<u32, std::not_equal_to<>>);
  set(ExtCompareLess32, &ApplyLineConditional<u32, std::less<>>);
  set(ExtCompareGreater32, &ApplyLineConditional<u32, std::greater<>>);
  set(CompareButtons, &ApplyCompareButtons);

  set(SkipIfNotEqual16, &ApplyBlockConditional<u16, std::equal_to<>>);
  set(ExtSkipIfNotEqual32, &ApplyBlockConditional<u32, std::equal_to<>>);
  set(ExtSkipIfNotLess8, &ApplyBlockConditional<u8, std::less<>>);
  set(ExtSkipIfNotGreater8, &ApplyBlockConditional<u8, std::greater<>>);
  set(ExtSkipIfNotLess16, &ApplyBlockConditional<u16, std::less<>>);
  set(ExtSkipIfNotGreater16, &ApplyBlockConditional<u16, std::greater<>>);
  set(SkipIfButtonsNotEqual, &ApplySkipIfButtons<std::equal_to<>>);
  set(SkipIfButtonsEqual, &ApplySkipIfButtons<std::not_equal_to<>>);
  set(ExtBitCompareButtons, &ApplyBitCompareButtons);
  set(ExtMultiConditionals, &ApplyMultiConditionals);
  set(ExtCheatRegisters, &ApplyCheatRegisters);
  set(ExtCheatRegistersCompare, &ApplyCheatRegistersCompare);

  set(ExtConstantWriteIfMatch16, &ApplyWriteIfMatch<u16>);
  set(ExtConstantWriteIfMatchWithRestore16, &ApplyWriteIfMatch<u16>);
  set(ExtConstantWriteIfMatchWithRestore8, &ApplyWriteIfMatch<u8>);
  set(ExtConstantForceRange8, &ApplyForceRange8);
  set(ExtConstantForceRangeLimits16, &ApplyForceRangeLimits16);
  set(ExtConstantForceRangeRollRound16, &ApplyForceRangeRollRound16);
  set(ExtConstantForceRange16, &ApplyForceRange16);
  set(ExtConstantSwap16, &ApplyConstantSwap16);
  set(ExtFindAndReplace, &ApplyFindAndReplace);
  set(ExtBlockWrite, &ApplyBlockWrite);
  set(ExtBlockWriteIfMatchWithRestore, &ApplyBlockWriteIfMatch);
  set(ExtBlockWriteIfMatch, &ApplyBlockWriteIfMatch);
  set(InternalMaskedWrite, &ApplyMaskedWrite);
  set(InternalMatchWrite16, &ApplyMatchWrite<sizeof(u16)>);
  set(InternalMatchWriteWithRestore16, &ApplyMatchWrite<sizeof(u16)>);
  set(InternalMatchWriteWithRestore8, &ApplyMatchWrite<sizeof(u8)>);

  set(DelayActivation, &ApplyDelayActivation);
  set(Slide, &ApplySlide);
  set(ExtImprovedSlide, &ApplyImprovedSlide);
  set(MemoryCopy, &ApplyMemoryCopy);

  return handlers;
}();

} // namespace Cheats::GamesharkHandlers

void Cheats::GamesharkCheatCode::Apply() const
{
  for (size_t index = 0; index < instructions.size();)
  {
    const Instruction& inst = instructions[index];
    index = GamesharkHandlers::s_apply_handlers[static_cast<u8>(inst.code.GetValue())](instructions, index, inst);
  }
}

void Cheats::GamesharkCheatCode::ApplyOnDisable(RollbackLog* rollback_list) const
{
  // Only codes with restore effects do anything, conditionals are ignored in case they changed at some point.
  const size_t count = instructions.size();
  for (size_t index = 0; index < count;)
  {
    const Instruction& inst = instructions[index];
    switch (inst.code)
    {
      case InstructionCode::ExtConstantWriteIfMatchWithRestore16:
        GamesharkHandlers::RestoreWriteIfMatch<u16>(inst, rollback_list);
        break;

      case InstructionCode::ExtConstantWriteIfMatchWithRestore8:
        GamesharkHandlers::RestoreWriteIfMatch<u8>(inst, rollback_list);
        break;

      case InstructionCode::ExtBlockWriteIfMatchWithRestore:
      {
        const u32 size = inst.value32 * sizeof(u32);
        const u8* compare_data = reinterpret_cast<const u8*>(&instructions[index + 1]);
        const u8* write_data = compare_data + size;
        if (u8* ram = GetBlockRAMPointer(inst.address, size); ram && std::memcmp(ram, write_data, size) == 0)
        {
          for (u32 offset = 0; rollback_list && offset < size; offset += sizeof(u32))
          {
            u32 value;
            std::memcpy(&value, write_data + offset, sizeof(value));
            rollback_list->emplace_back(MemoryAccessSize::Word, inst.address + offset, value);
          }

          std::memcpy(ram, compare_data, size);
          InvalidateCodeRange(inst.address, size);
        }
      }
      break;

      // restore by swapping compare and write
      case InstructionCode::InternalMatchWriteWithRestore16:
      {
        const u32 size = inst.value32;
        const u8* compare_data = reinterpret_cast<const u8*>(&instructions[index + 1]);
        (IsICacheInUse() ? DoMatchWrite<sizeof(u16), true> :
                           DoMatchWrite<sizeof(u16), false>)(inst.address, size, compare_data + size, compare_data,
                                                             compare_data + size * 2, rollback_list);
      }
      break;

      case InstructionCode::InternalMatchWriteWithRestore8:
      {
        const u32 size = inst.value32;
        const u8* compare_data = reinterpret_cast<const u8*>(&instructions[index + 1]);
        (IsICacheInUse() ? DoMatchWrite<sizeof(u8), true> :
                           DoMatchWrite<sizeof(u8), false>)(inst.address, size, compare_data + size, compare_data,
                                                            compare_data + size * 2, rollback_list);
      }
      break;

      default:
        break;
    }

    index += 1 + GamesharkHandlers::GetPayloadLength(inst);
  }
}

std::span<const Cheats::GamesharkCheatCode::Instruction> Cheats::GamesharkCheatCode::GetInstructions() const
{
  return instructions;
}

void Cheats::GamesharkCheatCode::SetOptionValue(u32 value)
{
  for (const auto& [index, bitpos_start, bit_count] : option_instruction_values)
  {
    Instruction& inst = instructions[index];
    const u32 value_mask = (bit_count == 32) ? std::numeric_limits<u32>::max() : ((UINT32_C(1) << bit_count) - 1);
    const u32 fixed_mask = ~(value_mask << bitpos_start);
    inst.second = (inst.second & fixed_mask) | ((value & value_mask) << bitpos_start);
  }
}

bool Cheats::GamesharkCheatCode::HasRestorableOnDisableEffects() const
{
  const size_t count = instructions.size();
  for (size_t index = 0; index < count;)
  {
    const Instruction& inst = instructions[index];
    if (inst.code == InstructionCode::ExtConstantWriteIfMatchWithRestore16 ||
        inst.code == InstructionCode::ExtConstantWriteIfMatchWithRestore8 ||
        inst.code == InstructionCode::ExtBlockWriteIfMatchWithRestore ||
        inst.code == InstructionCode::InternalMatchWriteWithRestore16 ||
        inst.code == InstructionCode::InternalMatchWriteWithRestore8)
    {
      return true;
    }

    index += 1 + GamesharkHandlers::GetPayloadLength(inst);
  }

  return false;
}

//////////////////////////////////////////////////////////////////////////
// Assembly codes
//////////////////////////////////////////////////////////////////////////

Cheats::AssemblyCheatCode::AssemblyCheatCode(CodeMetadata metadata) : CheatCode(std::move(metadata))
{
}

Cheats::AssemblyCheatCode::~AssemblyCheatCode() = default;

std::unique_ptr<Cheats::AssemblyCheatCode> Cheats::AssemblyCheatCode::Parse(CodeMetadata metadata,
                                                                            std::string_view data, Error* error)
{
  if (metadata.activation != CodeActivation::EndFrame && metadata.activation != CodeActivation::StartFrame)
  {
    Error::SetStringView(error, "Assembly codes only support automatic activation.");
    return {};
  }

  std::unique_ptr<AssemblyCheatCode> code = std::make_unique<AssemblyCheatCode>(std::move(metadata));
  code->instructions.reserve(static_cast<size_t>(std::ranges::count(data, '\n')) + 1);
  CPU::AssemblyLabelList labels;
  CheatFileReader reader(data);
  std::optional<u32> pc;
  std::string_view line;
  while (reader.GetLine(&line))
  {
    std::string_view linev = StripComment(line);
    if (linev.empty())
      continue;

    std::string_view address_text;
    if (linev.starts_with(".org "))
      address_text = StringUtil::StripWhitespace(linev.substr(4));
    else if (linev.ends_with(':') && linev.front() >= '0' && linev.front() <= '9')
      address_text = StringUtil::StripWhitespace(linev.substr(0, linev.size() - 1));
    if (!address_text.empty())
    {
      if (address_text.starts_with("0x") || address_text.starts_with("0X"))
        address_text.remove_prefix(2);

      std::string_view end;
      const std::optional<u32> address = StringUtil::FromChars<u32>(address_text, 16, &end);
      if (!address.has_value() || !end.empty())
      {
        Error::SetStringFmt(error, "Malformed starting address at line {}: {}", reader.GetCurrentLineNumber(), linev);
        return {};
      }
      if ((address.value() & (CPU::INSTRUCTION_SIZE - 1)) != 0)
      {
        Error::SetStringFmt(error, "Unaligned starting address at line {}: {}", reader.GetCurrentLineNumber(), linev);
        return {};
      }

      pc = address.value();
      continue;
    }

    const size_t colon_pos = linev.find(':');
    if (colon_pos != std::string_view::npos)
    {
      const std::string_view label_name = StringUtil::StripWhitespace(linev.substr(0, colon_pos));
      if (label_name.empty() || label_name.front() == '+' || label_name.front() == '-' ||
          (label_name.front() >= '0' && label_name.front() <= '9') || label_name.find('?') != std::string_view::npos ||
          label_name.find_first_of(" \t\r\n") != std::string_view::npos)
      {
        Error::SetStringFmt(error, "Malformed label at line {}: {}", reader.GetCurrentLineNumber(), linev);
        return {};
      }
      if (!pc.has_value())
      {
        Error::SetStringFmt(error, "Label before starting address at line {}: {}", reader.GetCurrentLineNumber(),
                            linev);
        return {};
      }

      CPU::AssemblyLabel* label = CPU::DefineAssemblyLabel(&labels, label_name, pc.value(), error);
      if (!label)
        return {};

      if (!CPU::FixupAssemblyLabelBackreferences(label, code.get(), error, [](u32 pc, void* userdata) {
            for (Instruction& inst : static_cast<AssemblyCheatCode*>(userdata)->instructions)
            {
              if (inst.pc == pc)
                return &inst.new_value;
            }
            return static_cast<u32*>(nullptr);
          }))
      {
        return {};
      }

      linev = StringUtil::StripWhitespace(linev.substr(colon_pos + 1));
      if (linev.empty())
        continue;
    }

    if (!pc.has_value())
    {
      Error::SetStringFmt(error, "Instruction before starting address at line {}: {}", reader.GetCurrentLineNumber(),
                          linev);
      return {};
    }

    const u32 instruction_pc = pc.value();
    if (std::ranges::any_of(code->instructions,
                            [instruction_pc](const Instruction& inst) { return inst.pc == instruction_pc; }))
    {
      Error::SetStringFmt(error, "Duplicate instruction address 0x{:08X} at line {}.", instruction_pc,
                          reader.GetCurrentLineNumber());
      return {};
    }

    code->instructions.emplace_back(instruction_pc, 0, UNINITIALIZED_OLD_VALUE);
    u32& bits = code->instructions.back().new_value;
    Error assemble_error;
    const size_t wildcard_pos = linev.find('?');
    if (wildcard_pos == std::string_view::npos)
    {
      if (!CPU::AssembleInstruction(&bits, instruction_pc, linev, &labels, &assemble_error))
      {
        Error::SetStringFmt(error, "Failed to assemble instruction at line {}: {}", reader.GetCurrentLineNumber(),
                            assemble_error.GetDescription());
        return {};
      }
    }
    else
    {
      size_t wildcard_count = 0;
      bool wildcard_ended = false;
      std::string zero_instruction(linev);
      std::string one_instruction(linev);
      for (size_t i = 0; i < linev.size(); i++)
      {
        if (linev[i] == '?')
        {
          if (wildcard_ended || wildcard_count == 8)
          {
            Error::SetStringFmt(error, "Wildcards must be one contiguous group of at most 8 digits at line {}.",
                                reader.GetCurrentLineNumber());
            return {};
          }

          wildcard_count++;
          zero_instruction[i] = '0';
          one_instruction[i] = 'f';
        }
        else if (wildcard_count > 0)
        {
          wildcard_ended = true;
        }
      }

      u32 one_bits;
      if (!CPU::AssembleInstruction(&bits, instruction_pc, zero_instruction, &labels, &assemble_error) ||
          !CPU::AssembleInstruction(&one_bits, instruction_pc, one_instruction, &labels, &assemble_error))
      {
        Error::SetStringFmt(error, "Failed to assemble wildcard instruction at line {}: {}",
                            reader.GetCurrentLineNumber(), assemble_error.GetDescription());
        return {};
      }

      const u32 option_mask = bits ^ one_bits;
      const u32 option_bit_count = static_cast<u32>(wildcard_count * 4);
      const u32 option_bit_position = option_mask ? CountTrailingZeros(option_mask) : 0;
      const u32 expected_mask = (option_bit_count == 32) ?
                                  std::numeric_limits<u32>::max() :
                                  (((UINT32_C(1) << option_bit_count) - 1) << option_bit_position);
      if (option_mask != expected_mask)
      {
        Error::SetStringFmt(error, "Wildcard at line {} does not map to a contiguous instruction field.",
                            reader.GetCurrentLineNumber());
        return {};
      }

      code->option_instruction_values.emplace_back(static_cast<u32>(code->instructions.size() - 1),
                                                   static_cast<u8>(option_bit_position),
                                                   static_cast<u8>(option_bit_count));
    }

    pc = instruction_pc + CPU::INSTRUCTION_SIZE;
  }

  // patches can consist of only setting overrides
  if (code->instructions.empty() && !code->HasAnySettingOverrides())
  {
    Error::SetStringView(error, "No instructions in code.");
    return {};
  }
  if (CPU::ContainsUnresolvedLabels(labels))
  {
    const auto iter =
      std::ranges::find_if(labels, [](const CPU::AssemblyLabel& label) { return !label.address.has_value(); });
    Error::SetStringFmt(error, "Undefined label '{}'.", iter->name);
    return {};
  }

  return code;
}

std::span<const Cheats::AssemblyCheatCode::Instruction> Cheats::AssemblyCheatCode::GetInstructions() const
{
  return instructions;
}

void Cheats::AssemblyCheatCode::SetOptionValue(u32 value)
{
  for (const auto& [index, bit_position, bit_count] : option_instruction_values)
  {
    Instruction& inst = instructions[index];
    const u32 value_mask = (bit_count == 32) ? std::numeric_limits<u32>::max() : ((UINT32_C(1) << bit_count) - 1);
    const u32 instruction_mask = value_mask << bit_position;
    inst.new_value = (inst.new_value & ~instruction_mask) | ((value & value_mask) << bit_position);
  }
}

void Cheats::AssemblyCheatCode::Apply() const
{
  for (const Instruction& inst : instructions)
  {
    u32 current_value;
    if (!CPU::SafeReadMemoryWord(inst.pc, &current_value))
      continue;

    if (current_value != inst.new_value)
    {
      inst.old_value = ZeroExtend64(current_value);
      CPU::SafeWriteMemoryWord(inst.pc, inst.new_value);
      CPU::InvalidateICacheAt(inst.pc);
    }
  }
}

void Cheats::AssemblyCheatCode::ApplyOnDisable(RollbackLog* rollback_list) const
{
  for (const Instruction& inst : instructions)
  {
    if (inst.old_value == UNINITIALIZED_OLD_VALUE)
      continue;

    u32 current_value;
    if (CPU::SafeReadMemoryWord(inst.pc, &current_value) && current_value == inst.new_value &&
        CPU::SafeWriteMemoryWord(inst.pc, Truncate32(inst.old_value)))
    {
      CPU::InvalidateICacheAt(inst.pc);
      if (rollback_list)
        rollback_list->emplace_back(MemoryAccessSize::Word, inst.pc, inst.new_value);
    }

    inst.old_value = UNINITIALIZED_OLD_VALUE;
  }
}

bool Cheats::AssemblyCheatCode::HasRestorableOnDisableEffects() const
{
  return true;
}

std::unique_ptr<Cheats::CheatCode> Cheats::ParseCode(CodeMetadata metadata, const std::string_view data, Error* error)
{
  std::unique_ptr<Cheats::CheatCode> ret;

  switch (metadata.type)
  {
    case CodeType::Gameshark:
      ret = GamesharkCheatCode::Parse(std::move(metadata), data, error);
      break;

    case CodeType::Assembly:
      ret = AssemblyCheatCode::Parse(std::move(metadata), data, error);
      break;

    default:
      Error::SetStringView(error, "Unknown code type");
      break;
  }

  return ret;
}
