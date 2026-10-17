// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "game_database.h"
#include "types.h"

#include "util/cd_image.h"

#include "common/move_only_function.h"
#include "common/small_string.h"

#include <ctime>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

class ProgressCallback;
class SettingsInterface;

namespace GameList {
enum class EntryType : u8
{
  Disc,
  DiscSet,
  AudioCD,
  PSExe,
  Playlist,
  PSF,
  MaxCount
};

enum class Column : u8
{
  Type,
  Serial,
  Title,
  FileTitle,
  Developer,
  Publisher,
  Genre,
  Year,
  Players,
  TimePlayed,
  LastPlayed,
  FileSize,
  DataSize,
  Region,
  Achievements,
  Compatibilty,

  MaxCount,
};

/// Source of the per-game image shown in list views.
enum class IconSource : u8
{
  None,
  Automatic,
  Cover,
  MemoryCard,
  Achievements,

  MaxCount,
};

/// Categories are identified by their bit index in Entry::categories. The built-in favorites category is always
/// present at index 0, other indices are assigned to category names as they are found while scanning.
inline constexpr u32 FAVORITES_CATEGORY = 0;
inline constexpr u32 MAX_CATEGORIES = 64;

struct Entry
{
  Entry();
  ~Entry();

  EntryType type = EntryType::MaxCount;
  DiscRegion region = DiscRegion::Other;

  s8 disc_set_index = -1;
  bool disc_set_member = false;

  bool has_custom_title : 1 = false;
  bool has_custom_serial : 1 = false;
  bool has_custom_region : 1 = false;
  bool is_runtime_populated : 1 = false;
  GameDatabase::Language custom_language = GameDatabase::Language::MaxCount;

  u16 num_achievements = 0;

  std::string path;
  std::string serial;
  std::string title;

  const GameDatabase::Entry* dbentry = nullptr;

  u64 hash = 0;
  s64 file_size = 0;
  u64 uncompressed_size = 0;
  std::time_t last_modified_time = 0;
  std::time_t last_played_time = 0;
  std::time_t total_played_time = 0;

  u64 categories = 0;

  std::array<u8, 16> achievements_hash = {};
  u32 achievements_game_id = 0;
  u16 unlocked_achievements = 0;
  u16 unlocked_achievements_hc = 0;

  std::string_view GetDisplayTitle(bool localized) const;

  std::string_view GetSortTitle() const;

  std::string_view GetSaveTitle() const;

  std::string_view GetLanguageIcon() const;

  TinyString GetLanguageIconName() const;
  TinyString GetCompatibilityIconFileName() const;

  std::string GetReleaseDateString() const;

  bool IsGame() const;

