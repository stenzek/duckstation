// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "game_list.h"
#include "achievements.h"
#include "bios.h"
#include "core.h"
#include "fullscreenui.h"
#include "memory_card_image.h"
#include "psf_loader.h"
#include "settings.h"
#include "system.h"

#include "util/animated_image.h"
#include "util/cd_image.h"
#include "util/elf_file.h"
#include "util/http_cache.h"
#include "util/http_downloader.h"
#include "util/image.h"
#include "util/ini_settings_interface.h"
#include "util/shiftjis.h"
#include "util/translation.h"

#include "common/assert.h"
#include "common/binary_reader_writer.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/heterogeneous_containers.h"
#include "common/log.h"
#include "common/path.h"
#include "common/progress_callback.h"
#include "common/string_pool.h"
#include "common/string_util.h"
#include "common/thirdparty/SmallVector.h"
#include "common/threading.h"
#include "common/time_helpers.h"
#include "common/timer.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <ctime>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

LOG_CHANNEL(GameList);

#ifdef _WIN32
#include "common/windows_headers.h"
#endif

namespace GameList {
namespace {

enum : u32
{
  GAME_LIST_CACHE_SIGNATURE = 0x45434C48,
  GAME_LIST_CACHE_VERSION = 41,

  PLAYED_TIME_SERIAL_LENGTH = 32,
  PLAYED_TIME_LAST_TIME_LENGTH = 20,  // uint64
  PLAYED_TIME_TOTAL_TIME_LENGTH = 20, // uint64
  PLAYED_TIME_LINE_LENGTH =
    PLAYED_TIME_SERIAL_LENGTH + 1 + PLAYED_TIME_LAST_TIME_LENGTH + 1 + PLAYED_TIME_TOTAL_TIME_LENGTH,
};

enum ListState : u8
{
  Unloaded,
  Loaded,
  Loading,
};

struct PlayedTimeEntry
{
  std::time_t last_played_time;
  std::time_t total_played_time;
};

#pragma pack(push, 1)
struct MemcardTimestampCacheEntry
{
  enum : u32
  {
    MAX_SERIAL_LENGTH = 31,
  };

  char serial[MAX_SERIAL_LENGTH];
  bool icon_was_extracted;
  s64 memcard_timestamp;
};
#pragma pack(pop)

} // namespace

using CacheMap = UnorderedStringMap<Entry>;
using PlayedTimeMap = UnorderedStringMap<PlayedTimeEntry>;

// Category names, indexed by their bit in Entry::categories.
using CategoryList = std::vector<std::string>;

static_assert(std::is_same_v<decltype(Entry::hash), GameHash>);

static bool GetExeListEntry(const std::string& path, Entry* entry);
static bool GetPsfListEntry(const std::string& path, Entry* entry);
static bool GetDiscListEntry(const std::string& path, Entry* entry);
static void MakeInvalidEntry(Entry* entry);

static void ApplyCustomAttributes(const std::string& path, Entry* entry,
                                  const INISettingsInterface& custom_attributes_ini, CategoryList& categories);
static std::optional<u32> GetOrAddCategory(CategoryList& categories, std::string_view name);
static void SetCustomSerialOnEntry(Entry* entry, std::string serial, bool update_played_time);
static bool RescanCustomAttributesForPath(const std::string& path, const INISettingsInterface& custom_attributes_ini);
static void NotifyHostOfEntryChange(const Entry* entry);
static void PopulateEntryAchievements(Entry* entry, const Achievements::ProgressDatabase& achievements_progress);
static bool GetGameListEntryFromCache(CacheMap& cache_map, const std::string& path, Entry* entry,
                                      const INISettingsInterface& custom_attributes_ini, CategoryList& categories,
                                      const Achievements::ProgressDatabase& achievements_progress);
static Entry* GetMutableEntryForPath(std::string_view path);
static void ScanDirectory(std::unique_lock<std::recursive_mutex>& lock, const std::string& path, bool recursive,
                          bool only_cache, const std::vector<std::string>& excluded_paths, CacheMap& cache_map,
                          const PlayedTimeMap& played_time_map, const INISettingsInterface& custom_attributes_ini,
                          CategoryList& categories, const Achievements::ProgressDatabase& achievements_progress,
                          BinaryFileWriter& cache_writer, ProgressCallback* progress);
static bool AddFileFromCache(CacheMap& cache_map, const std::string& path, const std::string& path_in_cache,
                             std::time_t timestamp, const PlayedTimeMap& played_time_map,
                             const INISettingsInterface& custom_attributes_ini, CategoryList& categories,
                             const Achievements::ProgressDatabase& achievements_progress);
static void ScanFile(std::unique_lock<std::recursive_mutex>& lock, std::string path, std::time_t timestamp,
                     const PlayedTimeMap& played_time_map, const INISettingsInterface& custom_attributes_ini,
                     CategoryList& categories, const Achievements::ProgressDatabase& achievements_progress,
                     const std::string& path_for_cache, BinaryFileWriter& cache_writer);

static bool LoadOrInitializeCache(CacheMap& cache_map, std::FILE* fp, bool invalidate_cache);
static bool LoadEntriesFromCache(CacheMap& cache_map, BinaryFileReader& reader);
static bool WriteEntryToCache(const Entry* entry, const std::string& entry_path, BinaryFileWriter& writer);
static void CreateDiscSetEntries(std::unique_lock<std::recursive_mutex>& lock,
                                 const std::vector<std::string>& excluded_paths, const PlayedTimeMap& played_time_map,
                                 const INISettingsInterface& custom_attributes_ini, CategoryList& categories);
static void RefreshDiscSetEntries();

static std::string GetPlayedTimePath();
static bool ParsePlayedTimeLine(char* line, std::string_view& serial, PlayedTimeEntry& entry);
static std::string MakePlayedTimeLine(std::string_view serial, const PlayedTimeEntry& entry);
static PlayedTimeMap LoadPlayedTimeMap();
static PlayedTimeEntry UpdatePlayedTimeFile(std::string_view serial, std::time_t last_time, std::time_t add_time);

static std::string GetCustomPropertiesFile();
static std::string GetCustomPropertiesPath(const std::string& path);
static const std::string& GetCustomPropertiesSection(const std::string& path, std::string* temp_path);
static bool PutCustomPropertiesField(INISettingsInterface& ini, const std::string& path, const char* field,
                                     std::string_view value);
static bool PutCustomPropertiesListItem(INISettingsInterface& ini, const std::string& path, const char* field,
                                        const char* value, bool add);

static std::string GetMemcardTimestampCachePath();
static void LoadMemcardTimestampCache();
static bool UpdateMemcardTimestampCache(const MemcardTimestampCacheEntry& entry);

// Each category a game belongs to is a separate value of this key in its custom properties section.
static constexpr const char* CUSTOM_PROPERTIES_CATEGORY_KEY = "Category";

// Name the built-in favorites category is stored under. It is never displayed, so it is not translated.
static constexpr const char* FAVORITES_CATEGORY_NAME = "Favorites";

struct State
{
  EntryList entries;
  CategoryList categories = {FAVORITES_CATEGORY_NAME};
  std::recursive_mutex mutex;
  std::vector<MemcardTimestampCacheEntry> memcard_timestamp_cache_entries;
  ListState game_list_loaded = ListState::Unloaded;
  bool memcard_timestamp_cache_loaded = false;
};

ALIGN_TO_CACHE_LINE static State s_state;

} // namespace GameList

const char* const GameList::CONFIG_SECTION_NAME = "GameList";
const char* const GameList::UI_SECTION_NAME = "UI";
constexpr const char* const GameList::SETTING_KEY_LOCALIZED_TITLES = "GameListShowLocalizedTitles";
constexpr const char* const GameList::SETTING_KEY_SORT_COLUMN = "GameListSortColumn";
constexpr const char* const GameList::SETTING_KEY_SORT_REVERSED = "GameListSortReversed";
constexpr const char* const GameList::SETTING_KEY_ICON_SOURCE = "GameListIconSource";
constexpr const char* const GameList::SETTING_KEY_MERGE_DISC_SETS = "GameListMergeDiscSets";
constexpr const char* const GameList::SETTING_KEY_GRID_VIEW = "GameListGridView";
constexpr const char* const GameList::SETTING_KEY_FULLSCREENUI_VIEW = "GameListFullscreenUIView";
constexpr const char* const GameList::SETTING_KEY_COVER_TITLES = "GameListCoverTitles";
constexpr const char* const GameList::SETTING_KEY_FAVORITES_FIRST = "GameListFavoritesFirst";

GameList::Entry::Entry() = default;

GameList::Entry::~Entry() = default;

std::string_view GameList::Entry::GetDisplayTitle(bool localized) const
{
  // if custom title is present, use that for display too
  return !title.empty() ? std::string_view(title) :
                          (IsDiscSet() ? dbentry->disc_set->GetDisplayTitle(localized) :
                                         (dbentry ? dbentry->GetDisplayTitle(localized) : std::string_view()));
}

std::string_view GameList::Entry::GetSortTitle() const
{
  // if custom title is present, use that for sorting too
  return !title.empty() ?
           std::string_view(title) :
           (IsDiscSet() ? dbentry->disc_set->GetSortTitle() : (dbentry ? dbentry->GetSortTitle() : std::string_view()));
}

std::string_view GameList::Entry::GetSaveTitle() const
{
  // if custom title is present, use that for save folder too
  return !title.empty() ?
           std::string_view(title) :
           (IsDiscSet() ? dbentry->disc_set->GetSaveTitle() : (dbentry ? dbentry->GetSaveTitle() : std::string_view()));
}

std::string_view GameList::Entry::GetLanguageIcon() const
{
  std::string_view ret;
  if (custom_language != GameDatabase::Language::MaxCount)
    ret = GameDatabase::GetLanguageName(custom_language);
  else if (dbentry)
    ret = dbentry->GetLanguageFlagName(region);
  else
    ret = Settings::GetDiscRegionName(region);

  return ret;
}

TinyString GameList::Entry::GetLanguageIconName() const
{
  return GameDatabase::GetLanguageFlagResourceName(GetLanguageIcon());
}

TinyString GameList::Entry::GetCompatibilityIconFileName() const
{
  return TinyString::from_format(
    "images/star-{}.svg",
    static_cast<u32>(dbentry ? dbentry->compatibility : GameDatabase::CompatibilityRating::Unknown));
}

std::string GameList::Entry::GetReleaseDateString() const
{
  std::string ret;

  if (!dbentry || dbentry->release_date == 0)
    ret = TRANSLATE_STR("GameList", "Unknown");
  else
    ret = Host::FormatDate(static_cast<std::time_t>(dbentry->release_date), false);

  return ret;
}

bool GameList::Entry::IsGame() const
{
  return (type != EntryType::PSF && type != EntryType::AudioCD && !serial.empty());
}

const char* GameList::GetEntryTypeName(EntryType type)
{
  static std::array<const char*, static_cast<int>(EntryType::MaxCount)> names = {{
    "Disc",
    "DiscSet",
    "AudioCD",
    "PSExe",
    "Playlist",
    "PSF",
  }};
  return names[static_cast<size_t>(type)];
}

const char* GameList::GetEntryTypeDisplayName(EntryType type)
{
  static std::array<const char*, static_cast<int>(EntryType::MaxCount)> names = {{
    TRANSLATE_DISAMBIG_NOOP("GameList", "Disc", "EntryType"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "Disc Set", "EntryType"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "Audio CD", "EntryType"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "PS-EXE", "EntryType"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "Playlist", "EntryType"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "PSF", "EntryType"),
  }};
  return Host::TranslateToCString("GameList", names[static_cast<size_t>(type)], "EntryType");
}

static constexpr std::array<const char*, static_cast<size_t>(GameList::Column::MaxCount)> s_column_names = {{
  "Type",
  "Serial",
  "Title",
  "FileTitle",
  "Developer",
  "Publisher",
  "Genre",
  "Year",
  "Players",
  "TimePlayed",
  "LastPlayed",
  "Size",
  "DataSize",
  "Region",
  "Achievements",
  "Compatibility",
}};

