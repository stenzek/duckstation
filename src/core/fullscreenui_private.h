// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "fullscreenui.h"
#include "fullscreenui_widgets.h"
#include "types.h"

namespace GameList {
enum class EntryType : u8;
enum class IconSource : u8;
struct Entry;
}

namespace FullscreenUI {

enum class MainWindowType : u8
{
  None,
  Landing,
  StartGame,
  Exit,
  GameList,
  Settings,
  PauseMenu,
  SaveStateSelector,
  Achievements,
  Leaderboards,
  Rewind,
};

enum class SettingsPage : u8
{
  Summary,
  Interface,
  GameList,
  Console,
  Emulation,
  BIOS,
  Controller,
  MemoryCards,
  Graphics,
  PostProcessing,
  Audio,
  Achievements,
  Advanced,
  Patches,
  Cheats,
  Count
};

//////////////////////////////////////////////////////////////////////////
// Utility
//////////////////////////////////////////////////////////////////////////

MainWindowType GetCurrentMainWindow();
bool SetPendingMainWindowSwitch();
bool CanCurrentMainWindowStack();
void SwitchToMainWindow(MainWindowType type);
void ReturnToMainWindow(TransitionEffect effect = TransitionEffect::Fade);
void ReturnToMainWindow(TransitionEffect effect, float transition_time);
void ReturnToPreviousWindow(TransitionEffect effect = TransitionEffect::Fade);
bool AreAnyDialogsOpen();
bool AreAnyDialogsInteractable();

void PauseAndOpenMenuFromCoreThread(void (*callback)());
void PauseAndToggleMenuFromCoreThread(MainWindowType expected_main_window, void (*open_callback)(),
                                      void (*restored_callback)() = nullptr,
                                      float transition_time = SHORT_TRANSITION_TIME);
void ClosePauseMenu(TransitionEffect effect = TransitionEffect::Fade, float transition_time = SHORT_TRANSITION_TIME);
void ClosePauseMenuImmediately();

void ExitFullscreenAndOpenURL(std::string_view url);
void CopyTextToClipboard(std::string title, std::string_view text);

//////////////////////////////////////////////////////////////////////////
// Landing
//////////////////////////////////////////////////////////////////////////

inline constexpr const char* DEFAULT_BACKGROUND_NAME = "Waves";
inline constexpr const char* NONE_BACKGROUND_NAME = "None";
u32 GetTransparentBackgroundColor(u32 no_background_color = UIStyle.BackgroundColor);
u32 GetPageBackgroundColor();
ChoiceDialogOptions GetBackgroundOptions(const TinyString& current_value);
void UpdateBackground();

//////////////////////////////////////////////////////////////////////////
// Save State List
//////////////////////////////////////////////////////////////////////////

bool OpenLoadStateSelectorForGameResume(const GameList::Entry* entry);
void OpenSaveStateSelector(const std::string& serial, const std::string& path, bool is_loading);
void DoResume();

//////////////////////////////////////////////////////////////////////////
// Rewinding
//////////////////////////////////////////////////////////////////////////

void SwitchToRewind();

//////////////////////////////////////////////////////////////////////////
// Game List
//////////////////////////////////////////////////////////////////////////

bool ShouldOpenToGameList();
FileSelectorFilters GetDiscImageFilters();
FileSelectorFilters GetImageFilters();

enum class GameListView : u8
{
  Grid,
  Carousel,
  List,

  MaxCount,
};
inline constexpr GameListView DEFAULT_GAME_LIST_VIEW = GameListView::Grid;

const char* GetGameListViewName(GameListView view);
const char* GetGameListViewDisplayName(GameListView view);
std::optional<GameListView> ParseGameListViewName(std::string_view name);

void ClearGameListState();
void SwitchToGameList();
void ReloadGameListSettings();
void DrawGameListWindow();

void DoStartPath(std::string path, std::string state = std::string(), std::optional<bool> fast_boot = std::nullopt);

void DrawGameListIcon(const GameList::Entry* entry, std::string_view title, ImDrawList* dl, const ImRect& rect,
                      u32 color, std::optional<GameList::IconSource> icon_source_override = std::nullopt);
void DrawGeneratedArtwork(ImDrawList* dl, const ImRect& rect, std::string_view title, GameList::EntryType type,
                          bool icon_style, u32 color);
void SetCoverCacheEntry(std::string path, std::string cover_path);
void RemoveCoverCacheEntry(const std::string& path);

//////////////////////////////////////////////////////////////////////////
// Settings
//////////////////////////////////////////////////////////////////////////

void ClearSettingsState();
void SwitchToSettings(SettingsPage page = SettingsPage::Interface);
bool SwitchToGameSettings(SettingsPage page = SettingsPage::Summary);
void SwitchToGameSettings(const GameList::Entry* entry, SettingsPage page = SettingsPage::Summary);
bool SwitchToGameSettingsForPath(const std::string& path, SettingsPage page = SettingsPage::Summary);
void StartInstallBIOS();
void DrawSettingsWindow();
SettingsPage GetCurrentSettingsPage();

//////////////////////////////////////////////////////////////////////////
// Achievements
//////////////////////////////////////////////////////////////////////////

/// Draws ImGui overlays when ingame.
void DrawAchievementsOverlays();

/// Draws ImGui overlays when paused.
void DrawAchievementsPauseMenuOverlays(float start_pos_y);

/// Updates the stored most-recent and closest-to-completion achievements.
/// Call before calling DrawPauseMenuOverlays() for the first time.
void UpdateAchievementsPauseScreenInfo();

/// Switches to the achievements window.
void SwitchToAchievements(u32 scroll_to_achievement_id = 0);

/// Switches to the leaderboards window.
void SwitchToLeaderboards();

/// Renders the achievement list.
void DrawAchievementsWindow();

/// Renders the leaderboard list.
void DrawLeaderboardsWindow();

} // namespace FullscreenUI