  ALWAYS_INLINE bool IsValid() const { return (type < EntryType::MaxCount); }
  ALWAYS_INLINE bool IsDisc() const { return (type == EntryType::Disc); }
  ALWAYS_INLINE bool IsDiscSet() const { return (type == EntryType::DiscSet); }
  ALWAYS_INLINE bool IsDiscOrDiscSet() const { return (type == EntryType::Disc || type == EntryType::DiscSet); }
  ALWAYS_INLINE bool HasCustomLanguage() const { return (custom_language != GameDatabase::Language::MaxCount); }
  ALWAYS_INLINE bool IsInCategory(u32 category) const { return ((categories >> category) & 1u) != 0; }
  ALWAYS_INLINE bool IsFavorite() const { return IsInCategory(FAVORITES_CATEGORY); }
  ALWAYS_INLINE EntryType GetSortType() const { return (type == EntryType::DiscSet) ? EntryType::Disc : type; }
  ALWAYS_INLINE const GameDatabase::DiscSetEntry* GetDiscSetEntry() const
  {
    return dbentry ? dbentry->disc_set : nullptr;
  }
  ALWAYS_INLINE bool AreAchievementsMastered() const
  {
    return (num_achievements > 0 &&
            ((unlocked_achievements > unlocked_achievements_hc) ? unlocked_achievements : unlocked_achievements_hc) ==
              num_achievements);
  }
};

using EntryList = std::vector<Entry>;

const char* GetEntryTypeName(EntryType type);
const char* GetEntryTypeDisplayName(EntryType type);

const char* GetColumnName(Column column);
const char* GetColumnDisplayName(Column column);
std::optional<Column> ParseColumnName(std::string_view name);
bool CompareEntryLessThan(const Entry* left, const Entry* right, Column column, bool favorites_first = false,
                          bool reversed = false);
bool CompareEntryTitlesLessThan(const Entry* left, const Entry* right);

const char* GetIconSourceName(IconSource source);
const char* GetIconSourceDisplayName(IconSource source);
std::optional<IconSource> ParseIconSourceName(std::string_view name);

bool IsScannableFilename(std::string_view path);

/// Populates a game list entry struct with information from the specified path.
bool PopulateEntryFromPath(const std::string& path, Entry* entry);

// Game list access. It's the caller's responsibility to hold the lock while manipulating the entry in any way.
std::unique_lock<std::recursive_mutex> GetLock();
std::span<const Entry> GetEntries();
const Entry* GetEntryByIndex(size_t index);
const Entry* GetEntryForPath(std::string_view path);
const Entry* GetEntryBySerial(std::string_view serial);
std::vector<const Entry*> GetDiscSetMembers(const GameDatabase::DiscSetEntry* dsentry,
                                            bool sort_by_most_recent = false);
const Entry* GetFirstDiscSetMember(const GameDatabase::DiscSetEntry* dsentry);
size_t GetEntryCount();

bool IsGameListLoaded();

/// Returns true if the specified path should not have game properties saved.
bool CanEditGameSettingsForPath(const std::string_view path, const std::string_view serial);

struct ScanDirectoryList
{
  std::vector<std::pair<std::string, bool>> directories;
  std::vector<std::string> excluded_paths;
};
ScanDirectoryList GetScanDirectoryList(const SettingsInterface& si);

/// Populates the game list with files in the configured directories.
/// If invalidate_cache is set, all files will be re-scanned.
/// If only_cache is set, no new files will be scanned, only those present in the cache.
void Refresh(const ScanDirectoryList& dirs, bool invalidate_cache, bool only_cache = false,
             ProgressCallback* progress = nullptr);
void Refresh(std::unique_lock<std::recursive_mutex>& lock, const ScanDirectoryList& dirs, bool invalidate_cache,
             bool only_cache, ProgressCallback* progress);

/// Ensures that the list is loaded.
void EnsureLoaded(std::unique_lock<std::recursive_mutex>& lock);

/// Moves the current game list, which can be temporarily displayed in the UI until refresh completes.
/// The caller **must** call Refresh() afterward, otherwise it will be permanently lost.
EntryList TakeEntryList();

/// Add played time for the specified serial.
void AddPlayedTimeForSerial(const std::string& serial, std::time_t last_time, std::time_t add_time);

/// Resets played time for the specified serial to zero.
void ClearPlayedTimeForSerial(const std::string& serial);

/// Resets played time for the specified entry to zero.
void ClearPlayedTimeForEntry(const Entry* entry);

/// Returns the total time played for a game. Requires the game to be scanned in the list.
std::time_t GetCachedPlayedTimeForSerial(const std::string& serial);

std::string GetCoverImagePathForEntry(const Entry* entry);
std::string GetCoverImagePath(const std::string_view path, const std::string_view serial, const std::string_view title,
                              bool is_custom_title);
std::string GetNewCoverImagePathForEntry(const Entry* entry, const char* new_filename, bool use_serial);

/// Returns a list of (title, entry) for entries matching serials. Titles will match the gamedb title,
/// except when two files have the same serial, in which case the filename will be used instead.
std::vector<std::pair<std::string_view, const Entry*>> GetEntriesInDiscSet(const GameDatabase::DiscSetEntry* dsentry,
                                                                           bool localized_titles);

/// Downloads covers using the specified URL templates. By default, covers are saved by title, but this can be changed
/// with the use_serial parameter. save_callback optionall takes the entry and the path the new cover is saved to.
bool DownloadCovers(const std::vector<std::string>& url_templates, bool use_serial, ProgressCallback* progress,
                    Error* error, MoveOnlyFunction<void(const Entry*, std::string)> save_callback = {});

// Custom properties support
bool SaveCustomTitleForPath(const std::string& path, const std::string& custom_title);
bool SaveCustomSerialForPath(const std::string& path, const std::string& custom_serial);
bool SaveCustomRegionForPath(const std::string& path, const std::optional<DiscRegion> custom_region);
bool SaveCustomLanguageForPath(const std::string& path, const std::optional<GameDatabase::Language> custom_language);
std::optional<DiscRegion> GetCustomRegionForPath(const std::string_view path);

/// Adds the path to, or removes it from, a category.
bool SetCategoryForPath(const std::string& path, u32 category, bool member);

/// Adds the path to, or removes it from, a category by name. The category is created if it does not exist.
bool SetCategoryForPath(const std::string& path, std::string_view category_name, bool member);

/// Returns the category names, indexed by their bit in Entry::categories. Requires the lock.
const std::vector<std::string>& GetCategoryNames();

/// Returns the name of a category for display, translating the built-in favorites category. Requires the lock.
std::string GetCategoryDisplayName(u32 category);

/// Returns the image for a game from the selected source: its cover, memory card icon or achievements badge. Automatic
/// is the memory card icon, falling back to the achievements badge. Returns an empty string for None, or when the
/// source has no image for the game.
std::string GetGameIconPath(const GameList::Entry* entry, IconSource source);

/// Artwork drawn for entries without a cover: a diagonal gradient in a colour picked from the title, with the title's
/// monogram, a badge for content that isn't a plain disc, and for covers the wrapped title. Sizes are fractions of
/// the artwork's width.
namespace GeneratedArtwork {

inline constexpr float COVER_CORNER_RADIUS = 0.06f;
inline constexpr float ICON_CORNER_RADIUS = 0.15f;
inline constexpr float MARGIN = 0.08f;
inline constexpr float TITLE_SIZE = 1.0f / 9.0f;
inline constexpr float MIN_TITLE_SIZE = 1.0f / 16.0f;
inline constexpr float TITLE_SHRINK_FACTOR = 0.9f;
inline constexpr float MAX_TITLE_HEIGHT = 0.5f;
inline constexpr u32 MAX_TITLE_LINES = 4;
inline constexpr float COVER_MONOGRAM_CENTER_Y = 0.4f;
inline constexpr float COVER_MONOGRAM_SIZE = 0.7f;
inline constexpr float COVER_MONOGRAM_MAX_WIDTH = 1.0f - MARGIN * 2.0f; // stays inside the tile
inline constexpr u8 COVER_MONOGRAM_ALPHA = 36;
inline constexpr float ICON_MONOGRAM_SIZE = 0.5f;
inline constexpr float ICON_MONOGRAM_MAX_WIDTH = 0.8f;
inline constexpr float BADGE_RADIUS = 0.1f;
inline constexpr float BADGE_ICON_SIZE = 1.3f; // relative to the radius
inline constexpr u8 BADGE_ALPHA = 89;
inline constexpr float ICON_BADGE_RADIUS = 0.17f;
inline constexpr float ICON_BADGE_MARGIN = 0.04f;
inline constexpr u8 ICON_BADGE_ALPHA = 140;         // overlaps the monogram
inline constexpr float ICON_BADGE_MIN_SIZE = 40.0f; // unscaled size, smaller icons don't have a badge

/// Returns the one or two characters shown on generated artwork: the initials of the first two words of the title that
/// aren't minor words, with a numeral in second place shown as digits ("Suikoden II" is "S2"). Empty if the title has
/// no letters or digits.
TinyString GetMonogram(std::string_view title);

/// Returns the gradient colours (top-left, bottom-right) for a title, as RGBA8 with red in the low byte. Bracketed
/// qualifiers such as "(Disc 1)" are ignored, so the discs of one game share a colour.
std::pair<u32, u32> GetColors(std::string_view title);

} // namespace GeneratedArtwork

/// Extracts the icon of the first save on the game's memory card to the game icons directory, consulting the
/// memory card timestamp cache. Returns the path to the extracted icon, or an empty string. Requires the lock.
std::string ExtractMemoryCardIcon(std::string_view title, std::string_view serial, std::string_view path);

/// Updates game list with new achievement unlocks.
void UpdateAchievementData(std::span<const u8, 16> hash, u32 game_id, u32 num_achievements, u32 num_unlocked,
                           u32 num_unlocked_hardcore);
void UpdateAllAchievementData();

// Setting keys
extern const char* const CONFIG_SECTION_NAME;
extern const char* const UI_SECTION_NAME;
extern const char* const SETTING_KEY_LOCALIZED_TITLES;
extern const char* const SETTING_KEY_SORT_COLUMN;
extern const char* const SETTING_KEY_SORT_REVERSED;
extern const char* const SETTING_KEY_ICON_SOURCE;
extern const char* const SETTING_KEY_MERGE_DISC_SETS;
extern const char* const SETTING_KEY_GRID_VIEW;
extern const char* const SETTING_KEY_FULLSCREENUI_VIEW;
extern const char* const SETTING_KEY_COVER_TITLES;
extern const char* const SETTING_KEY_FAVORITES_FIRST;
inline constexpr bool DEFAULT_LOCALIZED_TITLES = true;
inline constexpr Column DEFAULT_SORT_COLUMN = Column::Title;
inline constexpr bool DEFAULT_SORT_REVERSED = false;
inline constexpr IconSource DEFAULT_ICON_SOURCE = IconSource::Automatic;
inline constexpr bool DEFAULT_MERGE_DISC_SETS = true;
inline constexpr bool DEFAULT_GRID_VIEW = false;
inline constexpr bool DEFAULT_COVER_TITLES = true;
inline constexpr bool DEFAULT_FAVORITES_FIRST = true;

} // namespace GameList

namespace Host {
/// Asynchronously starts refreshing the game list.
void RefreshGameListAsync(bool invalidate_cache);

/// Cancels game list refresh, if there is one in progress.
void CancelGameListRefresh();

/// Called when game list rows are updated.
void OnGameListEntriesChanged(std::span<const u32> changed_indices);
} // namespace Host