static constexpr std::array<const char*, static_cast<size_t>(GameList::Column::MaxCount)> s_column_display_names = {{
  TRANSLATE_DISAMBIG_NOOP("GameList", "Type", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Serial", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Title", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "File Title", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Developer", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Publisher", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Genre", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Year", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Players", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Time Played", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Last Played", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Size", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Data Size", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Region", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Achievements", "Column"),
  TRANSLATE_DISAMBIG_NOOP("GameList", "Compatibility", "Column"),
}};

const char* GameList::GetColumnName(Column column)
{
  return (static_cast<size_t>(column) < s_column_names.size()) ? s_column_names[static_cast<size_t>(column)] : "";
}

const char* GameList::GetColumnDisplayName(Column column)
{
  return (static_cast<size_t>(column) < s_column_display_names.size()) ?
           Host::TranslateToCString("GameList", s_column_display_names[static_cast<size_t>(column)], "Column") :
           "";
}

std::optional<GameList::Column> GameList::ParseColumnName(std::string_view name)
{
  for (size_t i = 0; i < s_column_names.size(); i++)
  {
    if (name == s_column_names[i])
      return static_cast<Column>(i);
  }

  return std::nullopt;
}

static constexpr std::array<const char*, static_cast<size_t>(GameList::IconSource::MaxCount)> s_icon_source_names = {{
  "None",
  "Automatic",
  "Cover",
  "MemoryCard",
  "Achievements",
}};

static constexpr std::array<const char*, static_cast<size_t>(GameList::IconSource::MaxCount)>
  s_icon_source_display_names = {{
    TRANSLATE_DISAMBIG_NOOP("GameList", "None", "IconSource"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "Automatic", "IconSource"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "Cover", "IconSource"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "Memory Cards", "IconSource"),
    TRANSLATE_DISAMBIG_NOOP("GameList", "RetroAchievements", "IconSource"),
  }};

const char* GameList::GetIconSourceName(IconSource source)
{
  return (static_cast<size_t>(source) < s_icon_source_names.size()) ? s_icon_source_names[static_cast<size_t>(source)] :
                                                                      "";
}

const char* GameList::GetIconSourceDisplayName(IconSource source)
{
  return (static_cast<size_t>(source) < s_icon_source_display_names.size()) ?
           Host::TranslateToCString("GameList", s_icon_source_display_names[static_cast<size_t>(source)],
                                    "IconSource") :
           "";
}

std::optional<GameList::IconSource> GameList::ParseIconSourceName(std::string_view name)
{
  for (size_t i = 0; i < s_icon_source_names.size(); i++)
  {
    if (name == s_icon_source_names[i])
      return static_cast<IconSource>(i);
  }

  return std::nullopt;
}

bool GameList::CompareEntryLessThan(const Entry* left, const Entry* right, Column column, bool favorites_first,
                                    bool reversed)
{
  // favorites stay at the top in both directions
  if (favorites_first)
  {
    const bool left_favorite = left->IsFavorite();
    const bool right_favorite = right->IsFavorite();
    if (left_favorite != right_favorite)
      return left_favorite;
  }

  if (reversed)
    std::swap(left, right);

  switch (column)
  {
    case Column::Type:
    {
      const GameList::EntryType lst = left->GetSortType();
      const GameList::EntryType rst = right->GetSortType();
      if (lst == rst)
        return CompareEntryTitlesLessThan(left, right);

      return (static_cast<int>(lst) < static_cast<int>(rst));
    }

    case Column::Serial:
    {
      const int res = StringUtil::CompareNoCase(left->serial, right->serial);
      return (res == 0) ? CompareEntryTitlesLessThan(left, right) : (res < 0);
    }

    case Column::Title:
    {
      return CompareEntryTitlesLessThan(left, right);
    }

    case Column::FileTitle:
    {
      const std::string_view file_title_left = Path::GetFileTitle(left->path);
      const std::string_view file_title_right = Path::GetFileTitle(right->path);
      const int res = StringUtil::CompareNoCase(file_title_left, file_title_right);
      return (res == 0) ? CompareEntryTitlesLessThan(left, right) : (res < 0);
    }

    case Column::Developer:
    {
      const int res = StringUtil::CompareNoCase(left->dbentry ? left->dbentry->developer : std::string_view(),
                                                right->dbentry ? right->dbentry->developer : std::string_view());
      return (res == 0) ? CompareEntryTitlesLessThan(left, right) : (res < 0);
    }

    case Column::Publisher:
    {
      const int res = StringUtil::CompareNoCase(left->dbentry ? left->dbentry->publisher : std::string_view(),
                                                right->dbentry ? right->dbentry->publisher : std::string_view());
      return (res == 0) ? CompareEntryTitlesLessThan(left, right) : (res < 0);
    }

    case Column::Genre:
    {
      const int res = StringUtil::CompareNoCase(left->dbentry ? left->dbentry->genre : std::string_view(),
                                                right->dbentry ? right->dbentry->genre : std::string_view());
      return (res == 0) ? CompareEntryTitlesLessThan(left, right) : (res < 0);
    }

    case Column::Year:
    {
      const u64 ldate = left->dbentry ? left->dbentry->release_date : 0;
      const u64 rdate = right->dbentry ? right->dbentry->release_date : 0;
      return (ldate == rdate) ? CompareEntryTitlesLessThan(left, right) : (ldate < rdate);
    }

    case Column::Players:
    {
      const u8 left_players = left->dbentry ? ((left->dbentry->min_players << 4) + left->dbentry->max_players) : 0;
      const u8 right_players = right->dbentry ? ((right->dbentry->min_players << 4) + right->dbentry->max_players) : 0;
      return (left_players == right_players) ? CompareEntryTitlesLessThan(left, right) : (left_players < right_players);
    }

    case Column::TimePlayed:
    {
      return (left->total_played_time == right->total_played_time) ?
               CompareEntryTitlesLessThan(left, right) :
               (left->total_played_time < right->total_played_time);
    }

    case Column::LastPlayed:
    {
      return (left->last_played_time == right->last_played_time) ? CompareEntryTitlesLessThan(left, right) :
                                                                   (left->last_played_time < right->last_played_time);
    }

    case Column::FileSize:
    {
      return (left->file_size == right->file_size) ? CompareEntryTitlesLessThan(left, right) :
                                                     (left->file_size < right->file_size);
    }

    case Column::DataSize:
    {
      return (left->uncompressed_size == right->uncompressed_size) ?
               CompareEntryTitlesLessThan(left, right) :
               (left->uncompressed_size < right->uncompressed_size);
    }

    case Column::Region:
    {
      return (left->region == right->region) ? CompareEntryTitlesLessThan(left, right) :
                                               (static_cast<int>(left->region) < static_cast<int>(right->region));
    }

    case Column::Achievements:
    {
      // sort by unlock percentage
      const float unlock_left =
        (left->num_achievements > 0) ?
          (static_cast<float>(std::max(left->unlocked_achievements, left->unlocked_achievements_hc)) /
           static_cast<float>(left->num_achievements)) :
          0;
      const float unlock_right =
        (right->num_achievements > 0) ?
          (static_cast<float>(std::max(right->unlocked_achievements, right->unlocked_achievements_hc)) /
           static_cast<float>(right->num_achievements)) :
          0;
      if (std::abs(unlock_left - unlock_right) < 0.0001f)
      {
        // order by achievement count
        if (left->num_achievements == right->num_achievements)
          return CompareEntryTitlesLessThan(left, right);

        return (left->num_achievements < right->num_achievements);
      }

      return (unlock_left < unlock_right);
    }

    case Column::Compatibilty:
    {
      const GameDatabase::CompatibilityRating left_compatibility =
        left->dbentry ? left->dbentry->compatibility : GameDatabase::CompatibilityRating::Unknown;
      const GameDatabase::CompatibilityRating right_compatibility =
        right->dbentry ? right->dbentry->compatibility : GameDatabase::CompatibilityRating::Unknown;
      return (left_compatibility == right_compatibility) ? CompareEntryTitlesLessThan(left, right) :
                                                           (left_compatibility < right_compatibility);
    }

    default:
      return false;
  }
}

bool GameList::CompareEntryTitlesLessThan(const Entry* left, const Entry* right)
{
  const s32 res = StringUtil::CompareNoCase(left->GetSortTitle(), right->GetSortTitle());
  if (res != 0)
    return (res < 0);

  // Fallback to path compare if titles are the same.
  return (left->path < right->path);
}

bool GameList::IsGameListLoaded()
{
  const std::unique_lock lock(s_state.mutex);
  return (s_state.game_list_loaded != ListState::Unloaded);
}

bool GameList::IsScannableFilename(std::string_view path)
{
  // we don't scan bin files because they'll duplicate with cue, same with img for ccd
  if (StringUtil::EndsWithNoCase(path, ".bin") || StringUtil::EndsWithNoCase(path, ".img"))
    return false;

  return (System::IsDiscPath(path) || System::IsExePath(path) || System::IsPsfPath(path));
}

bool GameList::CanEditGameSettingsForPath(const std::string_view path, const std::string_view serial)
{
  return (!path.empty() && !serial.empty() && !System::IsPsfPath(path) && !System::IsGPUDumpPath(path));
}

bool GameList::GetExeListEntry(const std::string& path, GameList::Entry* entry)
{
  const auto fp = FileSystem::OpenManagedCFile(path.c_str(), "rb");
  if (!fp)
    return false;

  entry->file_size = FileSystem::FSize64(fp.get());
  entry->uncompressed_size = entry->file_size;
  if (entry->file_size < 0)
    return false;

  entry->title = Path::GetFileTitle(path);
  entry->type = EntryType::PSExe;

  const std::string_view extension = Path::GetExtension(path);
  if (StringUtil::EqualNoCase(extension, "cpe"))
  {
    u32 magic;
    if (std::fread(&magic, sizeof(magic), 1, fp.get()) != 1 || magic != BIOS::CPE_MAGIC)
    {
      WARNING_LOG("{} is not a valid CPE", path);
      return false;
    }

    // Who knows
    entry->region = DiscRegion::Other;
  }
  else if (StringUtil::EqualNoCase(extension, "elf"))
  {
    ELFFile::Elf32_Ehdr header;
    if (std::fread(&header, sizeof(header), 1, fp.get()) != 1 || !ELFFile::IsValidElfHeader(header))
    {
      WARNING_LOG("{} is not a valid ELF.", path);
      return false;
    }

    // Who knows
    entry->region = DiscRegion::Other;
  }
  else
  {
    BIOS::PSEXEHeader header;
    if (std::fread(&header, sizeof(header), 1, fp.get()) != 1 ||
        !BIOS::IsValidPSExeHeader(header, static_cast<size_t>(entry->file_size)))
    {
      WARNING_LOG("{} is not a valid PS-EXE", path);
      return false;
    }

    entry->region = BIOS::GetPSExeDiscRegion(header);
  }

  Error error;
  const auto data = FileSystem::ReadBinaryFile(fp.get(), &error);
  if (!data.has_value())
  {
    WARNING_LOG("Failed to read {}: {}", Path::GetFileName(path), error.GetDescription());
    return false;
  }

  const GameHash hash = System::GetGameHashFromBuffer(Path::GetFileName(path), data->cspan());
  entry->serial = hash ? System::GetGameHashId(hash) : std::string();
  return true;
}

bool GameList::GetPsfListEntry(const std::string& path, Entry* entry)
{
  // we don't need to walk the library chain here - the top file is enough
  Error error;
  PSFLoader::File file;
  if (!file.Load(path.c_str(), &error))
  {
    ERROR_LOG("Failed to load PSF file '{}': {}", Path::GetFileName(path), error.GetDescription());
    return false;
  }

  entry->serial.clear();
  entry->region = file.GetRegion();
  entry->file_size = static_cast<u32>(file.GetProgramData().size());
  entry->uncompressed_size = entry->file_size;
  entry->type = EntryType::PSF;

  // Game - Title
  std::optional<std::string> game(file.GetTagString("game"));
  if (game.has_value())
  {
    entry->title = std::move(game.value());
    entry->title += " - ";
  }
  else
  {
    entry->title.clear();
  }

  std::optional<std::string> title(file.GetTagString("title"));
  if (title.has_value())
    entry->title += title.value();
  else
    entry->title += Path::GetFileTitle(path);

  return true;
}

bool GameList::GetDiscListEntry(const std::string& path, Entry* entry)
{
  Error error;
  std::unique_ptr<CDImage> cdi = CDImage::Open(path.c_str(), false, &error);
  if (!cdi)
  {
    ERROR_LOG("Failed to open disc image '{}': {}", Path::GetFileName(path), error.GetDescription());
    return false;
  }

  entry->path = path;
  entry->file_size = cdi->GetSizeOnDisk();
  entry->uncompressed_size = static_cast<u64>(CDImage::RAW_SECTOR_SIZE) * static_cast<u64>(cdi->GetLBACount());

  // audio cd?
  if (cdi->GetTrack(1).mode == CDImage::TrackMode::Audio)
  {
    entry->title = Path::GetFileTitle(path);
    entry->type = EntryType::AudioCD;
    return true;
  }

  // probably a game disc
  entry->type = EntryType::Disc;

  // use the same buffer for game and achievement hashing, to avoid double decompression
  std::string id, executable_name;
  std::vector<u8> executable_data;
  std::optional<Achievements::GameHash> achievements_hash;
  if (System::GetGameDetailsFromImage(cdi.get(), &id, &entry->hash, &achievements_hash) &&
      achievements_hash.has_value())
  {
    // used for achievement count lookup later
    entry->achievements_hash = achievements_hash.value();
  }

  // try the database first
  const GameDatabase::Entry* dentry = GameDatabase::GetEntryForGameDetails(id, entry->hash);
  if (dentry)
  {
    // pull from database
    entry->serial = dentry->serial;
    entry->dbentry = dentry;

    if (!cdi->HasSubImages() && dentry->disc_set)
    {
      if (const std::optional<size_t> index = dentry->disc_set->GetDiscIndex(entry->serial); index.has_value())
        entry->disc_set_index = static_cast<s8>(index.value());
    }
  }
  else
  {
    // no game code, so use the filename title
    entry->serial = std::move(id);
    entry->title = Path::GetFileTitle(path);
  }

  // region detection
  entry->region = System::GetRegionForImage(cdi.get());

  if (cdi->HasSubImages())
  {
    entry->type = EntryType::Playlist;
    entry->title = Path::GetFileTitle(path);

    // get the size of all the subimages
    const u32 subimage_count = cdi->GetSubImageCount();
    for (u32 i = 1; i < subimage_count; i++)
    {
      if (!cdi->SwitchSubImage(i, nullptr))
      {
        ERROR_LOG("Failed to switch to subimage {} in '{}'", i, entry->path);
        continue;
      }

      entry->uncompressed_size += static_cast<u64>(CDImage::RAW_SECTOR_SIZE) * static_cast<u64>(cdi->GetLBACount());
    }
  }

  return true;
}

void GameList::MakeInvalidEntry(Entry* entry)
{
  entry->type = EntryType::MaxCount;
  entry->region = DiscRegion::Other;
  entry->disc_set_index = -1;
  entry->disc_set_member = false;
  entry->has_custom_title = false;
  entry->has_custom_serial = false;
  entry->has_custom_region = false;
  entry->categories = 0;
  entry->is_runtime_populated = false;
  entry->is_relative_path = false;
  entry->custom_language = GameDatabase::Language::MaxCount;
  entry->path = {};
  entry->serial = {};
  entry->title = {};
  entry->dbentry = nullptr;
  entry->hash = 0;
  entry->file_size = 0;
  entry->uncompressed_size = 0;
  entry->last_modified_time = 0;
  entry->last_played_time = 0;
  entry->achievements_hash = {};
  entry->achievements_game_id = 0;
  entry->num_achievements = 0;
  entry->unlocked_achievements = 0;
  entry->unlocked_achievements_hc = 0;
}

bool GameList::PopulateEntryFromPath(const std::string& path, Entry* entry)
{
  if (System::IsExePath(path))
    return GetExeListEntry(path, entry);
  if (System::IsPsfPath(path.c_str()))
    return GetPsfListEntry(path, entry);
  return GetDiscListEntry(path, entry);
}

bool GameList::GetGameListEntryFromCache(CacheMap& cache_map, const std::string& path, Entry* entry,
                                         const INISettingsInterface& custom_attributes_ini, CategoryList& categories,
                                         const Achievements::ProgressDatabase& achievements_progress)
{
  auto iter = cache_map.find(path);
  if (iter == cache_map.end())
    return false;

  *entry = std::move(iter->second);
  entry->dbentry = GameDatabase::GetEntryForSerial(entry->serial);
  cache_map.erase(iter);
  ApplyCustomAttributes(path, entry, custom_attributes_ini, categories);
  if (entry->IsDisc())
    PopulateEntryAchievements(entry, achievements_progress);

  return true;
}

bool GameList::LoadEntriesFromCache(CacheMap& cache_map, BinaryFileReader& reader)
{
  u32 file_signature, file_version;
  if (!reader.ReadU32(&file_signature) || !reader.ReadU32(&file_version) ||
      file_signature != GAME_LIST_CACHE_SIGNATURE || file_version != GAME_LIST_CACHE_VERSION)
  {
    WARNING_LOG("Game list cache is corrupted");
    return false;
  }

  while (!reader.IsAtEnd())
  {
    std::string path;
    Entry ge;

    u8 type;
    u8 region;

    if (!reader.ReadU8(&type) || !reader.ReadU8(&region) || !reader.ReadSizePrefixedString(&path) ||
        !reader.ReadSizePrefixedString(&ge.serial) || !reader.ReadSizePrefixedString(&ge.title) ||
        !reader.ReadU64(&ge.hash) || !reader.ReadS64(&ge.file_size) || !reader.ReadU64(&ge.uncompressed_size) ||
        !reader.ReadU64(reinterpret_cast<u64*>(&ge.last_modified_time)) || !reader.ReadS8(&ge.disc_set_index) ||
        !reader.Read(ge.achievements_hash.data(), ge.achievements_hash.size()) ||
        region >= static_cast<u8>(DiscRegion::Count) || type > static_cast<u8>(EntryType::MaxCount))
    {
      WARNING_LOG("Game list cache entry is corrupted");
      return false;
    }

    ge.path = path;
    ge.region = static_cast<DiscRegion>(region);
    ge.type = static_cast<EntryType>(type);

    auto iter = cache_map.find(ge.path);
    if (iter != cache_map.end())
      iter->second = std::move(ge);
    else
      cache_map.emplace(std::move(path), std::move(ge));
  }

  return true;
}

bool GameList::WriteEntryToCache(const Entry* entry, const std::string& entry_path, BinaryFileWriter& writer)
{
  writer.WriteU8(static_cast<u8>(entry->type));
  writer.WriteU8(static_cast<u8>(entry->region));
  writer.WriteSizePrefixedString(entry_path);
  writer.WriteSizePrefixedString(entry->serial);
  writer.WriteSizePrefixedString(entry->has_custom_title ? std::string_view() : std::string_view(entry->title));
  writer.WriteU64(entry->hash);
  writer.WriteS64(entry->file_size);
  writer.WriteU64(entry->uncompressed_size);
  writer.WriteU64(entry->last_modified_time);
  writer.WriteS8(entry->disc_set_index);
  writer.Write(entry->achievements_hash.data(), entry->achievements_hash.size());
  return writer.IsGood();
}

bool GameList::LoadOrInitializeCache(CacheMap& cache_map, std::FILE* fp, bool invalidate_cache)
{
  BinaryFileReader reader(fp);
  if (!invalidate_cache && !reader.IsAtEnd() && LoadEntriesFromCache(cache_map, reader))
  {
    // Prepare for writing.
    return (FileSystem::FSeek64(fp, 0, SEEK_END) == 0);
  }

  WARNING_LOG("Initializing game list cache.");
  cache_map.clear();
  if (!fp)
    return false;

  // Truncate file, and re-write header.
  Error error;
  if (!FileSystem::FSeek64(fp, 0, SEEK_SET, &error) || !FileSystem::FTruncate64(fp, 0, &error))
  {
    ERROR_LOG("Failed to truncate game list cache: {}", error.GetDescription());
    return false;
  }

  BinaryFileWriter writer(fp);
  writer.WriteU32(GAME_LIST_CACHE_SIGNATURE);
  writer.WriteU32((GAME_LIST_CACHE_VERSION));
  if (!writer.Flush(&error))
  {
    ERROR_LOG("Failed to write game list cache header: {}", error.GetDescription());
    return false;
  }

  return true;
}

static bool IsPathExcluded(const std::vector<std::string>& excluded_paths, const std::string_view& path)
{
  return std::find_if(excluded_paths.begin(), excluded_paths.end(),
                      [&path](const std::string& entry) { return path.starts_with(entry); }) != excluded_paths.end();
}

void GameList::ScanDirectory(std::unique_lock<std::recursive_mutex>& lock, const std::string& path, bool recursive,
                             bool only_cache, const std::vector<std::string>& excluded_paths, CacheMap& cache_map,
                             const PlayedTimeMap& played_time_map, const INISettingsInterface& custom_attributes_ini,
                             CategoryList& categories, const Achievements::ProgressDatabase& achievements_progress,
                             BinaryFileWriter& cache_writer, ProgressCallback* progress)
{
  VERBOSE_LOG("Scanning {}{}", path, recursive ? " (recursively)" : "");

  progress->SetStatusText(SmallString::from_format(TRANSLATE_FS("GameList", "Scanning directory '{}'..."), path));

  // relative paths require extra care
  std::string relative_full_path;
  const bool is_relative_scan = !Path::IsAbsolute(path);
  if (is_relative_scan)
    relative_full_path = Path::Combine(EmuFolders::DataRoot, path);

  FileSystem::FindResultsArray files;
  FileSystem::FindFiles(is_relative_scan ? relative_full_path.c_str() : path.c_str(), "*",
                        (FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_HIDDEN_FILES) |
                          (recursive ? FILESYSTEM_FIND_RECURSIVE : 0) |
                          (is_relative_scan ? FILESYSTEM_FIND_RELATIVE_PATHS : 0),
                        &files);
  if (files.empty())
    return;

  progress->PushState();
  progress->SetState(0, static_cast<u32>(files.size()));

  u32 files_scanned = 0;
  for (FILESYSTEM_FIND_DATA& ffd : files)
  {
    files_scanned++;

    if (progress->IsCancelled() || !IsScannableFilename(ffd.FileName) || IsPathExcluded(excluded_paths, ffd.FileName))
      continue;

    // scan dir = games, subdir/file => /root/games/subdir/file, cache path games/subdir/file
    std::string path_in_cache;
    if (is_relative_scan)
    {
      // need to prefix the relative directory
      path_in_cache = Path::Combine(path, ffd.FileName);
      ffd.FileName = Path::Combine(EmuFolders::DataRoot, path_in_cache);
    }

    lock.lock();
    if (GetEntryForPath(ffd.FileName) ||
        AddFileFromCache(cache_map, ffd.FileName, path_in_cache, ffd.ModificationTime, played_time_map,
                         custom_attributes_ini, categories, achievements_progress) ||
        only_cache)
    {
      lock.unlock();
      continue;
    }

    lock.unlock();

    progress->SetStatusText(
      SmallString::from_format(TRANSLATE_FS("GameList", "Scanning '{}'..."), Path::GetFileName(ffd.FileName)));
    ScanFile(lock, std::move(ffd.FileName), ffd.ModificationTime, played_time_map, custom_attributes_ini, categories,
             achievements_progress, path_in_cache, cache_writer);
    progress->SetProgressValue(files_scanned);
  }

  progress->SetProgressValue(files_scanned);
  progress->PopState();
}

bool GameList::AddFileFromCache(CacheMap& cache_map, const std::string& path, const std::string& path_in_cache,
                                std::time_t timestamp, const PlayedTimeMap& played_time_map,
                                const INISettingsInterface& custom_attributes_ini, CategoryList& categories,
                                const Achievements::ProgressDatabase& achievements_progress)
{
  Entry entry;
  if (!GetGameListEntryFromCache(cache_map, path_in_cache.empty() ? path : path_in_cache, &entry, custom_attributes_ini,
                                 categories, achievements_progress) ||
      entry.last_modified_time != timestamp)
  {
    return false;
  }

  // don't add invalid entries to the list, but don't scan them either
  if (!entry.IsValid())
    return true;

  auto iter = played_time_map.find(entry.serial);
  if (iter != played_time_map.end())
  {
    entry.last_played_time = iter->second.last_played_time;
    entry.total_played_time = iter->second.total_played_time;
  }

  // for relative paths, we need to restore the full path
  if (!path_in_cache.empty())
  {
    entry.path = path;
    entry.is_relative_path = true;
  }

  s_state.entries.push_back(std::move(entry));
  return true;
}

void GameList::ScanFile(std::unique_lock<std::recursive_mutex>& lock, std::string path, std::time_t timestamp,
                        const PlayedTimeMap& played_time_map, const INISettingsInterface& custom_attributes_ini,
                        CategoryList& categories, const Achievements::ProgressDatabase& achievements_progress,
                        const std::string& path_for_cache, BinaryFileWriter& cache_writer)
{
  VERBOSE_LOG("Scanning '{}'...", path);

  Entry entry;
  if (PopulateEntryFromPath(path, &entry))
  {
    ApplyCustomAttributes(path_for_cache.empty() ? path : path_for_cache, &entry, custom_attributes_ini, categories);

    if (entry.IsDisc())
      PopulateEntryAchievements(&entry, achievements_progress);

    const auto iter = played_time_map.find(entry.serial);
    if (iter != played_time_map.end())
    {
      entry.last_played_time = iter->second.last_played_time;
      entry.total_played_time = iter->second.total_played_time;
    }
  }
  else
  {
    MakeInvalidEntry(&entry);
  }

  entry.path = std::move(path);
  entry.is_relative_path = !path_for_cache.empty();
  entry.last_modified_time = timestamp;

  // write the relative path to the cache if this is a relative scan
  if (cache_writer.IsOpen() &&
      !WriteEntryToCache(&entry, path_for_cache.empty() ? entry.path : path_for_cache, cache_writer)) [[unlikely]]
  {
    WARNING_LOG("Failed to write entry '{}' to cache", entry.path);
  }

  // don't add invalid entries to the list
  if (!entry.IsValid())
    return;

  lock.lock();

  // replace if present
  auto it = std::find_if(s_state.entries.begin(), s_state.entries.end(),
                         [&entry](const Entry& existing_entry) { return (existing_entry.path == entry.path); });
  if (it != s_state.entries.end())
    *it = std::move(entry);
  else
    s_state.entries.push_back(std::move(entry));

  lock.unlock();
}

bool GameList::RescanCustomAttributesForPath(const std::string& path, const INISettingsInterface& custom_attributes_ini)
{
  FILESYSTEM_STAT_DATA sd;
  if (!FileSystem::StatFile(path.c_str(), &sd))
    return false;

  {
    // cancel if excluded
    const std::vector<std::string> excluded_paths(Core::GetBaseStringListSetting(CONFIG_SECTION_NAME, "ExcludedPaths"));
    if (IsPathExcluded(excluded_paths, path))
      return false;
  }

  Entry entry;
  if (!PopulateEntryFromPath(path, &entry))
    return false;

  entry.path = path;
  entry.last_modified_time = sd.ModificationTime;

  const PlayedTimeMap played_time_map = LoadPlayedTimeMap();
  const auto iter = played_time_map.find(entry.serial);
  if (iter != played_time_map.end())
  {
    entry.last_played_time = iter->second.last_played_time;
    entry.total_played_time = iter->second.total_played_time;
  }

  // categories are shared with the current entries, so they can only be assigned under the lock
  std::unique_lock lock(s_state.mutex);
  ApplyCustomAttributes(GetCustomPropertiesPath(entry.path), &entry, custom_attributes_ini, s_state.categories);

  // replace if present, keeping where it was found
  auto it = std::find_if(s_state.entries.begin(), s_state.entries.end(),
                         [&entry](const Entry& existing_entry) { return (existing_entry.path == entry.path); });
  if (it != s_state.entries.end())
  {
    entry.is_relative_path = it->is_relative_path;
    *it = std::move(entry);
  }
  else
    it = s_state.entries.insert(s_state.entries.end(), std::move(entry));

  NotifyHostOfEntryChange(&(*it));
  RefreshDiscSetEntries();
  return true;
}

void GameList::NotifyHostOfEntryChange(const Entry* entry)
{
  const u32 index = static_cast<u32>(std::distance(const_cast<const Entry*>(s_state.entries.data()), entry));
  Host::OnGameListEntriesChanged(std::span<const u32>(&index, 1));
}

void GameList::ApplyCustomAttributes(const std::string& path, Entry* entry,
                                     const INISettingsInterface& custom_attributes_ini, CategoryList& categories)
{
  std::string temp_path;
  const std::string& section = GetCustomPropertiesSection(path, &temp_path);

  std::optional<std::string> custom_title = custom_attributes_ini.GetOptionalStringValue(section.c_str(), "Title");
  if (custom_title.has_value())
  {
    entry->title = std::move(custom_title.value());
    entry->has_custom_title = true;
  }

  std::optional<std::string> custom_serial = custom_attributes_ini.GetOptionalStringValue(section.c_str(), "Serial");
  if (custom_serial.has_value())
    SetCustomSerialOnEntry(entry, std::move(custom_serial.value()), false);

  const std::optional<SmallString> custom_region_str =
    custom_attributes_ini.GetOptionalSmallStringValue(section.c_str(), "Region");
  if (custom_region_str.has_value())
  {
    const std::optional<DiscRegion> custom_region = Settings::ParseDiscRegionName(custom_region_str.value());
    if (custom_region.has_value())
    {
      entry->region = custom_region.value();
      entry->has_custom_region = true;
    }
    else
    {
      WARNING_LOG("Invalid region '{}' in custom attributes for '{}'", custom_region_str.value(), path);
    }
  }
  const std::optional<TinyString> custom_language_str =
    custom_attributes_ini.GetOptionalTinyStringValue(section.c_str(), "Language");
  if (custom_language_str.has_value())
  {
    const std::optional<GameDatabase::Language> custom_region =
      GameDatabase::ParseLanguageName(custom_language_str.value());
    if (custom_region.has_value())
    {
      entry->custom_language = custom_region.value();
    }
    else
    {
      WARNING_LOG("Invalid language '{}' in custom attributes for '{}'", custom_language_str.value(), path);
    }
  }

  for (const std::string& category_name :
       custom_attributes_ini.GetStringList(section.c_str(), CUSTOM_PROPERTIES_CATEGORY_KEY))
  {
    if (category_name.empty())
      continue;

    const std::optional<u32> category = GetOrAddCategory(categories, category_name);
    if (category.has_value())
      entry->categories |= (static_cast<u64>(1) << category.value());
    else
      WARNING_LOG("Too many categories, ignoring '{}' for '{}'", category_name, path);
  }
}

std::optional<u32> GameList::GetOrAddCategory(CategoryList& categories, std::string_view name)
{
  const auto it = std::ranges::find(categories, name);
  if (it != categories.end())
    return static_cast<u32>(std::distance(categories.begin(), it));

  if (categories.size() >= MAX_CATEGORIES)
    return std::nullopt;

  categories.emplace_back(name);
  return static_cast<u32>(categories.size() - 1);
}

void GameList::SetCustomSerialOnEntry(Entry* entry, std::string serial, bool update_played_time)
{
  entry->serial = std::move(serial);
  entry->has_custom_serial = true;

  // Toss away any previous title.
  if (!entry->has_custom_title)
    entry->title.clear();

  // Disc sets need to be reinitialized.
  entry->disc_set_index = -1;

  // Need to get new database entry.
  entry->dbentry = GameDatabase::GetEntryForSerial(entry->serial);
  if (entry->dbentry)
  {
    if (entry->dbentry->disc_set)
    {
      if (const std::optional<size_t> index = entry->dbentry->disc_set->GetDiscIndex(entry->serial); index.has_value())
        entry->disc_set_index = static_cast<s8>(index.value());
    }
  }
  else if (entry->title.empty())
  {
    // if we have a custom serial but no database entry, and no custom title, fall back to filename
    entry->title = Path::GetFileTitle(entry->path);
  }

  if (update_played_time)
  {
    // Annoyingly, we need to recompute the played time as well.
    const PlayedTimeMap played_time_map = LoadPlayedTimeMap();
    const auto it = played_time_map.find(entry->serial);
    if (it != played_time_map.end())
    {
      entry->last_played_time = it->second.last_played_time;
      entry->total_played_time = it->second.total_played_time;
    }
    else
    {
      entry->last_played_time = 0;
      entry->total_played_time = 0;
    }
  }
}

void GameList::PopulateEntryAchievements(Entry* entry, const Achievements::ProgressDatabase& achievements_progress)
{
  const Achievements::ProgressDatabase::Entry* aentry = achievements_progress.LookupHash(entry->achievements_hash);
  if (!aentry)
    return;

  entry->achievements_game_id = aentry->game_id;
  entry->num_achievements = Truncate16(aentry->num_achievements);
  entry->unlocked_achievements = aentry->num_achievements_unlocked;
  entry->unlocked_achievements_hc = aentry->num_hc_achievements_unlocked;
}

void GameList::UpdateAchievementData(std::span<const u8, 16> hash, u32 game_id, u32 num_achievements, u32 num_unlocked,
                                     u32 num_unlocked_hardcore)
{
  std::unique_lock lock(s_state.mutex);
  llvm::SmallVector<u32, 32> changed_indices;

  for (size_t i = 0; i < s_state.entries.size(); i++)
  {
    Entry& entry = s_state.entries[i];
    if (std::memcmp(entry.achievements_hash.data(), hash.data(), hash.size()) != 0 &&
        entry.achievements_game_id != game_id)
    {
      continue;
    }

    if (entry.achievements_game_id == game_id && entry.num_achievements == num_achievements &&
        entry.unlocked_achievements == num_unlocked && entry.unlocked_achievements_hc == num_unlocked_hardcore)
    {
      continue;
    }

    entry.achievements_game_id = game_id;
    entry.num_achievements = Truncate16(num_achievements);
    entry.unlocked_achievements = Truncate16(num_unlocked);
    entry.unlocked_achievements_hc = Truncate16(num_unlocked_hardcore);

    changed_indices.push_back(static_cast<u32>(i));
  }

  if (!changed_indices.empty())
    Host::OnGameListEntriesChanged(changed_indices);
}

void GameList::UpdateAllAchievementData()
{
  Achievements::ProgressDatabase achievements_progress;
  if (Achievements::HasSavedCredentials())
  {
    Error error;
    if (!achievements_progress.Load(&error))
      WARNING_LOG("Failed to load achievements progress: {}", error.GetDescription());
  }

  std::unique_lock lock(s_state.mutex);

  // this is pretty jank, but the frontend should collapse it into a single update
  std::vector<u32> changed_indices;
  for (size_t i = 0; i < s_state.entries.size(); i++)
  {
    Entry& entry = s_state.entries[i];
    if (!entry.IsDisc())
      continue;

    // Game ID is delibately not tested, because it has no effect on the UI.
    const u16 old_num_achievements = entry.num_achievements;
    const u16 old_unlocked_achievements = entry.unlocked_achievements;
    const u16 old_unlocked_achievements_hc = entry.unlocked_achievements_hc;
    PopulateEntryAchievements(&entry, achievements_progress);
    if (entry.num_achievements == old_num_achievements && entry.unlocked_achievements == old_unlocked_achievements &&
        entry.unlocked_achievements_hc == old_unlocked_achievements_hc)
    {
      // no update needed
      continue;
    }

    changed_indices.push_back(static_cast<u32>(i));
  }

  // and now the disc sets, messier :(
  for (size_t i = 0; i < s_state.entries.size(); i++)
  {
    Entry& entry = s_state.entries[i];
    if (!entry.IsDiscSet())
      continue;

    const Entry* any_entry = GetEntryBySerial(entry.serial);
    if (!any_entry)
      continue;

    if (entry.num_achievements != any_entry->num_achievements ||
        entry.unlocked_achievements != any_entry->unlocked_achievements ||
        entry.unlocked_achievements_hc != any_entry->unlocked_achievements_hc)
    {
      changed_indices.push_back(static_cast<u32>(i));
    }

    entry.achievements_game_id = any_entry->achievements_game_id;
    entry.num_achievements = any_entry->num_achievements;
    entry.unlocked_achievements = any_entry->unlocked_achievements;
    entry.unlocked_achievements_hc = any_entry->unlocked_achievements_hc;
  }

  if (!changed_indices.empty())
    Host::OnGameListEntriesChanged(changed_indices);
}

std::unique_lock<std::recursive_mutex> GameList::GetLock()
{
  return std::unique_lock(s_state.mutex);
}

std::span<const GameList::Entry> GameList::GetEntries()
{
  return s_state.entries;
}

const GameList::Entry* GameList::GetEntryByIndex(size_t index)
{
  return (index < s_state.entries.size()) ? &s_state.entries[index] : nullptr;
}

const GameList::Entry* GameList::GetEntryForPath(std::string_view path)
{
  return GetMutableEntryForPath(path);
}

GameList::Entry* GameList::GetMutableEntryForPath(std::string_view path)
{
  for (Entry& entry : s_state.entries)
  {
    // Use case-insensitive compare on Windows, since it's the same file.
#ifdef _WIN32
    if (StringUtil::EqualNoCase(entry.path, path))
      return &entry;
#else
    if (entry.path == path)
      return &entry;
#endif
  }

  return nullptr;
}

const GameList::Entry* GameList::GetEntryBySerial(std::string_view serial)
{
  const Entry* fallback_entry = nullptr;

  for (const Entry& entry : s_state.entries)
  {
    if (!entry.IsDiscSet() && entry.serial == serial)
    {
      // prefer actual discs
      if (!entry.IsDisc())
        fallback_entry = fallback_entry ? fallback_entry : &entry;
      else
        return &entry;
    }
  }

  return fallback_entry;
}

std::vector<const GameList::Entry*> GameList::GetDiscSetMembers(const GameDatabase::DiscSetEntry* dsentry,
                                                                bool sort_by_most_recent)
{
  Assert(dsentry);

  std::vector<const Entry*> ret;
  for (const Entry& entry : s_state.entries)
  {
    if (!entry.disc_set_member || !entry.dbentry || entry.dbentry->disc_set != dsentry)
      continue;

    ret.push_back(&entry);
  }

  if (sort_by_most_recent)
  {
    std::sort(ret.begin(), ret.end(), [](const Entry* lhs, const Entry* rhs) {
      if (lhs->last_played_time == rhs->last_played_time)
        return (lhs->disc_set_index < rhs->disc_set_index);
      else
        return (lhs->last_played_time > rhs->last_played_time);
    });
  }
  else
  {
    std::sort(ret.begin(), ret.end(),
              [](const Entry* lhs, const Entry* rhs) { return (lhs->disc_set_index < rhs->disc_set_index); });
  }

  return ret;
}

const GameList::Entry* GameList::GetFirstDiscSetMember(const GameDatabase::DiscSetEntry* dsentry)
{
  Assert(dsentry);

  for (const Entry& entry : s_state.entries)
  {
    if (!entry.disc_set_member || !entry.dbentry || entry.dbentry->disc_set != dsentry)
      continue;

    // Disc set should not have been created without the first disc being present.
    if (entry.disc_set_index == 0)
      return &entry;
  }

  return nullptr;
}

size_t GameList::GetEntryCount()
{
  return s_state.entries.size();
}

GameList::ScanDirectoryList GameList::GetScanDirectoryList(const SettingsInterface& si)
{
  ScanDirectoryList settings;

  {
    std::vector<std::string> dirs = si.GetStringList(CONFIG_SECTION_NAME, "Paths");
    std::vector<std::string> recursive_dirs = si.GetStringList(CONFIG_SECTION_NAME, "RecursivePaths");
    settings.directories.reserve(dirs.size() + recursive_dirs.size());
    for (std::string& dir : dirs)
      settings.directories.emplace_back(std::move(dir), false);
    for (std::string& dir : recursive_dirs)
    {
      auto it = std::ranges::find_if(settings.directories, [&dir](const auto& entry) { return entry.first == dir; });
      if (it != settings.directories.end())
        it->second = true; // mark as recursive
      else
        settings.directories.emplace_back(std::move(dir), true);
    }
  }

  settings.excluded_paths = si.GetStringList(CONFIG_SECTION_NAME, "ExcludedPaths");

  return settings;
}

void GameList::Refresh(const ScanDirectoryList& dirs, bool invalidate_cache, bool only_cache,
                       ProgressCallback* progress /* = nullptr */)
{
  std::unique_lock lock(s_state.mutex);
  Refresh(lock, dirs, invalidate_cache, only_cache, progress);
}

void GameList::Refresh(std::unique_lock<std::recursive_mutex>& lock, const ScanDirectoryList& dirs,
                       bool invalidate_cache, bool only_cache, ProgressCallback* progress)
{
  if (s_state.game_list_loaded == ListState::Loading)
  {
    // if another thread is loading, wait for them to finish
    while (s_state.game_list_loaded == ListState::Loading)
    {
      lock.unlock();
      Timer::NanoSleep(10000000); // 10ms
      lock.lock();
    }

    return;
  }

  s_state.game_list_loaded = ListState::Loading;

  Timer timer;

  if (!progress)
    progress = ProgressCallback::NullProgressCallback;

  CacheMap cache_map;
  Error error;
  FileSystem::LockedFile cache_file =
    FileSystem::OpenLockedFile(Path::Combine(EmuFolders::Cache, "gamelist.cache").c_str(), true, &error);
  if (!cache_file)
    ERROR_LOG("Failed to open game list cache: {}", error.GetDescription());
  else if (!LoadOrInitializeCache(cache_map, cache_file.get(), invalidate_cache))
    cache_file.reset();

  BinaryFileWriter cache_writer(cache_file.get());

  // don't delete the old entries, since the frontend might still access them
  std::vector<Entry> old_entries;
  old_entries.swap(s_state.entries);

  // category indices are reassigned by the scan, but the old entries still refer to the current names
  CategoryList categories = {FAVORITES_CATEGORY_NAME};

  // don't hold mutex while loading stuff
  lock.unlock();

  const PlayedTimeMap played_time = LoadPlayedTimeMap();
  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  custom_attributes_ini.Load();

  Achievements::ProgressDatabase achievements_progress;
  if (!achievements_progress.Load(&error))
    WARNING_LOG("Failed to load achievements progress: {}", error.GetDescription());

  if (!dirs.directories.empty())
  {
    progress->SetState(0, static_cast<u32>(dirs.directories.size()));

    // we manually count it here, because otherwise pop state updates it itself
    int directory_counter = 0;
    for (const auto& [dir, recursive] : dirs.directories)
    {
      if (progress->IsCancelled())
        break;

      ScanDirectory(lock, dir, recursive, only_cache, dirs.excluded_paths, cache_map, played_time,
                    custom_attributes_ini, categories, achievements_progress, cache_writer, progress);
      progress->SetProgressValue(++directory_counter);
    }
  }

  lock.lock();

  s_state.categories = std::move(categories);

  // merge multi-disc games
  CreateDiscSetEntries(lock, dirs.excluded_paths, played_time, custom_attributes_ini, s_state.categories);

  // all done
  s_state.game_list_loaded = ListState::Loaded;

  INFO_LOG("Finished game list refresh in {} ms", timer.GetTimeMilliseconds());
}

void GameList::EnsureLoaded(std::unique_lock<std::recursive_mutex>& lock)
{
  if (s_state.game_list_loaded == ListState::Loaded)
    return;

  // note: uses the base settings interface
  ScanDirectoryList dirs;
  {
    lock.unlock();
    const auto settings_lock = Core::GetSettingsLock();
    dirs = GetScanDirectoryList(*Core::GetBaseSettingsLayer());
    lock.lock();

    // list could get loaded in the meantime
    if (s_state.game_list_loaded == ListState::Loaded)
      return;
  }

  Refresh(lock, dirs, false, false, ProgressCallback::NullProgressCallback);
}

void GameList::RefreshDiscSetEntries()
{
  // disc sets should be at the end and all contiguous
  std::vector<u32> changed_indices;
  for (s32 i = static_cast<s32>(s_state.entries.size()) - 1; i >= 0; i--)
  {
    Entry& entry = s_state.entries[static_cast<size_t>(i)];
    if (entry.IsDiscSet())
    {
      changed_indices.push_back(static_cast<u32>(i));
      s_state.entries.erase(s_state.entries.begin() + static_cast<size_t>(i));
    }
    else
    {
      if (entry.disc_set_member)
      {
        entry.disc_set_member = false;
        changed_indices.push_back(static_cast<u32>(i));
      }
    }
  }

  const std::vector<std::string> excluded_paths(Core::GetBaseStringListSetting(CONFIG_SECTION_NAME, "ExcludedPaths"));
  const PlayedTimeMap played_time = LoadPlayedTimeMap();
  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  custom_attributes_ini.Load();

  std::unique_lock lock(s_state.mutex);
  CreateDiscSetEntries(lock, excluded_paths, played_time, custom_attributes_ini, s_state.categories);

  for (size_t i = 0; i < s_state.entries.size(); i++)
  {
    Entry& entry = s_state.entries[i];
    if (entry.IsDiscSet())
    {
      if (std::ranges::find(changed_indices, static_cast<u32>(i)) == changed_indices.end())
        changed_indices.push_back(static_cast<u32>(i));
    }
  }

  Host::OnGameListEntriesChanged(changed_indices);
}

GameList::EntryList GameList::TakeEntryList()
{
  EntryList ret = std::move(s_state.entries);
  s_state.entries = {};
  return ret;
}

void GameList::CreateDiscSetEntries(std::unique_lock<std::recursive_mutex>& lock,
                                    const std::vector<std::string>& excluded_paths,
                                    const PlayedTimeMap& played_time_map,
                                    const INISettingsInterface& custom_attributes_ini, CategoryList& categories)
{
  for (size_t i = 0; i < s_state.entries.size(); i++)
  {
    const Entry& entry = s_state.entries[i];

    // only first discs can create sets
    if (entry.type != EntryType::Disc || !entry.dbentry || entry.disc_set_member || entry.disc_set_index != 0)
      continue;

    // need at least two discs for a set
    const GameDatabase::DiscSetEntry* dsentry = entry.dbentry->disc_set;
    bool found_another_disc = false;
    for (const Entry& other_entry : s_state.entries)
    {
      if (other_entry.type != EntryType::Disc || other_entry.disc_set_member || !other_entry.dbentry ||
          other_entry.dbentry->disc_set != dsentry || other_entry.disc_set_index == entry.disc_set_index)
      {
        continue;
      }
      found_another_disc = true;
      break;
    }
    if (!found_another_disc)
    {
      DEV_LOG("Not creating disc set {}, only one disc found", dsentry->title);
      continue;
    }

    Entry set_entry;
    set_entry.dbentry = entry.dbentry;
    set_entry.type = EntryType::DiscSet;
    set_entry.region = entry.region;
    set_entry.path = entry.dbentry->disc_set->GetSaveTitle();
    set_entry.serial = entry.serial;
    set_entry.hash = entry.hash;
    set_entry.file_size = 0;
    set_entry.uncompressed_size = 0;
    set_entry.last_modified_time = entry.last_modified_time;
    set_entry.last_played_time = 0;
    set_entry.total_played_time = 0;
    set_entry.achievements_hash = entry.achievements_hash;
    set_entry.achievements_game_id = entry.achievements_game_id;
    set_entry.num_achievements = entry.num_achievements;
    set_entry.unlocked_achievements = entry.unlocked_achievements;
    set_entry.unlocked_achievements_hc = entry.unlocked_achievements_hc;

    // figure out play time for all discs, and sum it
    // we do this via lookups, rather than the other entries, because of duplicates
    for (const std::string_view& set_serial : dsentry->serials)
    {
      const auto it = played_time_map.find(set_serial);
      if (it == played_time_map.end())
        continue;

      set_entry.last_played_time =
        (set_entry.last_played_time == 0) ?
          it->second.last_played_time :
          ((it->second.last_played_time != 0) ? std::max(set_entry.last_played_time, it->second.last_played_time) :
                                                set_entry.last_played_time);
      set_entry.total_played_time += it->second.total_played_time;
    }

    // mark all discs for this set as part of it, so we don't try to add them again, and for filtering
    u32 num_parts = 0;
    for (Entry& other_entry : s_state.entries)
    {
      if (other_entry.type != EntryType::Disc || other_entry.disc_set_member || !other_entry.dbentry ||
          other_entry.dbentry->disc_set != dsentry)
      {
        continue;
      }

      DEV_LOG("Adding {} to disc set {}", Path::GetFileName(other_entry.path), dsentry->title);
      other_entry.disc_set_member = true;
      set_entry.last_modified_time = std::min(set_entry.last_modified_time, other_entry.last_modified_time);
      set_entry.file_size += other_entry.file_size;
      set_entry.uncompressed_size += other_entry.uncompressed_size;
      num_parts++;
    }

    DEV_LOG("Created disc set {} from {} entries", dsentry->title, num_parts);
    ApplyCustomAttributes(set_entry.path, &set_entry, custom_attributes_ini, categories);

    // we have to do the exclusion check at the end, because otherwise the individual discs get added
    if (!IsPathExcluded(excluded_paths, dsentry->title))
      s_state.entries.push_back(std::move(set_entry));
  }
}

std::string GameList::GetCoverImagePathForEntry(const Entry* entry)
{
  return GetCoverImagePath(entry->path, entry->serial, entry->GetSaveTitle(), entry->has_custom_title);
}

static std::string GetFullCoverPath(std::string_view title, std::string_view extension)
{
  std::string filename = fmt::format("{}.{}", title, extension);
  Path::SanitizeFileName(&filename);
  return Path::Combine(EmuFolders::Covers, filename);
}

std::string GameList::GetCoverImagePath(const std::string_view path, const std::string_view serial,
                                        const std::string_view title, bool is_custom_title)
{
  static constexpr const std::array extensions = {"jpg", "jpeg", "png", "webp"};
  std::string ret;

  const auto try_name = [&ret](std::string_view name) {
    for (const char* extension : extensions)
    {
      std::string cover_path = GetFullCoverPath(name, extension);
      if (FileSystem::FileExists(cover_path.c_str()))
      {
        ret = std::move(cover_path);
        return true;
      }
    }
    return false;
  };

  // Check the title first if this is a custom title
  if (is_custom_title && try_name(title))
    return ret;

  // Prioritize lookup by serial (Most specific)
  if (!serial.empty() && try_name(serial))
    return ret;

  // Try file title (for modded games or specific like above)
  const std::string_view file_title = Path::GetFileTitle(path);
  if (!file_title.empty() && (title != file_title || is_custom_title) && try_name(file_title))
    return ret;

  // Last resort, check the game title
  if (!title.empty() && !is_custom_title && try_name(title))
    return ret;

  return ret;
}

std::string GameList::GetNewCoverImagePathForEntry(const Entry* entry, const char* new_filename, bool use_serial)
{
  const char* extension = std::strrchr(new_filename, '.');
  if (!extension)
    return {};

  std::string existing_filename = GetCoverImagePathForEntry(entry);
  if (!existing_filename.empty())
  {
    std::string::size_type pos = existing_filename.rfind('.');
    if (pos != std::string::npos && existing_filename.compare(pos, std::strlen(extension), extension) == 0)
      return existing_filename;
  }

  // Check for illegal characters, use serial instead.
  std::string filename =
    fmt::format("{}{}", use_serial ? std::string_view(entry->serial) : entry->GetSaveTitle(), extension);
  if (!Path::IsFileNameValid(filename))
    filename = fmt::format("{}{}", entry->serial, extension);

  return Path::Combine(EmuFolders::Covers, Path::SanitizeFileName(filename));
}

std::string GameList::GetPlayedTimePath()
{
  return Path::Combine(EmuFolders::DataRoot, "playtime.dat");
}

bool GameList::ParsePlayedTimeLine(char* line, std::string_view& serial, PlayedTimeEntry& entry)
{
  size_t len = std::strlen(line);
  if (len != (PLAYED_TIME_LINE_LENGTH + 1)) // \n
  {
    WARNING_LOG("Malformed line: '{}'", line);
    return false;
  }

  const std::string_view serial_tok(StringUtil::StripWhitespace(std::string_view(line, PLAYED_TIME_SERIAL_LENGTH)));
  const std::string_view total_played_time_tok(
    StringUtil::StripWhitespace(std::string_view(line + PLAYED_TIME_SERIAL_LENGTH + 1, PLAYED_TIME_TOTAL_TIME_LENGTH)));
  const std::string_view last_played_time_tok(StringUtil::StripWhitespace(std::string_view(
    line + PLAYED_TIME_SERIAL_LENGTH + 1 + PLAYED_TIME_TOTAL_TIME_LENGTH + 1, PLAYED_TIME_LAST_TIME_LENGTH)));

  const std::optional<u64> total_played_time(StringUtil::FromCharsExact<u64>(total_played_time_tok));
  const std::optional<u64> last_played_time(StringUtil::FromCharsExact<u64>(last_played_time_tok));
  if (serial_tok.empty() || !last_played_time.has_value() || !total_played_time.has_value())
  {
    WARNING_LOG("Malformed line: '{}'", line);
    return false;
  }

  serial = serial_tok;
  entry.last_played_time = static_cast<std::time_t>(last_played_time.value());
  entry.total_played_time = static_cast<std::time_t>(total_played_time.value());
  return true;
}

std::string GameList::MakePlayedTimeLine(std::string_view serial, const PlayedTimeEntry& entry)
{
  return fmt::format("{:<{}} {:<{}} {:<{}}\n", serial, static_cast<unsigned>(PLAYED_TIME_SERIAL_LENGTH),
                     entry.total_played_time, static_cast<unsigned>(PLAYED_TIME_TOTAL_TIME_LENGTH),
                     entry.last_played_time, static_cast<unsigned>(PLAYED_TIME_LAST_TIME_LENGTH));
}

GameList::PlayedTimeMap GameList::LoadPlayedTimeMap()
{
  PlayedTimeMap ret;

  Error error;
  FileSystem::LockedFile fp = FileSystem::OpenLockedFile(GetPlayedTimePath().c_str(), false, &error);
  if (!fp)
  {
    ERROR_LOG("Failed to load played time map: {}", error.GetDescription());
    return ret;
  }

  char line[256];
  while (std::fgets(line, sizeof(line), fp.get()))
  {
    std::string_view serial;
    PlayedTimeEntry entry;
    if (!ParsePlayedTimeLine(line, serial, entry))
      continue;

    if (ret.find(serial) != ret.end())
    {
      WARNING_LOG("Duplicate entry: '{}'", serial);
      continue;
    }

    ret.emplace(std::string(serial), entry);
  }

  return ret;
}

GameList::PlayedTimeEntry GameList::UpdatePlayedTimeFile(const std::string_view serial, std::time_t last_time,
                                                         std::time_t add_time)
{
  const PlayedTimeEntry new_entry{last_time, add_time};

  Error error;
  FileSystem::LockedFile fp = FileSystem::OpenLockedFile(GetPlayedTimePath().c_str(), true, &error);
  if (!fp)
  {
    ERROR_LOG("Failed to open played time map for update: {}", error.GetDescription());
    return new_entry;
  }

  for (;;)
  {
    char line[256];
    const s64 line_pos = FileSystem::FTell64(fp.get());
    if (!std::fgets(line, sizeof(line), fp.get()))
      break;

    std::string_view line_serial;
    PlayedTimeEntry line_entry;
    if (!ParsePlayedTimeLine(line, line_serial, line_entry))
      continue;

    if (line_serial != serial)
      continue;

    // found it!
    line_entry.last_played_time = (last_time != 0) ? last_time : 0;
    line_entry.total_played_time = (last_time != 0) ? (line_entry.total_played_time + add_time) : 0;

    const std::string new_line = MakePlayedTimeLine(serial, line_entry);
    if (FileSystem::FSeek64(fp.get(), line_pos, SEEK_SET) != 0 ||
        std::fwrite(new_line.data(), new_line.length(), 1, fp.get()) != 1)
    {
      ERROR_LOG("Failed to update '{}' in played time map.", serial);
    }

    return line_entry;
  }

  if (last_time != 0)
  {
    // new entry.
    const std::string new_line = MakePlayedTimeLine(serial, new_entry);
    if (FileSystem::FSeek64(fp.get(), 0, SEEK_END) != 0 ||
        std::fwrite(new_line.data(), new_line.length(), 1, fp.get()) != 1)
    {
      ERROR_LOG("Failed to append '{}' to played time map.", serial);
    }
  }

  return new_entry;
}

void GameList::AddPlayedTimeForSerial(const std::string& serial, std::time_t last_time, std::time_t add_time)
{
  if (serial.empty())
    return;

  const PlayedTimeEntry pt = UpdatePlayedTimeFile(serial, last_time, add_time);
  VERBOSE_LOG("Add {} seconds play time to {} -> now {}", static_cast<unsigned>(add_time), serial.c_str(),
              static_cast<unsigned>(pt.total_played_time));

  std::unique_lock lock(s_state.mutex);
  const GameDatabase::Entry* dbentry = GameDatabase::GetEntryForSerial(serial);
  llvm::SmallVector<u32, 32> changed_indices;

  for (size_t i = 0; i < s_state.entries.size(); i++)
  {
    Entry& entry = s_state.entries[i];
    if (entry.IsDisc())
    {
      if (entry.serial != serial)
        continue;

      entry.last_played_time = pt.last_played_time;
      entry.total_played_time = pt.total_played_time;
      changed_indices.push_back(static_cast<u32>(i));
    }
    else if (entry.IsDiscSet())
    {
      if (!dbentry || entry.dbentry->disc_set != dbentry->disc_set)
        continue;

      // have to add here, because other discs are already included in the sum
      entry.last_played_time = pt.last_played_time;
      entry.total_played_time += add_time;
      changed_indices.push_back(static_cast<u32>(i));
    }
  }

  if (!changed_indices.empty())
    Host::OnGameListEntriesChanged(changed_indices);
}

void GameList::ClearPlayedTimeForSerial(const std::string& serial)
{
  if (serial.empty())
    return;

  UpdatePlayedTimeFile(serial, 0, 0);

  std::unique_lock lock(s_state.mutex);
  for (GameList::Entry& entry : s_state.entries)
  {
    if (entry.serial != serial)
      continue;

    entry.last_played_time = 0;
    entry.total_played_time = 0;
  }
}

void GameList::ClearPlayedTimeForEntry(const GameList::Entry* entry)
{
  std::unique_lock lock(s_state.mutex);
  llvm::SmallVector<std::string_view, 8> serials;

  if (entry->IsDiscSet())
  {
    for (const GameList::Entry* member : GetDiscSetMembers(entry->dbentry->disc_set))
    {
      if (!member->serial.empty())
      {
        if (std::ranges::find(serials, member->serial) == serials.end())
          serials.emplace_back(member->serial);
      }
    }
  }
  else if (!entry->serial.empty())
  {
    serials.emplace_back(entry->serial);
  }

  for (const auto& serial : serials)
  {
    VERBOSE_LOG("Resetting played time for {}", serial);
    UpdatePlayedTimeFile(serial, 0, 0);
  }

  for (GameList::Entry& list_entry : s_state.entries)
  {
    if (std::ranges::find(serials, list_entry.serial) == serials.end())
      continue;

    list_entry.last_played_time = 0;
    list_entry.total_played_time = 0;
  }
}

std::time_t GameList::GetCachedPlayedTimeForSerial(const std::string& serial)
{
  if (serial.empty())
    return 0;

  std::unique_lock lock(s_state.mutex);
  for (GameList::Entry& entry : s_state.entries)
  {
    if (entry.serial == serial)
      return entry.total_played_time;
  }

  return 0;
}

std::vector<std::pair<std::string_view, const GameList::Entry*>>
GameList::GetEntriesInDiscSet(const GameDatabase::DiscSetEntry* dsentry, bool localized_titles)
{
  std::vector<std::pair<std::string_view, const GameList::Entry*>> ret;
  ret.reserve(dsentry->serials.size());

  for (const std::string_view& serial : dsentry->serials)
  {
    const Entry* matching_entry = nullptr;
    bool has_multiple_entries = false;

    for (const Entry& entry : s_state.entries)
    {
      if (entry.IsDiscSet() || entry.serial != serial)
        continue;

      if (!matching_entry)
        matching_entry = &entry;
      else
        has_multiple_entries = true;
    }

    if (!matching_entry)
      continue;

    if (!has_multiple_entries)
    {
      ret.emplace_back(matching_entry->GetDisplayTitle(localized_titles), matching_entry);
      continue;
    }

    // Have to add all matching files.
    for (const Entry& entry : s_state.entries)
    {
      if (entry.IsDiscSet() || entry.serial != serial)
        continue;

      ret.emplace_back(Path::GetFileName(entry.path), &entry);
    }
  }

  return ret;
}

bool GameList::DownloadCovers(const std::vector<std::string>& url_templates, bool use_serial,
                              ProgressCallback* progress, Error* error,
                              MoveOnlyFunction<void(const Entry*, std::string)> save_callback)
{
  if (!progress)
    progress = ProgressCallback::NullProgressCallback;

  bool has_title = false;
  bool has_localized_title = false;
  bool has_save_title = false;
  bool has_file_title = false;
  bool has_serial = false;
  for (const std::string& url_template : url_templates)
  {
    if (!has_title && url_template.find("${title}") != std::string::npos)
      has_title = true;
    if (!has_title && url_template.find("${localizedtitle}") != std::string::npos)
      has_localized_title = true;
    if (!has_title && url_template.find("${savetitle}") != std::string::npos)
      has_save_title = true;
    if (!has_file_title && url_template.find("${filetitle}") != std::string::npos)
      has_file_title = true;
    if (!has_serial && url_template.find("${serial}") != std::string::npos)
      has_serial = true;
  }
  if (!has_title && !has_localized_title && !has_save_title && !has_file_title && !has_serial)
  {
    Error::SetStringView(error,
                         TRANSLATE_SV("GameList", "URL template must contain at least one of ${title}, "
                                                  "${localizedtitle}, ${savetitle}, ${filetitle}, or ${serial}."));
    return false;
  }

  std::vector<std::pair<std::string, std::string>> download_urls;
  {
    std::unique_lock lock(s_state.mutex);
    for (const GameList::Entry& entry : s_state.entries)
    {
      const std::string existing_path(GetCoverImagePathForEntry(&entry));
      if (!existing_path.empty())
        continue;

      for (const std::string& url_template : url_templates)
      {
        std::string url(url_template);
        if (has_title)
          StringUtil::ReplaceAll(&url, "${title}", Path::URLEncode(entry.GetDisplayTitle(false)));
        if (has_localized_title)
          StringUtil::ReplaceAll(&url, "${localizedtitle}", Path::URLEncode(entry.GetDisplayTitle(true)));
        if (has_save_title)
          StringUtil::ReplaceAll(&url, "${savetitle}", Path::URLEncode(entry.GetSaveTitle()));
        if (has_file_title)
          StringUtil::ReplaceAll(&url, "${filetitle}", Path::URLEncode(Path::GetFileTitle(entry.path)));
        if (has_serial)
          StringUtil::ReplaceAll(&url, "${serial}", Path::URLEncode(entry.serial));

        download_urls.emplace_back(entry.path, std::move(url));
      }
    }
  }
  if (download_urls.empty())
  {
    Error::SetStringView(error, TRANSLATE_SV("GameList", "No URLs to download enumerated."));
    return false;
  }

  progress->SetCancellable(true);
  progress->SetState(0, static_cast<u32>(download_urls.size()));

  // Request callbacks can still be running on another thread after we return, so they can't reference our locals.
  const auto shared_save_callback =
    std::make_shared<MoveOnlyFunction<void(const Entry*, std::string)>>(std::move(save_callback));

  for (auto& [entry_path, url] : download_urls)
  {
    if (progress->IsCancelled())
      break;

    // make sure it didn't get done already
    {
      std::unique_lock lock(s_state.mutex);
      const GameList::Entry* entry = GetEntryForPath(entry_path);
      if (!entry || !GetCoverImagePathForEntry(entry).empty())
      {
        progress->IncrementProgressValue();
        continue;
      }

      progress->SetStatusText(entry->GetDisplayTitle(true));
    }

    // we could actually do a few in parallel here...
    // TODO: if we do, need to make sure to not write the same file at the same time, and to update progress correctly.
    std::string filename = Path::URLDecode(url);
    HTTPDownloader::CreateRequest(
      std::move(url), &s_state,
      [use_serial, shared_save_callback, entry_path = std::move(entry_path),
       filename = std::move(filename)](s32 status_code, std::string_view error_message, std::string_view content_type,
                                       HTTPDownloader::RequestData data) {
        if (status_code != HTTPDownloader::HTTP_STATUS_OK || data.empty())
        {
          ERROR_LOG("Download for {} failed: {}", Path::GetFileName(filename), error_message);
          return;
        }

        std::unique_lock lock(s_state.mutex);
        const GameList::Entry* entry = GetEntryForPath(entry_path);
        if (!entry || !GetCoverImagePathForEntry(entry).empty())
          return;

        // prefer the content type from the response for the extension
        // otherwise, if it's missing, and the request didn't have an extension.. fall back to jpegs.
        const std::string_view content_type_extension(HTTPDownloader::GetExtensionForContentType(content_type));
        std::string template_filename;

        // don't treat the domain name as an extension..
        const std::string::size_type last_slash = filename.find('/');
        const std::string::size_type last_dot = filename.find('.');
        if (!content_type_extension.empty())
          template_filename = fmt::format("cover.{}", content_type_extension);
        else if (last_slash != std::string::npos && last_dot != std::string::npos && last_dot > last_slash)
          template_filename = Path::GetFileName(filename);
        else
          template_filename = "cover.jpg";

        std::string write_path(GetNewCoverImagePathForEntry(entry, template_filename.c_str(), use_serial));
        if (write_path.empty())
          return;

        if (FileSystem::WriteBinaryFile(write_path.c_str(), data.data(), data.size()) && *shared_save_callback)
          (*shared_save_callback)(entry, std::move(write_path));
      });
    HTTPDownloader::WaitForAllRequestsFromOwner(&s_state);
    progress->IncrementProgressValue();
  }

  return true;
}

std::string GameList::GetCustomPropertiesFile()
{
  return Path::Combine(EmuFolders::DataRoot, "custom_properties.ini");
}

std::string GameList::GetCustomPropertiesPath(const std::string& path)
{
  // Entries from relative scan directories are read with the relative path when scanning, as in the cache, so their
  // properties are kept if the data root is moved. Scan directories are made relative in the same way.
  const auto lock = GetLock();
  const Entry* entry = GetEntryForPath(path);
  if (!entry || !entry->is_relative_path)
    return path;

  return Path::MakeRelative(path, EmuFolders::DataRoot);
}

const std::string& GameList::GetCustomPropertiesSection(const std::string& path, std::string* temp_path)
{
  // pretty much everything is fine in an ini section, except for square brackets.
  if (path.find_first_of("[]") == std::string::npos)
    return path;

  // otherwise, URLencode it
  return (*temp_path = Path::URLEncode(path));
}

bool GameList::PutCustomPropertiesField(INISettingsInterface& ini, const std::string& path, const char* field,
                                        std::string_view value)
{
  ini.Load();

  const std::string properties_path = GetCustomPropertiesPath(path);
  std::string temp_path;
  const std::string& section = GetCustomPropertiesSection(properties_path, &temp_path);

  if (!value.empty())
  {
    ini.SetStringValue(section.c_str(), field, value);
  }
  else
  {
    ini.DeleteValue(section.c_str(), field);
    ini.RemoveEmptySections();
  }

  Error error;
  if (!ini.Save(&error))
  {
    ERROR_LOG("Failed to save custom attributes: {}", error.GetDescription());
    return false;
  }

  return true;
}

bool GameList::SaveCustomTitleForPath(const std::string& path, const std::string& custom_title)
{
  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  if (!PutCustomPropertiesField(custom_attributes_ini, path, "Title", custom_title))
    return false;

  // Can skip the rescan and just update the value directly.
  auto lock = GetLock();
  Entry* entry = GetMutableEntryForPath(path);
  if (entry)
  {
    if (!custom_title.empty())
    {
      entry->title = custom_title;
      entry->has_custom_title = true;
      NotifyHostOfEntryChange(entry);
      return true;
    }
    else
    {
      // Can pull it from the db? Applies to both discs + disc sets.
      if (entry->dbentry)
      {
        entry->title = {};
        entry->has_custom_title = false;
        NotifyHostOfEntryChange(entry);
        return true;
      }
    }
  }

  // Let the cache update by rescanning. Only need to do this on deletion, to get the original value.
  RescanCustomAttributesForPath(path, custom_attributes_ini);
  return true;
}

bool GameList::SaveCustomSerialForPath(const std::string& path, const std::string& custom_serial)
{
  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  if (!PutCustomPropertiesField(custom_attributes_ini, path, "Serial", custom_serial.c_str()))
    return false;

  // Can skip the rescan and just update the value directly.
  if (!custom_serial.empty())
  {
    auto lock = GetLock();
    Entry* entry = GetMutableEntryForPath(path);
    if (entry)
    {
      SetCustomSerialOnEntry(entry, custom_serial, true);
      NotifyHostOfEntryChange(entry);
      RefreshDiscSetEntries();
    }

    return true;
  }

  // Let the cache update by rescanning. Only need to do this on deletion, to get the original value.
  RescanCustomAttributesForPath(path, custom_attributes_ini);
  return true;
}

bool GameList::SaveCustomRegionForPath(const std::string& path, const std::optional<DiscRegion> custom_region)
{
  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  if (!PutCustomPropertiesField(custom_attributes_ini, path, "Region",
                                custom_region.has_value() ? Settings::GetDiscRegionName(custom_region.value()) :
                                                            std::string_view()))
  {
    return false;
  }

  if (custom_region.has_value())
  {
    // Can skip the rescan and just update the value directly.
    auto lock = GetLock();
    Entry* entry = GetMutableEntryForPath(path);
    if (entry)
    {
      entry->region = custom_region.value();
      entry->has_custom_region = true;
      NotifyHostOfEntryChange(entry);
    }
  }
  else
  {
    // Let the cache update by rescanning. Only need to do this on deletion, to get the original value.
    RescanCustomAttributesForPath(path, custom_attributes_ini);
  }

  return true;
}

bool GameList::SaveCustomLanguageForPath(const std::string& path,
                                         const std::optional<GameDatabase::Language> custom_language)
{
  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  if (!PutCustomPropertiesField(custom_attributes_ini, path, "Language",
                                custom_language.has_value() ? GameDatabase::GetLanguageName(custom_language.value()) :
                                                              std::string_view()))
  {
    return false;
  }

  // Don't need to rescan, since there's no original value to restore.
  auto lock = GetLock();
  Entry* entry = GetMutableEntryForPath(path);
  if (entry)
  {
    entry->custom_language = custom_language.value_or(GameDatabase::Language::MaxCount);
    NotifyHostOfEntryChange(entry);
  }

  return true;
}

std::optional<DiscRegion> GameList::GetCustomRegionForPath(const std::string_view path)
{
  const GameList::Entry* entry = GetEntryForPath(path);
  if (entry && entry->has_custom_region)
    return entry->region;
  else
    return std::nullopt;
}

bool GameList::PutCustomPropertiesListItem(INISettingsInterface& ini, const std::string& path, const char* field,
                                           const char* value, bool add)
{
  ini.Load();

  const std::string properties_path = GetCustomPropertiesPath(path);
  std::string temp_path;
  const std::string& section = GetCustomPropertiesSection(properties_path, &temp_path);

  if (add)
  {
    ini.AddToStringList(section.c_str(), field, value);
  }
  else
  {
    ini.RemoveFromStringList(section.c_str(), field, value);
    ini.RemoveEmptySections();
  }

  Error error;
  if (!ini.Save(&error))
  {
    ERROR_LOG("Failed to save custom attributes: {}", error.GetDescription());
    return false;
  }

  return true;
}

bool GameList::SetCategoryForPath(const std::string& path, u32 category, bool member)
{
  std::string category_name;
  {
    const auto lock = GetLock();
    if (category >= s_state.categories.size())
      return false;

    category_name = s_state.categories[category];
  }

  INISettingsInterface custom_attributes_ini(GetCustomPropertiesFile());
  if (!PutCustomPropertiesListItem(custom_attributes_ini, path, CUSTOM_PROPERTIES_CATEGORY_KEY, category_name.c_str(),
                                   member))
  {
    return false;
  }

  // Don't need to rescan, since categories only come from the custom properties. A refresh in the meantime may have
  // reassigned the index, but it will have read the updated file as well.
  const auto lock = GetLock();
  Entry* entry = GetMutableEntryForPath(path);
  if (entry && category < s_state.categories.size() && s_state.categories[category] == category_name)
  {
    const u64 bit = static_cast<u64>(1) << category;
    entry->categories = member ? (entry->categories | bit) : (entry->categories & ~bit);
    NotifyHostOfEntryChange(entry);
  }

  return true;
}

bool GameList::SetCategoryForPath(const std::string& path, std::string_view category_name, bool member)
{
  std::optional<u32> category;
  {
    const auto lock = GetLock();
    category = GetOrAddCategory(s_state.categories, category_name);
  }

  if (!category.has_value())
  {
    ERROR_LOG("Too many categories, cannot add '{}'", category_name);
    return false;
  }

  return SetCategoryForPath(path, category.value(), member);
}

const std::vector<std::string>& GameList::GetCategoryNames()
{
  return s_state.categories;
}

std::string GameList::GetCategoryDisplayName(u32 category)
{
  if (category == FAVORITES_CATEGORY)
    return TRANSLATE_STR("GameList", "Favorites");

  return (category < s_state.categories.size()) ? s_state.categories[category] : std::string();
}

static constexpr const char MEMCARD_TIMESTAMP_CACHE_SIGNATURE[] = {'M', 'C', 'D', 'I', 'C', 'N', '0', '3'};

std::string GameList::GetMemcardTimestampCachePath()
{
  return Path::Combine(EmuFolders::Cache, "memcard_icons.cache");
}

void GameList::LoadMemcardTimestampCache()
{
  Error error;
  FileSystem::LockedFile fp = FileSystem::OpenLockedFile(GetMemcardTimestampCachePath().c_str(), false, &error);
  if (!fp)
  {
    ERROR_LOG("Failed to open memory card cache for read: {}", error.GetDescription());
    return;
  }

  const s64 file_size = FileSystem::FSize64(fp.get());
  if (file_size < static_cast<s64>(sizeof(MEMCARD_TIMESTAMP_CACHE_SIGNATURE)))
    return;

  const size_t count =
    (static_cast<size_t>(file_size) - sizeof(MEMCARD_TIMESTAMP_CACHE_SIGNATURE)) / sizeof(MemcardTimestampCacheEntry);
  if (count <= 0)
    return;

  char signature[sizeof(MEMCARD_TIMESTAMP_CACHE_SIGNATURE)];
  if (std::fread(signature, sizeof(signature), 1, fp.get()) != 1 ||
      std::memcmp(signature, MEMCARD_TIMESTAMP_CACHE_SIGNATURE, sizeof(signature)) != 0)
  {
    return;
  }

  s_state.memcard_timestamp_cache_entries.resize(static_cast<size_t>(count));
  if (std::fread(s_state.memcard_timestamp_cache_entries.data(), sizeof(MemcardTimestampCacheEntry),
                 s_state.memcard_timestamp_cache_entries.size(),
                 fp.get()) != s_state.memcard_timestamp_cache_entries.size())
  {
    s_state.memcard_timestamp_cache_entries = {};
    return;
  }

  // Just in case.
  for (MemcardTimestampCacheEntry& entry : s_state.memcard_timestamp_cache_entries)
    entry.serial[sizeof(entry.serial) - 1] = 0;
}

std::string GameList::GetGameIconPath(const GameList::Entry* entry, IconSource source)
{
  if (source == IconSource::None)
  {
    return {};
  }
  else if (source == IconSource::Cover)
  {
    return GetCoverImagePathForEntry(entry);
  }
  else if (source == IconSource::Achievements)
  {
    return (entry->achievements_game_id != 0) ? Achievements::GetGameBadgeURL(entry->achievements_game_id) :
                                                std::string();
  }

  // Automatic uses memory card icon -> achievement icon -> none. Memory card branch is also here.
  if (!entry->serial.empty())
  {
    // might exist already, or the user used a custom icon
    std::string ret = Path::Combine(EmuFolders::GameIcons, TinyString::from_format("{}.png", entry->serial));
    if (FileSystem::FileExists(ret.c_str()))
      return ret;

    ret = ExtractMemoryCardIcon(entry->has_custom_title ? std::string_view(entry->title) : std::string_view(),
                                entry->serial, entry->path);
    if (!ret.empty())
      return ret;

    // Discs in a set share the same memory card, so use the first disc's icon if it has already been extracted.
    if (entry->dbentry && entry->dbentry->disc_set)
    {
      const std::string_view first_serial = entry->dbentry->disc_set->GetFirstSerial();
      if (first_serial != entry->serial)
      {
        ret = Path::Combine(EmuFolders::GameIcons, TinyString::from_format("{}.png", first_serial));
        if (FileSystem::FileExists(ret.c_str()))
          return ret;
      }
    }
  }

  if (source == IconSource::MemoryCard || entry->achievements_game_id == 0)
    return {};

  return Achievements::GetGameBadgeURL(entry->achievements_game_id);
}

std::string GameList::ExtractMemoryCardIcon(std::string_view custom_title, std::string_view serial,
                                            std::string_view path)
{
  if (serial.empty())
    return {};

  MemoryCardType type;
  std::string memcard_path = System::GetGameMemoryCardPath(custom_title, serial, path, 0, &type);
  FILESYSTEM_STAT_DATA memcard_sd;
  if (memcard_path.empty() || type == MemoryCardType::Shared ||
      !FileSystem::StatFile(memcard_path.c_str(), &memcard_sd))
  {
    return {};
  }

  const s64 timestamp = memcard_sd.ModificationTime;
  TinyString index_serial;
  index_serial.assign(
    serial.substr(0, std::min<size_t>(serial.length(), MemcardTimestampCacheEntry::MAX_SERIAL_LENGTH - 1)));

  if (!s_state.memcard_timestamp_cache_loaded)
  {
    s_state.memcard_timestamp_cache_loaded = true;
    LoadMemcardTimestampCache();
  }

  MemcardTimestampCacheEntry* cache_entry = nullptr;
  for (MemcardTimestampCacheEntry& it : s_state.memcard_timestamp_cache_entries)
  {
    if (StringUtil::EqualNoCase(index_serial, it.serial))
    {
      // user might've deleted the file, so re-extract it if so
      // otherwise, card hasn't changed, still no icon
      if (it.memcard_timestamp == timestamp && !it.icon_was_extracted)
        return {};

      cache_entry = &it;
      break;
    }
  }

  if (!cache_entry)
  {
    cache_entry = &s_state.memcard_timestamp_cache_entries.emplace_back();
    std::memset(cache_entry, 0, sizeof(MemcardTimestampCacheEntry));
  }

  cache_entry->memcard_timestamp = timestamp;
  cache_entry->icon_was_extracted = false;
  StringUtil::Strlcpy(cache_entry->serial, index_serial.view(), sizeof(cache_entry->serial));

  // Try extracting an icon.
  std::string icon_path;
  Error error;
  std::unique_ptr<MemoryCardImage::DataArray> data = std::make_unique<MemoryCardImage::DataArray>();
  if (MemoryCardImage::LoadFromFile(data.get(), memcard_path.c_str(), &error))
  {
    std::vector<MemoryCardImage::FileInfo> files = MemoryCardImage::EnumerateFiles(*data.get(), false);
    if (!files.empty())
    {
      const MemoryCardImage::FileInfo& fi = files.front();
      if (!fi.icon_frames.empty())
      {
        icon_path = Path::Combine(EmuFolders::GameIcons, TinyString::from_format("{}.png", serial));
        INFO_LOG("Extracting memory card icon from {} ({}) to {}", fi.filename, Path::GetFileTitle(memcard_path),
                 Path::GetFileTitle(icon_path));

        static constexpr AnimatedImage::FrameDelay ICON_FRAME_DELAY = {1, 5}; // 200ms per frame
        AnimatedImage image(MemoryCardImage::ICON_WIDTH, MemoryCardImage::ICON_HEIGHT,
                            static_cast<u32>(fi.icon_frames.size()), ICON_FRAME_DELAY);
        for (size_t i = 0; i < fi.icon_frames.size(); i++)
          image.SetPixels(static_cast<u32>(i), fi.icon_frames[i].pixels, MemoryCardImage::ICON_WIDTH * sizeof(u32));

        cache_entry->icon_was_extracted =
          image.SaveToFile(icon_path.c_str(), AnimatedImage::DEFAULT_SAVE_QUALITY, &error);
        if (!cache_entry->icon_was_extracted)
        {
          ERROR_LOG("Failed to save memory card icon to {}: {}", Path::GetFileName(icon_path), error.GetDescription());
          icon_path = {};
        }
      }
    }
  }
  else
  {
    ERROR_LOG("Failed to load memory card '{}': {}", Path::GetFileName(memcard_path), error.GetDescription());
  }

  UpdateMemcardTimestampCache(*cache_entry);
  return icon_path;
}

bool GameList::UpdateMemcardTimestampCache(const MemcardTimestampCacheEntry& entry)
{
  Error error;
  FileSystem::LockedFile fp = FileSystem::OpenLockedFile(GetMemcardTimestampCachePath().c_str(), true, &error);
  if (!fp)
  {
    ERROR_LOG("Failed to open memory card cache for update: {}", error.GetDescription());
    return false;
  }

  // check signature, write it if it's non-existent or invalid
  char signature[sizeof(MEMCARD_TIMESTAMP_CACHE_SIGNATURE)];
  if (std::fread(signature, sizeof(signature), 1, fp.get()) != 1 ||
      std::memcmp(signature, MEMCARD_TIMESTAMP_CACHE_SIGNATURE, sizeof(signature)) != 0)
  {
    if (!FileSystem::FTruncate64(fp.get(), 0) || FileSystem::FSeek64(fp.get(), 0, SEEK_SET) != 0 ||
        std::fwrite(MEMCARD_TIMESTAMP_CACHE_SIGNATURE, sizeof(MEMCARD_TIMESTAMP_CACHE_SIGNATURE), 1, fp.get()) != 1)
    {
      return false;
    }
  }

  // need to seek to switch from read->write?
  s64 current_pos = sizeof(MEMCARD_TIMESTAMP_CACHE_SIGNATURE);
  if (FileSystem::FSeek64(fp.get(), current_pos, SEEK_SET) != 0)
    return false;

  for (;;)
  {
    MemcardTimestampCacheEntry existing_entry;
    if (std::fread(&existing_entry, sizeof(existing_entry), 1, fp.get()) != 1)
      break;

    existing_entry.serial[sizeof(existing_entry.serial) - 1] = 0;
    if (!StringUtil::EqualNoCase(existing_entry.serial, entry.serial))
    {
      current_pos += sizeof(existing_entry);
      continue;
    }

    // found it here, so overwrite
    return (FileSystem::FSeek64(fp.get(), current_pos, SEEK_SET) == 0 &&
            std::fwrite(&entry, sizeof(entry), 1, fp.get()) == 1);
  }

  if (FileSystem::FSeek64(fp.get(), current_pos, SEEK_SET) != 0)
    return false;

  // append it.
  return (std::fwrite(&entry, sizeof(entry), 1, fp.get()) == 1);
}

namespace GameList::GeneratedArtwork {

// Word characters are letters, digits and apostrophes. Titles have been converted from fullwidth forms, so ASCII is
// exact. Elsewhere, the punctuation and symbols that turn up in titles separate words, and everything else is a letter.
static bool IsWordCharacter(char32_t ch)
{
  if (ch < 0x80)
    return ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '\'');

  if (ch == 0x2019) // right single quotation mark, used as an apostrophe
    return true;

  // Latin-1 punctuation except superscript digits and fractions, ×, ÷, general punctuation, arrows/maths/shapes/
  // symbols (but not enclosed numbers like ①), CJK punctuation except 々, 〆 and 〇, and the katakana middle dot.
  return !((ch <= 0xBF && ch != 0xB2 && ch != 0xB3 && ch != 0xB9 && !(ch >= 0xBC && ch <= 0xBE)) || ch == 0xD7 ||
           ch == 0xF7 || (ch >= 0x2000 && ch <= 0x206F) || (ch >= 0x2190 && ch <= 0x245F) ||
           (ch >= 0x2500 && ch <= 0x2BFF) || (ch >= 0x3000 && ch <= 0x3004) || (ch >= 0x3008 && ch <= 0x303F) ||
           ch == 0x30FB);
}

// Case mapping for the letters that turn up in titles, ASCII and Latin-1.
static char32_t ToLower(char32_t ch)
{
  return ((ch >= 'A' && ch <= 'Z') || (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7)) ? (ch + 0x20) : ch;
}

static char32_t ToUpper(char32_t ch)
{
  return ((ch >= 'a' && ch <= 'z') || (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7)) ? (ch - 0x20) : ch;
}

// Removes leading and trailing whitespace and control characters.
static std::string_view TrimTitle(std::string_view str)
{
  while (!str.empty() && static_cast<u8>(str.front()) <= ' ')
    str.remove_prefix(1);
  while (!str.empty() && static_cast<u8>(str.back()) <= ' ')
    str.remove_suffix(1);
  return str;
}

// Returns a title with fullwidth forms converted to ASCII and without bracketed qualifiers such as "(Disc 1)" or
// "[USA]", or the whole converted title if nothing else is left. Removes matches of \s*[(\[][^)\]]*[)\]].
static std::string_view GetBaseTitle(std::string_view title, SmallStringBase& buffer)
{
  SmallString converted;
  for (size_t pos = 0; pos < title.size();)
  {
    char32_t ch;
    pos += StringUtil::DecodeUTF8(title, pos, &ch);

    char utf8[4];
    const size_t length = StringUtil::EncodeAndAppendUTF8(utf8, 0, sizeof(utf8), ShiftJIS::ConvertFullWidthToASCII(ch));
    converted.append(utf8, static_cast<u32>(length));
  }

  buffer.clear();
  for (size_t i = 0; i < converted.length(); i++)
  {
    if (converted[i] == '(' || converted[i] == '[')
    {
      if (const size_t close = converted.view().find_first_of(")]", i + 1); close != std::string_view::npos)
      {
        // The qualifier takes the whitespace before it with it.
        while (!buffer.empty() && (buffer.back() == ' ' || (buffer.back() >= '\t' && buffer.back() <= '\r')))
          buffer.pop_back();

        i = close;
        continue;
      }
    }

    buffer.append(converted[i]);
  }

  if (TrimTitle(buffer).empty())
    buffer.assign(converted);

  return TrimTitle(buffer);
}

// Converts a hue in degrees, and saturation and lightness from 0 to 1, to RGBA8, rounding each component.
static u32 HSLToColor(float h, float s, float l)
{
  const float c = (1.0f - std::abs(2.0f * l - 1.0f)) * s;
  const float m = l - 0.5f * c;
  const float x = c * (1.0f - std::abs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
  static constexpr auto component = [](float value) {
    return static_cast<u32>(std::clamp(static_cast<s32>(std::floor(255.0f * value + 0.5f)), 0, 255));
  };

  u32 r, g, b;
  switch (static_cast<s32>(h) / 60)
  {
    case 0:
      r = component(c + m), g = component(x + m), b = component(m);
      break;
    case 1:
      r = component(x + m), g = component(c + m), b = component(m);
      break;
    case 2:
      r = component(m), g = component(c + m), b = component(x + m);
      break;
    case 3:
      r = component(m), g = component(x + m), b = component(c + m);
      break;
    case 4:
      r = component(x + m), g = component(m), b = component(c + m);
      break;
    case 5:
    case 6:
      r = component(c + m), g = component(m), b = component(x + m);
      break;
    default:
      r = g = b = 0;
      break;
  }

  return r | (g << 8) | (b << 16) | 0xFF000000u;
}

} // namespace GameList::GeneratedArtwork

TinyString GameList::GeneratedArtwork::GetMonogram(std::string_view title)
{
  static constexpr std::array<std::string_view, 8> skipped_words = {"the", "a", "an", "of", "and", "to", "in", "on"};
  static constexpr std::array<std::pair<std::string_view, char>, 7> roman_numerals = {{
    {"II", '2'},
    {"III", '3'},
    {"IV", '4'},
    {"VI", '6'},
    {"VII", '7'},
    {"VIII", '8'},
    {"IX", '9'},
  }};

  SmallString buffer;
  const std::string_view base = GetBaseTitle(title, buffer);

  // Find the first two words that aren't minor words, falling back to the first two words if they all are.
  std::array<std::string_view, 2> significant_words, words;
  size_t num_significant_words = 0, num_words = 0;
  for (size_t pos = 0; pos < base.size() && num_significant_words < significant_words.size();)
  {
    char32_t ch;
    size_t length = StringUtil::DecodeUTF8(base, pos, &ch);
    if (!IsWordCharacter(ch))
    {
      pos += length;
      continue;
    }

    const size_t start = pos;
    while (pos < base.size() && IsWordCharacter(ch))
    {
      pos += length;
      if (pos < base.size())
        length = StringUtil::DecodeUTF8(base, pos, &ch);
    }

    const std::string_view word = base.substr(start, pos - start);
    if (num_words < words.size())
      words[num_words++] = word;
    if (std::none_of(skipped_words.begin(), skipped_words.end(),
                     [&word](std::string_view skipped) { return StringUtil::EqualNoCase(word, skipped); }))
    {
      significant_words[num_significant_words++] = word;
    }
  }
  if (num_significant_words == 0)
  {
    significant_words = words;
    num_significant_words = num_words;
  }

  TinyString ret;
  const auto append_upper = [&ret](char32_t ch) {
    char utf8[4];
    const size_t length = StringUtil::EncodeAndAppendUTF8(utf8, 0, sizeof(utf8), ToUpper(ch));
    ret.append(utf8, static_cast<u32>(length));
  };
  const auto append_first_character = [&append_upper](std::string_view word) {
    // Combining marks separate words, so the first code point is the first grapheme.
    char32_t ch;
    StringUtil::DecodeUTF8(word, 0, &ch);
    append_upper(ch);
  };

  if (num_significant_words == 0)
    return ret;

  append_first_character(significant_words[0]);
  if (num_significant_words > 1)
  {
    const std::string_view second = significant_words[1];
    if (std::all_of(second.begin(), second.end(), [](char ch) { return (ch >= '0' && ch <= '9'); }))
    {
      ret.append(second.substr(0, 2));
    }
    else if (const auto it = std::find_if(roman_numerals.begin(), roman_numerals.end(),
                                          [&second](const auto& numeral) { return numeral.first == second; });
             it != roman_numerals.end())
    {
      ret.append(it->second);
    }
    else
    {
      append_first_character(second);
    }
  }

  return ret;
}

std::pair<u32, u32> GameList::GeneratedArtwork::GetColors(std::string_view title)
{
  SmallString buffer;
  const std::string_view base = GetBaseTitle(title, buffer);

  // 31-multiplier string hash of the lowercase title, over UTF-16 code units. The hash is mixed, because similar
  // titles have similar hash codes.
  u32 hash = 0;
  for (size_t pos = 0; pos < base.size();)
  {
    char32_t ch;
    pos += StringUtil::DecodeUTF8(base, pos, &ch);
    ch = ToLower(ch);
    if (ch >= 0x10000)
    {
      hash = hash * 31 + (0xD800 + ((ch - 0x10000) >> 10));
      hash = hash * 31 + (0xDC00 + ((ch - 0x10000) & 0x3FF));
    }
    else
    {
      hash = hash * 31 + ch;
    }
  }

  // Saturation and lightness are fixed, so white text is readable on every hue.
  const u32 hue = ((hash * 0x9E3779B9u) >> 8) % 360;
  return std::make_pair(HSLToColor(static_cast<float>(hue), 0.55f, 0.42f),
                        HSLToColor(static_cast<float>((hue + 25) % 360), 0.60f, 0.28f));
}
