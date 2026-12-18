// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "fullscreenui.h"
#include "achievements_private.h"
#include "cdrom.h"
#include "controller.h"
#include "core.h"
#include "fullscreenui_private.h"
#include "fullscreenui_widgets.h"
#include "game_list.h"
#include "host.h"
#include "imgui_overlays.h"
#include "sound_effect_manager.h"
#include "system.h"
#include "video_thread.h"

#include "scmversion/scmversion.h"

#include "util/cd_image.h"
#include "util/gpu_device.h"
#include "util/imgui_manager.h"
#include "util/shadergen.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/timer.h"

#include "IconsEmoji.h"
#include "IconsPromptFont.h"

LOG_CHANNEL(FullscreenUI);

namespace FullscreenUI {

enum class PauseSubMenu : u8
{
  None,
  Exit,
  Achievements,
};

//////////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////////
static void DrawLandingTemplate(ImVec2* menu_pos, ImVec2* menu_size);
static void DrawLandingWindow();
static void DrawStartGameWindow();
static void DrawExitWindow();
static void DrawPauseMenu();
static void DrawAboutWindow();
static void FixStateIfPaused();
static void UnpauseForMenuClose();
static std::unique_ptr<Screen> CreateScreen(MainWindowType type);
static void BeginScreenSwitch();
static void FinishScreenSwitch();

//////////////////////////////////////////////////////////////////////////
// Backgrounds
//////////////////////////////////////////////////////////////////////////

static bool HasBackground();
static bool LoadBackgroundShader(const std::string& path, Error* error);
static bool LoadBackgroundImage(const std::string& path, Error* error);
static void DrawBackground();
static void DrawShaderBackgroundCallback(const ImDrawList* parent_list, const ImDrawCmd* cmd, u32 base_vertex,
                                         u32 base_index);

//////////////////////////////////////////////////////////////////////////
// Resources
//////////////////////////////////////////////////////////////////////////
static GPUTexture* GetUserThemeableTexture(
  const std::string_view png_name, const std::string_view svg_name, bool* is_colorable = nullptr,
  const ImVec2& svg_size = LayoutScale(LAYOUT_HORIZONTAL_MENU_ITEM_IMAGE_SIZE, LAYOUT_HORIZONTAL_MENU_ITEM_IMAGE_SIZE));
static bool UserThemeableHorizontalButton(const std::string_view png_name, const std::string_view svg_name,
                                          std::string_view title, std::string_view description);
static void UpdateCurrentTimeString();

//////////////////////////////////////////////////////////////////////////
// Landing
//////////////////////////////////////////////////////////////////////////
static void DoStartFile();
static void DoStartBIOS();
static void DoStartDisc();
static void DoToggleFastForward();
static void ConfirmWithSafetyCheck(std::string action, bool check_achievements, MoveOnlyFunction<void(bool)> callback);
static void RequestShutdown(bool save_state);
static void RequestRestart();
static void BeginChangeDiscOnCoreThread(bool return_to_game);
static void StartChangeDiscFromFile(bool return_to_game);
static void DoRequestExit();
static void DoDesktopMode();
static void DoToggleFullscreen();
static void DoToggleAnalogMode();

//////////////////////////////////////////////////////////////////////////
// Save State List
//////////////////////////////////////////////////////////////////////////
struct SaveStateListEntry
{
  std::string title;
  std::string summary;
  std::string game_path;
  std::string state_path;
  std::unique_ptr<GPUTexture> preview_texture;
  time_t timestamp;
  s32 slot;
  bool global;
};

static void InitializePlaceholderSaveStateListEntry(SaveStateListEntry* li, s32 slot, bool global);
static bool InitializeSaveStateListEntryFromSerial(SaveStateListEntry* li, const std::string& serial, s32 slot,
                                                   bool global);
static bool InitializeSaveStateListEntryFromPath(SaveStateListEntry* li, std::string path, s32 slot, bool global,
                                                 Error* error, bool* exists);
static void ClearSaveStateEntryList();
static u32 PopulateSaveStateListEntries(const std::string& serial, std::optional<ExtendedSaveStateInfo> undo_save_state,
                                        bool is_loading);
static void DrawSaveStateSelector();
static void RefreshSaveStateSelector();
static void OpenResumeStateSelector();
static void DrawResumeStateSelector();

//////////////////////////////////////////////////////////////////////////
// Rewinding
//////////////////////////////////////////////////////////////////////////

static constexpr u32 MAX_REWIND_SCREENSHOTS = 8;

struct RewindScreenshotCacheEntry
{
  std::unique_ptr<GPUTexture> texture;
  u32 slot = std::numeric_limits<u32>::max();
  std::string time_summary;
};

static void ClearRewindScreenshotCache();
static void SetRewindScreenshotTexture(RewindScreenshotCacheEntry& entry, u32 rewind_slot,
                                       const System::RewindSlotMetadata& metadata, bool short_time);
static void DrawRewindWindow();

//////////////////////////////////////////////////////////////////////////
// Constants
//////////////////////////////////////////////////////////////////////////

const char* SFX_NAV_ACTIVATE = "sounds/nav_activate.wav";
const char* SFX_NAV_BACK = "sounds/nav_back.wav";
const char* SFX_NAV_MOVE = "sounds/nav_move.wav";

//////////////////////////////////////////////////////////////////////////
// State
//////////////////////////////////////////////////////////////////////////

namespace {

struct Locals
{
  // Main
  std::vector<std::unique_ptr<Screen>> screen_stack;
  u32 last_screen_serial = 0;
  bool screens_visible = false;
  PauseSubMenu current_pause_submenu = PauseSubMenu::None;
  bool initialized = false;
  bool background_loaded = false;
  bool was_paused_on_quick_menu_open = false;
  bool has_pending_window_switch = false;

  // Background
  std::unique_ptr<GPUTexture> app_background_texture;
  std::unique_ptr<GPUPipeline> app_background_shader;
  Timer::Value app_background_load_time = 0;

  // Pause Menu
  std::time_t current_time = 0;
  std::string current_time_string;

  // Save State List
  std::vector<SaveStateListEntry> save_state_selector_slots;
  bool save_state_selector_loading = true;

  // Rewind
  u8 rewind_screenshot_count = 0;
  u32 rewind_selected_slot = 0;
  float rewind_wheel_accum = 0.0f;
  std::array<RewindScreenshotCacheEntry, MAX_REWIND_SCREENSHOTS> rewind_screenshot_cache;
  RewindScreenshotCacheEntry selected_rewind_screenshot_cache;
};

} // namespace

ALIGN_TO_CACHE_LINE static Locals s_locals;

} // namespace FullscreenUI

//////////////////////////////////////////////////////////////////////////
// Main
//////////////////////////////////////////////////////////////////////////

void FullscreenUI::Initialize()
{
  // some achievement callbacks fire early while e.g. there is a load state popup blocking system init
  if (s_locals.initialized || !ImGuiManager::IsInitialized())
    return;

  s_locals.initialized = true;

  // needed for the icon source, which the pause menu can use without the game list ever being opened
  ReloadGameListSettings();

  // in case we open the pause menu while the game is running
  if (s_locals.screen_stack.empty() && !VideoThread::HasGPUBackend() && !VideoThread::IsGPUBackendRequested())
  {
    ReturnToMainWindow();
    ForceKeyNavEnabled();
  }
  else
  {
    UpdateRunIdleState();
  }

  SoundEffectManager::EnsureInitialized();
  INFO_LOG("Fullscreen UI initialized.");
}

bool FullscreenUI::IsInitialized()
{
  return s_locals.initialized;
}

bool FullscreenUI::HasActiveWindow()
{
  return s_locals.initialized && (s_locals.screens_visible || AreAnyDialogsOpen());
}

bool FullscreenUI::HasActiveOrPendingWindow()
{
  return s_locals.initialized &&
         (s_locals.screens_visible || s_locals.has_pending_window_switch || AreAnyDialogsOpen());
}

bool FullscreenUI::AreAnyDialogsOpen()
{
  return AreAnyWidgetsDialogOpen();
}

bool FullscreenUI::AreAnyDialogsInteractable()
{
  return AreAnyWidgetsDialogInteractable();
}

void FullscreenUI::CheckForConfigChanges(const GPUSettings& old_settings)
{
  // NOTE: Called on GPU thread.
}

void FullscreenUI::UpdateRunIdleState()
{
  VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::FullscreenUIActive,
                                (HasActiveWindow() || GetTransitionState() != TransitionState::Inactive));
}

void FullscreenUI::OnSystemStarting()
{
  if (!IsInitialized())
    return;

  VideoThread::RunOnThread([]() {
    if (!IsInitialized())
      return;

    // Retain the launcher until boot succeeds, but leave the display free for loading screens and prompts.
    SetScreensVisible(false);
  });
}

void FullscreenUI::OnSystemStarted()
{
  if (!IsInitialized())
    return;

  VideoThread::RunOnThread([]() {
    if (!IsInitialized())
      return;

    ClearSaveStateEntryList();
    ClearRewindScreenshotCache();
    s_locals.screen_stack.clear();
    QueueResetFocus(FocusResetType::ViewChanged);
    SetScreensVisible(false);
  });
}

void FullscreenUI::OnSystemPaused()
{
  // NOTE: Called on CPU thread.
  if (!IsInitialized())
    return;

  VideoThread::RunOnThread([]() {
    if (!IsInitialized())
      return;

    UpdateRunIdleState();
  });
}

void FullscreenUI::OnSystemResumed()
{
  // NOTE: Called on CPU thread.
  if (!IsInitialized())
    return;

  VideoThread::RunOnThread([]() {
    if (!IsInitialized())
      return;

    // get rid of pause menu if we unpaused another way
    if (s_locals.screens_visible)
      ClosePauseMenuImmediately();

    UpdateRunIdleState();
  });
}

void FullscreenUI::OnSystemDestroyed(bool boot_failed)
{
  if (!IsInitialized())
    return;

  VideoThread::RunOnThread([boot_failed]() {
    if (!IsInitialized())
      return;

    s_locals.was_paused_on_quick_menu_open = false;
    s_locals.current_pause_submenu = PauseSubMenu::None;

    // Keep the launcher and any confirmation or error dialog opened during boot.
    if (boot_failed && !s_locals.screen_stack.empty())
    {
      SetScreensVisible(true);
      return;
    }

    // Screens that need a system can't be returned to.
    SwitchToMainWindow(MainWindowType::None);
    ReturnToMainWindow(TransitionEffect::Fade, LONG_TRANSITION_TIME);
  });
}

void FullscreenUI::PauseAndOpenMenuFromCoreThread(void (*callback)())
{
  DebugAssert(Host::IsOnCoreThread());
  if (!System::IsValid())
    return;

  // Do the pause early, that way the core thread doesn't push extra frames while the transition is happening.
  // But, we also don't want extra frames between the pause and the open, because otherwise we'll see the pause icon.
  const bool was_paused = System::IsPaused();
  bool should_pause = false;
  VideoThread::RunOnThreadAndSync([callback, was_paused, &should_pause]() {
    if (s_locals.screens_visible)
      return;

    Initialize();
    if (!SetPendingMainWindowSwitch())
      return;

    s_locals.was_paused_on_quick_menu_open = was_paused;
    callback();
    should_pause = !was_paused;
  });

  // See comment above. We want the video thread to start transitioning before the pause goes through.
  if (should_pause)
    System::PauseSystem(true);
}

void FullscreenUI::OpenPauseMenu()
{
  PauseAndOpenMenuFromCoreThread([]() {
    BeginTransition(TransitionEffect::ZoomIn, SHORT_TRANSITION_TIME, []() {
      ForceKeyNavEnabled();
      EnqueueSoundEffect(SFX_NAV_ACTIVATE);

      UpdateAchievementsPauseScreenInfo();
      s_locals.current_pause_submenu = PauseSubMenu::None;
      SwitchToMainWindow(MainWindowType::PauseMenu);
    });
  });
}

void FullscreenUI::PauseAndToggleMenuFromCoreThread(MainWindowType expected_main_window, void (*open_callback)(),
                                                    void (*restored_callback)(), float transition_time)
{
  DebugAssert(Host::IsOnCoreThread());
  if (!System::IsValid())
    return;

  const bool was_paused = System::IsPaused();
  bool should_pause = false;
  VideoThread::RunOnThreadAndSync([open_callback, restored_callback, transition_time, expected_main_window, was_paused,
                                   &should_pause]() {
    Initialize();

    // Dialogs cannot be hidden safely, since doing so would leave their callbacks pending while the game is running.
    // A pending switch means another action already owns the current transition.
    if (AreAnyDialogsOpen() || !SetPendingMainWindowSwitch())
      return;

    const bool matches =
      !s_locals.screen_stack.empty() &&
      (expected_main_window == MainWindowType::None || s_locals.screen_stack.back()->GetType() == expected_main_window);
    if (s_locals.screens_visible && matches)
    {
      BeginTransition(TransitionEffect::ZoomOut, SHORT_TRANSITION_TIME, []() {
        SetScreensVisible(false);
        UnpauseForMenuClose();
      });
      return;
    }

    // Restore the hidden window, or invoke the requested open action when there is no saved window. Start the
    // transition before requesting the pause so an extra frame does not display the pause icon.
    if (!s_locals.screens_visible)
      s_locals.was_paused_on_quick_menu_open = was_paused;

    BeginTransition(TransitionEffect::ZoomIn, transition_time, [open_callback, restored_callback, matches]() {
      ForceKeyNavEnabled();
      EnqueueSoundEffect(SFX_NAV_ACTIVATE);

      if (matches)
      {
        // The stack is gone if the system shut down during the transition.
        SetScreensVisible(true);
        if (Screen* screen = GetCurrentScreen())
          screen->OnReturnedTo();

        if (restored_callback)
          restored_callback();
      }
      else
      {
        open_callback();
      }
    });
    should_pause = !was_paused;
  });

  if (should_pause)
    System::PauseSystem(true);
}

void FullscreenUI::TogglePauseMenu()
{
  PauseAndToggleMenuFromCoreThread(
    MainWindowType::None,
    []() {
      UpdateAchievementsPauseScreenInfo();
      s_locals.current_pause_submenu = PauseSubMenu::None;
      SwitchToMainWindow(MainWindowType::PauseMenu);
    },
    &UpdateAchievementsPauseScreenInfo);
}

void FullscreenUI::ToggleCheatsMenu()
{
  PauseAndToggleMenuFromCoreThread(
    MainWindowType::Settings,
    []() {
      if (!SwitchToGameSettings(SettingsPage::Cheats))
      {
        // We'll end up here when we're in batch mode and using a runtime-populated game list entry. There _might_ be
        // one frame when we display the main settings instead of the game settings page, but it'll be part of the
        // transition and not noticeable. That's what you get for not using the game list.
        SwitchToMainWindow(MainWindowType::Settings);
      }
    },
    []() {
      // Ensure we're on the settings page.
      if (GetCurrentSettingsPage() != SettingsPage::Cheats && !SwitchToGameSettings(SettingsPage::Cheats))
        SwitchToMainWindow(MainWindowType::Settings);
    });
}

void FullscreenUI::OpenDiscChangeMenu()
{
  if (!System::IsValid())
    return;

  // bit of back and forth here, but needed because we're not coming from the pause menu
  PauseAndOpenMenuFromCoreThread([]() { Host::RunOnCoreThread([]() { BeginChangeDiscOnCoreThread(true); }); });
}

void FullscreenUI::FixStateIfPaused()
{
  if (!VideoThread::HasGPUBackend() || System::IsRunning())
    return;

  // When we're paused, we won't have trickled the key up event for escape yet. Do it now.
  ImGui::UpdateInputEvents(false);
}

void FullscreenUI::ClosePauseMenu(TransitionEffect effect /*= TransitionEffect::Fade*/,
                                  float transition_time /*= SHORT_TRANSITION_TIME*/)
{
  if (!VideoThread::HasGPUBackend())
    return;

  BeginTransition(effect, transition_time, []() {
    s_locals.current_pause_submenu = PauseSubMenu::None;
    SwitchToMainWindow(MainWindowType::None);
  });

  UnpauseForMenuClose();
}

void FullscreenUI::ClosePauseMenuImmediately()
{
  if (!VideoThread::HasGPUBackend())
    return;

  CancelTransition();
  UnpauseForMenuClose();

  s_locals.current_pause_submenu = PauseSubMenu::None;
  s_locals.has_pending_window_switch = false;
  SwitchToMainWindow(MainWindowType::None);

  // Present frame with menu closed. We have to defer this for a frame so imgui loses keyboard focus.
  if (VideoThread::IsSystemPaused())
    Host::RunOnCoreThread(&VideoThread::PresentCurrentFrame);
}

FullscreenUI::Screen::Screen(MainWindowType type) : m_serial(++s_locals.last_screen_serial), m_type(type)
{
}

FullscreenUI::Screen::~Screen()
{
  CloseDialogsForOwner(m_serial);
}

bool FullscreenUI::IsScreenOpen(u32 serial)
{
  return std::ranges::any_of(s_locals.screen_stack,
                             [serial](const auto& screen) { return screen->GetSerial() == serial; });
}

void FullscreenUI::Screen::HandleBack()
{
  if (WantsToCloseMenu())
    ReturnToPreviousWindow(TransitionEffect::ZoomOut);
}

void FullscreenUI::Screen::OnReturnedTo()
{
}

void FullscreenUI::Screen::BeginTransition(TransitionEffect effect, float time, TransitionStartCallback func)
{
  // Pending callbacks can be chained, so skip this one if the screen has gone by the time it runs.
  FullscreenUI::BeginTransition(effect, time, [serial = m_serial, func = std::move(func)]() mutable {
    if (func && IsScreenOpen(serial))
      func();
  });
}

namespace FullscreenUI {
namespace {

/// Screen that is drawn by a free function, for screens that keep their state elsewhere.
class FunctionScreen final : public Screen
{
public:
  FunctionScreen(MainWindowType type, void (*draw_function)(), void (*returned_function)())
    : Screen(type), m_draw_function(draw_function), m_returned_function(returned_function)
  {
  }

  void Draw() override { m_draw_function(); }

  // The draw function handles Back itself.
  void HandleBack() override {}

  void OnReturnedTo() override
  {
    if (m_returned_function)
      m_returned_function();
  }

private:
  void (*m_draw_function)();
  void (*m_returned_function)();
};

} // namespace
} // namespace FullscreenUI

std::unique_ptr<FullscreenUI::Screen> FullscreenUI::CreateScreen(MainWindowType type)
{
  void (*draw_function)() = nullptr;
  void (*returned_function)() = nullptr;
  switch (type)
  {
    case MainWindowType::Landing:
      draw_function = &DrawLandingWindow;
      break;
    case MainWindowType::StartGame:
      draw_function = &DrawStartGameWindow;
      break;
    case MainWindowType::Exit:
      draw_function = &DrawExitWindow;
      break;
    case MainWindowType::GameList:
      return CreateGameListScreen();
    case MainWindowType::Settings:
      draw_function = &DrawSettingsWindow;
      break;
    case MainWindowType::PauseMenu:
      draw_function = &DrawPauseMenu;
      break;
    case MainWindowType::SaveStateSelector:
      draw_function = &DrawSaveStateSelector;
      returned_function = &RefreshSaveStateSelector;
      break;
    case MainWindowType::Achievements:
      draw_function = &DrawAchievementsWindow;
      returned_function = []() { SwitchToAchievements(); };
      break;
    case MainWindowType::Leaderboards:
      draw_function = &DrawLeaderboardsWindow;
      returned_function = &SwitchToLeaderboards;
      break;
    case MainWindowType::Rewind:
      draw_function = &DrawRewindWindow;
      returned_function = &SwitchToRewind;
      break;
    default:
      return nullptr;
  }

  return std::make_unique<FunctionScreen>(type, draw_function, returned_function);
}

FullscreenUI::MainWindowType FullscreenUI::GetCurrentMainWindow()
{
  const Screen* screen = GetCurrentScreen();
  return screen ? screen->GetType() : MainWindowType::None;
}

FullscreenUI::Screen* FullscreenUI::GetCurrentScreen()
{
  return s_locals.screens_visible ? s_locals.screen_stack.back().get() : nullptr;
}

void FullscreenUI::SetScreensVisible(bool visible)
{
  s_locals.screens_visible = visible && !s_locals.screen_stack.empty();
  FinishScreenSwitch();
}

bool FullscreenUI::SetPendingMainWindowSwitch()
{
  // Needed because otherwise we could switch two windows within the same frame.
  if (s_locals.has_pending_window_switch)
    return false;

  s_locals.has_pending_window_switch = true;
  return true;
}

void FullscreenUI::BeginScreenSwitch()
{
  if (!AreAnyDialogsInteractable())
  {
    ImGui::SetWindowFocus(nullptr);
    QueueResetFocus(FocusResetType::ViewChanged);
  }
}

void FullscreenUI::FinishScreenSwitch()
{
  s_locals.has_pending_window_switch = false;

  UpdateRunIdleState();
  FixStateIfPaused();
}

void FullscreenUI::SwitchToScreen(std::unique_ptr<Screen> screen)
{
  BeginScreenSwitch();

  if (screen)
  {
    if (GetCurrentMainWindow() == screen->GetType())
      return;

    // Opening a different menu supersedes the hidden navigation history.
    if (!s_locals.screens_visible)
    {
      s_locals.screen_stack.clear();
      s_locals.current_pause_submenu = PauseSubMenu::None;
    }
    s_locals.screen_stack.push_back(std::move(screen));
  }
  else
  {
    // dialogs belong to the screen they were opened on
    CloseAllDialogsImmediately();
    s_locals.screen_stack.clear();
  }

  s_locals.screens_visible = !s_locals.screen_stack.empty();
  FinishScreenSwitch();
}

void FullscreenUI::SwitchToMainWindow(MainWindowType type)
{
  // avoid a race where if we shutdown with achievements up, we end up back at the pause menu
  if (!VideoThread::HasGPUBackend() && (type == MainWindowType::PauseMenu || type >= MainWindowType::Achievements))
  {
    WARNING_LOG("Trying to switch to main window requiring system without one");
    return;
  }

  SwitchToScreen(CreateScreen(type));
}

void FullscreenUI::ReturnToPreviousWindow(TransitionEffect effect)
{
  if (s_locals.screen_stack.size() < 2)
  {
    // if we're coming from a pause menu, we need to release the pause
    if (VideoThread::HasGPUBackend())
      ClosePauseMenu(effect);
    else
      ReturnToMainWindow(effect);
  }
  else
  {
    // Screens can call this on consecutive frames before the transition completes, only pop the one that asked.
    BeginTransition(effect, DEFAULT_TRANSITION_TIME, [serial = s_locals.screen_stack.back()->GetSerial()]() {
      // something else could have changed the stack in the meantime
      if (s_locals.screen_stack.size() < 2)
        return;
      if (s_locals.screen_stack.back()->GetSerial() != serial)
        return;

      BeginScreenSwitch();
      s_locals.screen_stack.pop_back();
      FinishScreenSwitch();
      s_locals.screen_stack.back()->OnReturnedTo();
    });
  }
}

void FullscreenUI::ReturnToMainWindow(TransitionEffect effect)
{
  const float transition_time = (effect == TransitionEffect::Fade) ?
                                  (VideoThread::HasGPUBackend() ? SHORT_TRANSITION_TIME : DEFAULT_TRANSITION_TIME) :
                                  DEFAULT_TRANSITION_TIME;
  ReturnToMainWindow(effect, transition_time);
}

void FullscreenUI::ReturnToMainWindow(TransitionEffect effect, float transition_time)
{
  BeginTransition(effect, transition_time, []() {
    CloseAllDialogsImmediately();
    s_locals.current_pause_submenu = PauseSubMenu::None;
    s_locals.has_pending_window_switch = false;

    if (VideoThread::HasGPUBackend())
    {
      SwitchToMainWindow(MainWindowType::None);
    }
    else
    {
      // the game list goes on top of the landing page, so backing out of it returns there
      s_locals.screens_visible = false;
      s_locals.screen_stack.clear();
      SwitchToMainWindow(MainWindowType::Landing);
      if (ShouldOpenToGameList())
        SwitchToGameList();
    }
  });
}

void FullscreenUI::UnpauseForMenuClose()
{
  if (!VideoThread::IsSystemPaused())
    return;

  s_locals.has_pending_window_switch = false;

  // Represent the frame if we're not running idle, so that the pause indicator is displayed.
  if (!s_locals.was_paused_on_quick_menu_open)
    Host::RunOnCoreThread([]() { System::PauseSystem(false); });
  else
    Host::RunOnCoreThread([]() { VideoThread::PresentCurrentFrame(); });
}

void FullscreenUI::Shutdown()
{
  DestroyGPUResources();

  SoundEffectManager::Shutdown();

  s_locals.screens_visible = false;
  s_locals.screen_stack.clear();
  s_locals.current_pause_submenu = PauseSubMenu::None;
  s_locals.was_paused_on_quick_menu_open = false;
  s_locals.has_pending_window_switch = false;

  {
    const auto lock = Achievements::GetLock();
    const auto overlay_lock = Achievements::GetOverlayLock();
    ClearAchievementsState();
  }

  ClearSettingsState();
  ClearGameListState();
  s_locals.current_time_string = {};
  s_locals.current_time = 0;

  s_locals.initialized = false;
  UpdateRunIdleState();
}

void FullscreenUI::DestroyGPUResources()
{
  // has textures...
  ClearSaveStateEntryList();
  ClearRewindScreenshotCache();

  s_locals.app_background_texture.reset();
  s_locals.app_background_shader.reset();
  s_locals.background_loaded = false;
}

void FullscreenUI::Render()
{
  if (!s_locals.initialized)
    return;

  // draw background before any overlays
  if (s_locals.screens_visible && !VideoThread::HasGPUBackend())
    DrawBackground();

  BeginLayout();

  if (Screen* const screen = GetCurrentScreen())
  {
    screen->Draw();

    if (GetTransitionState() != TransitionState::Starting && !AreAnyDialogsOpen())
    {
      // Skip Back if the screen started a transition this frame, e.g. to close itself, so it doesn't switch twice.
      screen->HandleBack();
    }
  }

  EndLayout();

  ResetCloseMenuIfNeeded();
  UpdateTransitionState();
}

GPUTexture* FullscreenUI::GetUserThemeableTexture(const std::string_view png_name, const std::string_view svg_name,
                                                  bool* is_colorable, const ImVec2& svg_size)
{
  GPUTexture* tex = FindCachedTexture(png_name);
  if (tex)
  {
    if (is_colorable)
      *is_colorable = false;

    return tex;
  }

  const u32 svg_width = static_cast<u32>(svg_size.x);
  const u32 svg_height = static_cast<u32>(svg_size.y);
  tex = FindCachedTexture(svg_name, svg_width, svg_height);
  if (tex)
  {
    if (is_colorable)
      *is_colorable = true;

    return tex;
  }

  // slow path, check filesystem for override
  if (EmuFolders::Resources != EmuFolders::UserResources &&
      FileSystem::FileExists(Path::Combine(EmuFolders::UserResources, png_name).c_str()))
  {
    // use the user's png
    if (is_colorable)
      *is_colorable = false;

    return GetCachedTexture(png_name);
  }

  // otherwise use the system/user svg
  if (is_colorable)
    *is_colorable = true;

  if (!svg_name.empty())
    return GetCachedTexture(svg_name, svg_width, svg_height);
  else
    return GetCachedTexture(png_name);
}

bool FullscreenUI::UserThemeableHorizontalButton(const std::string_view png_name, const std::string_view svg_name,
                                                 std::string_view title, std::string_view description)
{
  bool is_colorable;
  GPUTexture* icon = GetUserThemeableTexture(
    png_name, svg_name, &is_colorable,
    LayoutScale(LAYOUT_HORIZONTAL_MENU_ITEM_IMAGE_SIZE, LAYOUT_HORIZONTAL_MENU_ITEM_IMAGE_SIZE));
  return HorizontalMenuItem(icon, title, description,
                            is_colorable ? ImGui::GetColorU32(ImGuiCol_Text) : IM_COL32(255, 255, 255, 255));
}

void FullscreenUI::UpdateCurrentTimeString()
{
  const std::time_t current_time = std::time(nullptr);
  if (s_locals.current_time == current_time)
    return;

  s_locals.current_time = current_time;
  s_locals.current_time_string = {};
  s_locals.current_time_string = Host::FormatTime(current_time, false);
}

//////////////////////////////////////////////////////////////////////////
// Utility
//////////////////////////////////////////////////////////////////////////

void FullscreenUI::DoStartPath(std::string path, std::string state, std::optional<bool> fast_boot)
{
  if (VideoThread::HasGPUBackend())
    return;

  // Stop running idle to prevent game list from being redrawn until we know if startup succeeded.
  VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::FullscreenUIActive, false);

  SystemBootParameters params;
  params.path = std::move(path);
  params.save_state = std::move(state);
  params.override_fast_boot = std::move(fast_boot);
  Host::RunOnCoreThread([params = std::move(params)]() mutable {
    if (System::IsValid())
      return;

    // This can "fail" if HC mode is enabled and the user cancels, or other startup cancel paths.
    Error error;
    if (const System::BootResult result = System::BootSystem(std::move(params), &error);
        result != System::BootResult::Success)
    {
      VideoThread::RunOnThread([error_desc = error.TakeDescription(), result]() {
        if (!IsInitialized())
          return;

        std::string title = TRANSLATE_STR("System", "Error");
        std::string message = fmt::format("{}\n\n{}", TRANSLATE_SV("System", "Failed to boot system:"), error_desc);
        if (result == System::BootResult::MissingBIOS)
        {
          fmt::format_to(std::back_inserter(message), "\n\n{}",
                         TRANSLATE_SV("System", "Do you want to install a BIOS file now?"));
          OpenConfirmMessageDialog(0, ICON_EMOJI_NO_ENTRY_SIGN, std::move(title), std::move(message), [](bool result) {
            if (result)
              StartInstallBIOS();
          });
        }
        else
        {
          OpenInfoMessageDialog(0, ICON_EMOJI_NO_ENTRY_SIGN, std::move(title), std::move(message));
        }

        // the screens from before the boot are kept, the selector closes itself with an empty list
        ClearSaveStateEntryList();

        UpdateRunIdleState();
      });
    }
  });
}

void FullscreenUI::DoResume()
{
  std::string path = System::GetMostRecentResumeSaveStatePath();
  if (path.empty())
  {
    ShowToast(OSDMessageType::Info, {}, FSUI_STR("No resume save state found."));
    return;
  }

  Error error;
  bool exists;
  SaveStateListEntry slentry;
  if (!InitializeSaveStateListEntryFromPath(&slentry, std::move(path), -1, false, &error, &exists))
  {
    ShowToast(OSDMessageType::Error, FSUI_STR("Failed to load resume save state info."), error.TakeDescription());
    return;
  }

  ClearSaveStateEntryList();
  s_locals.save_state_selector_slots.push_back(std::move(slentry));
  OpenResumeStateSelector();
}

void FullscreenUI::DoStartFile()
{
  OpenFileSelector(0, FSUI_ICONVSTR(ICON_EMOJI_OPTICAL_DISK, "Select Disc Image"), GetDiscImageFilters(), {},
                   [](const std::string& path) {
                     if (!path.empty())
                       DoStartPath(path);
                   });
}

void FullscreenUI::DoStartBIOS()
{
  DoStartPath(std::string(), std::string(), std::nullopt);
}

void FullscreenUI::DoStartDisc()
{
  std::vector<std::pair<std::string, std::string>> devices = CDImage::GetDeviceList();
  if (devices.empty())
  {
    ShowToast(OSDMessageType::Info, {},
              FSUI_STR("Could not find any CD/DVD-ROM devices. Please ensure you have a drive connected and sufficient "
                       "permissions to access it."));
    return;
  }

  // if there's only one, select it automatically
  if (devices.size() == 1)
  {
    DoStartPath(std::move(devices.front().first), std::string(), std::nullopt);
    return;
  }

  ChoiceDialogOptions options;
  std::vector<std::string> paths;
  options.reserve(devices.size());
  paths.reserve(paths.size());
  for (auto& [path, name] : devices)
  {
    options.emplace_back(std::move(name), false);
    paths.push_back(std::move(path));
  }
  OpenChoiceDialog(0, FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Select Disc Drive"), false, std::move(options),
                   [paths = std::move(paths)](s32 index, const std::string&, bool) mutable {
                     if (index < 0)
                       return;

                     DoStartPath(std::move(paths[index]), std::string(), std::nullopt);
                   });
}

void FullscreenUI::ConfirmWithSafetyCheck(std::string action, bool check_achievements,
                                          MoveOnlyFunction<void(bool)> callback)
{
  Host::RunOnCoreThread([action = std::move(action), callback = std::move(callback), check_achievements]() mutable {
    const u32 pending_unlock_count = check_achievements ? Achievements::GetPendingUnlockCount() : 0;
    const bool was_saving = System::IsSavingMemoryCards();
    VideoThread::RunOnThread([action = std::move(action), callback = std::move(callback), pending_unlock_count,
                              was_saving]() mutable {
      if (!was_saving && pending_unlock_count == 0)
      {
        callback(true);
        return;
      }

      if (was_saving)
      {
        OpenConfirmMessageDialog(
          0, ICON_EMOJI_WARNING, FSUI_ICONVSTR(ICON_PF_MEMORY_CARD, "Memory Card Busy"),
          fmt::format(
            FSUI_FSTR("WARNING: Your game is still saving to the memory card. Continuing to {0} may IRREVERSIBLY "
                      "DESTROY YOUR MEMORY CARD. We recommend resuming your game and waiting 5 seconds for it to "
                      "finish saving.\n\nDo you want to {0} anyway?"),
            action),
          std::move(callback),
          fmt::format(
            fmt::runtime(FSUI_ICONVSTR(ICON_FA_TRIANGLE_EXCLAMATION, "Yes, {} now and risk memory card corruption.")),
            action),
          FSUI_ICONSTR(ICON_FA_PLAY, "No, resume the game."));
      }
      else
      {
        OpenConfirmMessageDialog(
          0, ICON_EMOJI_WARNING, FSUI_ICONVSTR(ICON_FA_TROPHY, "Achievement Unlocks Unconfirmed"),
          fmt::format(FSUI_FSTR("{0} achievement unlocks have not been confirmed by the server. Continuing to {1} will "
                                "result in loss of these unlocks. Once network connectivity has been re-established, "
                                "these unlocks will be confirmed automatically.\n\nDo you want to {1} anyway?"),
                      pending_unlock_count, action),
          std::move(callback));
      }
    });
  });
}

void FullscreenUI::RequestShutdown(bool save_state)
{
  ConfirmWithSafetyCheck(FSUI_STR("shut down"), true, [save_state](bool result) {
    if (result)
    {
      BeginTransition(TransitionEffect::Fade, LONG_TRANSITION_TIME, [save_state]() {
        Host::RunOnCoreThread([save_state]() { Host::RequestSystemShutdown(false, save_state, false); });
      });
    }
    else
    {
      ClosePauseMenu();
    }
  });
}

void FullscreenUI::RequestRestart()
{
  ConfirmWithSafetyCheck(FSUI_STR("restart"), false, [](bool result) {
    if (result)
    {
      Host::RunOnCoreThread(System::ResetSystem);
      ClosePauseMenu(TransitionEffect::Fade, LONG_TRANSITION_TIME);
    }
    else
    {
      ClosePauseMenu();
    }
  });
}

void FullscreenUI::DoToggleFastForward()
{
  Host::RunOnCoreThread([]() {
    if (!System::IsValid())
      return;

    System::SetFastForwardEnabled(!System::IsFastForwardEnabled());
  });
}

void FullscreenUI::StartChangeDiscFromFile(bool return_to_game)
{
  OpenFileSelector(
    0, FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Select Disc Image"), GetDiscImageFilters(),
    std::string(Path::GetDirectory(VideoThread::GetGamePath())), [return_to_game](const std::string& path) {
      if (path.empty())
      {
        if (return_to_game)
          UnpauseForMenuClose();
        return;
      }

      ConfirmWithSafetyCheck(FSUI_STR("change disc"), false, [path, return_to_game](bool result) {
        if (result)
        {
          if (!GameList::IsScannableFilename(path))
          {
            OpenInfoMessageDialog(0, ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("Error"),
                                  fmt::format(FSUI_FSTR("{} is not a valid disc image."), Path::GetFileName(path)));
          }
          else
          {
            Host::RunOnCoreThread([path]() { System::InsertMedia(path.c_str()); });
            if (!return_to_game)
              ClosePauseMenuImmediately();
          }
        }

        if (return_to_game)
          UnpauseForMenuClose();
      });
    });

  // This can come from the core thread without the menu, so need to to trigger run idle.
  UpdateRunIdleState();
  FixStateIfPaused();
}

void FullscreenUI::BeginChangeDiscOnCoreThread(bool return_to_game)
{
  // Multi-disc images don't need the game list, only disc sets do.
  if (const GameDatabase::Entry* entry = System::GetGameDatabaseEntry();
      entry && entry->disc_set && !(CDROM::HasMedia() && CDROM::GetMedia()->HasSubImages()))
  {
    // Another load request cannot start because we have the lock held.
    auto lock = GameList::GetLock();
    if (!GameList::IsGameListLoaded())
    {
      // We're on the core thread, so don't need to worry about getting cancelled.
      // Must use the image path, because otherwise it'll try to lock the game list to get the image.
      std::string image_path;
      if (GameList::Entry temp_entry; System::PopulateGameListEntryFromCurrentGame(&temp_entry, nullptr))
        image_path = System::GetImageForLoadingScreen(temp_entry);
      else
        image_path = ImGuiManager::LOGO_IMAGE_NAME;
      FullscreenUI::LoadingScreenProgressCallback progress(std::move(image_path));
      progress.SetTitle(FSUI_VSTR("Loading Game List..."));
      progress.SetOpenDelay(0.0f);

      // note: uses the base settings interface
      GameList::ScanDirectoryList dirs;
      {
        lock.unlock();
        const auto settings_lock = Core::GetSettingsLock();
        dirs = GameList::GetScanDirectoryList(*Core::GetBaseSettingsLayer());
        lock.lock();
      }
      GameList::Refresh(lock, dirs, false, false, &progress);
    }
  }

  // Don't hold both settings and game list lock.
  const bool localized_titles = Core::GetBaseBoolSettingValue(
    GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES);

  // A scan-in-progress will report loaded, the list is ensured to be loaded in here.
  std::vector<MediaChangeEntry> entries = System::GetMediaChangeList(localized_titles);
  if (entries.size() > 1)
  {
    ChoiceDialogOptions options;
    options.reserve(entries.size() + 1);
    options.emplace_back(FSUI_STR("From File..."), false);
    for (MediaChangeEntry& entry : entries)
      options.emplace_back(std::move(entry.title), entry.is_current);

    VideoThread::RunOnThread([options = std::move(options), entries = std::move(entries), return_to_game]() mutable {
      Initialize();
      OpenChoiceDialog(
        0, FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Select Disc Image"), false, std::move(options),
        [entries = std::move(entries), return_to_game](s32 index, const std::string& title, bool checked) mutable {
          if (index == 0)
          {
            StartChangeDiscFromFile(return_to_game);
          }
          else if (index > 0)
          {
            ConfirmWithSafetyCheck(
              FSUI_STR("change disc"), false, [entry = std::move(entries[index - 1]), return_to_game](bool result) {
                if (result)
                {
                  Host::RunOnCoreThread([path = entry.path, subimage_index = entry.subimage_index]() {
                    System::InsertMedia(path.c_str(), subimage_index);
                  });
                  if (!return_to_game)
                    ClosePauseMenuImmediately();
                }

                if (return_to_game)
                  UnpauseForMenuClose();
              });
          }
          else if (return_to_game)
          {
            UnpauseForMenuClose();
          }
        });
      UpdateRunIdleState();
      FixStateIfPaused();
    });

    return;
  }

  VideoThread::RunOnThread([return_to_game]() { StartChangeDiscFromFile(return_to_game); });
}

void FullscreenUI::DoToggleAnalogMode()
{
  // hacky way to toggle analog mode
  Host::RunOnCoreThread([]() {
    for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
    {
      Controller* const ctrl = System::GetController(i);
      if (!ctrl)
        continue;

      for (const Controller::ControllerBindingInfo& bi : Controller::GetControllerInfo(ctrl->GetType()).bindings)
      {
        if (std::strcmp(bi.name, "Analog") == 0)
        {
          ctrl->SetBindState(bi.bind_index, 1.0f);
          ctrl->SetBindState(bi.bind_index, 0.0f);
          break;
        }
      }
    }
  });
}

void FullscreenUI::DoRequestExit()
{
  Host::RunOnCoreThread([]() { Host::RequestExitApplication(true); });
}

void FullscreenUI::DoDesktopMode()
{
  Host::RunOnCoreThread([]() { Host::RequestExitBigPicture(); });
}

void FullscreenUI::DoToggleFullscreen()
{
  Host::RunOnCoreThread([]() { VideoThread::SetFullscreen(!VideoThread::IsFullscreen()); });
}

//////////////////////////////////////////////////////////////////////////
// Landing Window
//////////////////////////////////////////////////////////////////////////

bool FullscreenUI::HasBackground()
{
  return static_cast<bool>(s_locals.app_background_texture || s_locals.app_background_shader);
}

void FullscreenUI::UpdateBackground()
{
  if (!IsInitialized())
    return;

  g_gpu_device->RecycleTexture(std::move(s_locals.app_background_texture));
  s_locals.app_background_shader.reset();
  s_locals.background_loaded = true;

  const TinyString background_name = Core::GetBaseTinyStringSettingValue(
    Settings::INTERFACE_SECTION_NAME, "FullscreenUIBackground", DEFAULT_BACKGROUND_NAME);
  if (background_name.empty() || background_name == "None")
    return;

  static constexpr std::pair<const char*, bool (*)(const std::string&, Error*)> loaders[] = {
    {"glsl", &FullscreenUI::LoadBackgroundShader},
    {"jpg", &FullscreenUI::LoadBackgroundImage},
    {"png", &FullscreenUI::LoadBackgroundImage},
    {"webp", &FullscreenUI::LoadBackgroundImage},
  };

  for (const auto& [extension, loader] : loaders)
  {
    static constexpr auto get_path = [](const std::string& dir, const TinyString& name, const char* extension) {
      return fmt::format("{}" FS_OSPATH_SEPARATOR_STR "fullscreenui" FS_OSPATH_SEPARATOR_STR
                         "backgrounds" FS_OSPATH_SEPARATOR_STR "{}.{}",
                         dir, name, extension);
    };

    // try user directory first
    std::string path = get_path(EmuFolders::UserResources, background_name, extension);
    if (!FileSystem::FileExists(path.c_str()))
    {
      path = get_path(EmuFolders::Resources, background_name, extension);
      if (!FileSystem::FileExists(path.c_str()))
        continue;
    }

    Error error;
    if (!loader(path, &error))
    {
      ERROR_LOG("Failed to load background '{}' with {} loader: {}", background_name, extension,
                error.GetDescription());
      return;
    }

    INFO_LOG("Loaded background '{}' with {} loader", background_name, extension);
    return;
  }

  ERROR_LOG("No loader or file found for background '{}'", background_name);
}

FullscreenUI::ChoiceDialogOptions FullscreenUI::GetBackgroundOptions(const TinyString& current_value)
{
  static constexpr const char* dir = FS_OSPATH_SEPARATOR_STR "fullscreenui" FS_OSPATH_SEPARATOR_STR "backgrounds";

  ChoiceDialogOptions options;
  options.emplace_back(FSUI_STR("None"), (current_value == NONE_BACKGROUND_NAME));

  FileSystem::FindResultsArray results;
  FileSystem::FindFiles(Path::Combine(EmuFolders::UserResources, dir).c_str(), "*",
                        FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_RELATIVE_PATHS, &results);
  FileSystem::FindFiles(Path::Combine(EmuFolders::Resources, dir).c_str(), "*",
                        FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_RELATIVE_PATHS | FILESYSTEM_FIND_KEEP_ARRAY, &results);

  for (const auto& it : results)
  {
    const std::string_view name = Path::GetFileTitle(it.FileName);
    if (std::any_of(options.begin(), options.end(), [&name](const auto& it) { return it.first == name; }))
      continue;

    options.emplace_back(name, current_value == name);
  }

  return options;
}

bool FullscreenUI::LoadBackgroundShader(const std::string& path, Error* error)
{
  std::optional<std::string> shader_body = FileSystem::ReadFileToString(path.c_str(), error);
  if (!shader_body.has_value())
    return false;

  const std::string::size_type main_pos = shader_body->find("void main()");
  if (main_pos == std::string::npos)
  {
    Error::SetStringView(error, "main() definition not found in shader.");
    return false;
  }

  const ShaderGen shadergen(g_gpu_device->GetRenderAPI(), GPUShaderLanguage::GLSLVK, false, false);
  const auto uniforms = {"vec2 u_display_size", "vec2 u_rcp_display_size", "vec4 u_accent_color", "vec4 u_prerotation",
                         "float u_time",        "float u_light_theme"};

  // Prerotation is applied to the position, so v_tex0 is always in the window's orientation.
  std::stringstream shader;
  shadergen.WriteHeader(shader);
  shadergen.DeclareUniformBuffer(shader, uniforms, true);
  shadergen.DeclareVertexEntryPoint(shader, {}, 0, 1, {}, true);
  shader << R"( {
    v_tex0 = vec2(float((v_id << 1) & 2u), float(v_id & 2u));
    v_pos = vec4(v_tex0 * vec2(2.0f, -2.0f) + vec2(-1.0f, 1.0f), 0.0f, 1.0f);
    v_pos.xy = u_prerotation.xy * v_pos.x + u_prerotation.zw * v_pos.y;
    #if API_VULKAN
      v_pos.y = -v_pos.y;
    #endif
  })";
  std::unique_ptr<GPUShader> vs =
    g_gpu_device->CreateShader(GPUShaderStage::Vertex, GPUShaderLanguage::GLSLVK, shader.str(), error);
  if (!vs)
    return false;

  shader.str(std::string());
  shadergen.WriteHeader(shader, false, false, false);
  shadergen.DeclareUniformBuffer(shader, uniforms, true);
  if (main_pos > 0)
    shader << std::string_view(shader_body.value()).substr(0, main_pos);
  shadergen.DeclareFragmentEntryPoint(shader, 0, 1);
  shader << std::string_view(shader_body.value()).substr(main_pos + 11);

  std::unique_ptr<GPUShader> fs =
    g_gpu_device->CreateShader(GPUShaderStage::Fragment, GPUShaderLanguage::GLSLVK, shader.str(), error);
  if (!fs)
    return false;

  GPUPipeline::GraphicsConfig plconfig = {};
  plconfig.primitive = GPUPipeline::Primitive::Triangles;
  plconfig.rasterization = GPUPipeline::RasterizationState::GetNoCullState();
  plconfig.depth = GPUPipeline::DepthState::GetNoTestsState();
  plconfig.blend = GPUPipeline::BlendState::GetNoBlendingState();
  plconfig.geometry_shader = nullptr;
  plconfig.depth_format = GPUTextureFormat::Unknown;
  plconfig.render_pass_flags = GPUPipeline::NoRenderPassFlags;
  plconfig.layout = GPUPipeline::Layout::SingleTextureAndPushConstants;
  plconfig.SetTargetFormats(g_gpu_device->HasMainSwapChain() ? g_gpu_device->GetMainSwapChain()->GetFormat() :
                                                               GPUTextureFormat::RGBA8);
  plconfig.vertex_shader = vs.get();
  plconfig.fragment_shader = fs.get();
  s_locals.app_background_shader = g_gpu_device->CreatePipeline(plconfig, error);
  if (!s_locals.app_background_shader)
    return false;

  s_locals.app_background_load_time = Timer::GetCurrentValue();
  return true;
}

void FullscreenUI::DrawShaderBackgroundCallback(const ImDrawList* parent_list, const ImDrawCmd* cmd, u32 base_vertex,
                                                u32 base_index)
{
  if (!g_gpu_device->HasMainSwapChain())
    return;

  struct alignas(16) Uniforms
  {
    float u_display_size[2];
    float u_rcp_display_size[2];
    float u_accent_color[4];
    float u_prerotation[4];
    float u_time;
    float u_light_theme;
  };

  // Clip space matrix for the prerotation, same as ImGui's projection: horizontal mirror, then Z rotation.
  // Stored as the two columns, i.e. the transformed X and Y axes.
  static constexpr const float prerotation_matrices[8][4] = {
    {1.0f, 0.0f, 0.0f, 1.0f},  {0.0f, -1.0f, 1.0f, 0.0f}, {-1.0f, 0.0f, 0.0f, -1.0f}, {0.0f, 1.0f, -1.0f, 0.0f},
    {-1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 1.0f, 0.0f},  {1.0f, 0.0f, 0.0f, -1.0f},  {0.0f, -1.0f, -1.0f, 0.0f},
  };

  const GPUSwapChain* const swap_chain = g_gpu_device->GetMainSwapChain();
  const GSVector2 display_size = GSVector2(swap_chain->GetSizeVec());
  Uniforms uniforms;
  GSVector2::store<true>(uniforms.u_display_size, display_size);
  GSVector2::store<true>(uniforms.u_rcp_display_size, GSVector2::cxpr(1.0f) / display_size);
  uniforms.u_time =
    static_cast<float>(Timer::ConvertValueToSeconds(Timer::GetCurrentValue() - s_locals.app_background_load_time));
  uniforms.u_light_theme = UIStyle.IsDarkTheme ? 0.0f : 1.0f;
  GSVector4::store<true>(uniforms.u_accent_color, GSVector4::unorm8(UIStyle.BackgroundShaderTint));
  GSVector4::store<true>(
    uniforms.u_prerotation,
    GSVector4::load<false>(prerotation_matrices[static_cast<size_t>(swap_chain->GetPreRotation())]));

  g_gpu_device->SetPipeline(s_locals.app_background_shader.get());
  g_gpu_device->SetTextureSampler(0, nullptr, nullptr);
  g_gpu_device->DrawWithPushConstants(3, 0, &uniforms, sizeof(uniforms));
}

bool FullscreenUI::LoadBackgroundImage(const std::string& path, Error* error)
{
  Image image;
  if (!image.LoadFromFile(path.c_str(), error))
    return false;

  s_locals.app_background_texture = g_gpu_device->FetchAndUploadTextureImage(image, GPUTexture::Flags::None, error);
  if (!s_locals.app_background_texture)
    return false;

  return true;
}

void FullscreenUI::DrawBackground()
{
  if (!s_locals.background_loaded)
    UpdateBackground();

  if (s_locals.app_background_shader)
  {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddCallback(&FullscreenUI::DrawShaderBackgroundCallback, nullptr);
  }
  else if (s_locals.app_background_texture)
  {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const ImRect uv_rect = FitImage(size, ImVec2(static_cast<float>(s_locals.app_background_texture->GetWidth()),
                                                 static_cast<float>(s_locals.app_background_texture->GetHeight())));
    dl->AddImage(s_locals.app_background_texture.get(), ImVec2(0.0f, 0.0f), size, uv_rect.Min, uv_rect.Max);
  }
}

u32 FullscreenUI::GetTransparentBackgroundColor(u32 no_background_color /* = UIStyle.BackgroundColor */)
{
  // use transparent colour if background is visible for things like game list
  if (!HasBackground())
    return ModAlpha(no_background_color, GetBackgroundAlpha());
  else
    return 0;
}

u32 FullscreenUI::GetPageBackgroundColor()
{
  // light themes draw directly over the menu background, rather than washing it out
  return (UIStyle.IsDarkTheme || VideoThread::HasGPUBackend()) ?
           ModAlpha(UIStyle.BackgroundColor, GetBackgroundAlpha()) :
           GetTransparentBackgroundColor();
}

bool FullscreenUI::ShouldOpenToGameList()
{
  return Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIOpenToGameList", false);
}

void FullscreenUI::DrawLandingTemplate(ImVec2* menu_pos, ImVec2* menu_size)
{
  const ImGuiIO& io = ImGui::GetIO();
  const ImVec2 heading_size = ImVec2(
    io.DisplaySize.x, UIStyle.LargeFontSize + (LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING) * 2.0f) + LayoutScale(2.0f));
  *menu_pos = ImVec2(0.0f, heading_size.y);
  *menu_size = ImVec2(io.DisplaySize.x, io.DisplaySize.y - heading_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT));

  if (BeginFullscreenWindow(ImVec2(0.0f, 0.0f), heading_size, "landing_heading", 0))
  {
    ImFont* const heading_font = UIStyle.Font;
    static constexpr const float& heading_font_size = UIStyle.LargeFontSize;
    static constexpr const float& heading_font_weight = UIStyle.BoldFontWeight;
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    SmallString heading_str;

    const u32 text_color = ImGui::GetColorU32(UIStyle.BackgroundTextColor);

    // draw branding
    {
      const ImVec2 logo_pos = LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING, LAYOUT_MENU_BUTTON_Y_PADDING);
      const ImVec2 logo_size = ImVec2(UIStyle.LargeFontSize, UIStyle.LargeFontSize);
      GPUTexture* const logo_texture = GetUserThemeableTexture("images/duck.png", {}, nullptr, logo_size);
      dl->AddImage(logo_texture, logo_pos, logo_pos + logo_size);

      const std::string_view heading_text = "DuckStation";
      const ImVec2 text_size = heading_font->CalcTextSizeA(heading_font_size, heading_font_weight, FLT_MAX, 0.0f,
                                                           IMSTR_START_END(heading_text));
      const ImVec2 text_pos = ImVec2(logo_pos.x + logo_size.x + LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING), logo_pos.y);
      RenderShadowedTextClipped(dl, heading_font, heading_font_size, heading_font_weight, text_pos,
                                text_pos + text_size, text_color, heading_text, &text_size);
    }

    // draw time
    ImVec2 time_pos;
    {
      UpdateCurrentTimeString();

      const ImVec2 time_size = heading_font->CalcTextSizeA(heading_font_size, heading_font_weight, FLT_MAX, 0.0f,
                                                           IMSTR_START_END(s_locals.current_time_string));
      time_pos = ImVec2(heading_size.x - LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING) - time_size.x,
                        LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING));
      RenderShadowedTextClipped(dl, heading_font, heading_font_size, heading_font_weight, time_pos,
                                time_pos + time_size, text_color, s_locals.current_time_string, &time_size);
    }

    // draw achievements info
    if (Achievements::IsActive())
    {
      const auto lock = Achievements::GetLock();
      if (Achievements::IsLoggedIn())
      {
        // Drawn right-to-left from the time.
        float right_x = time_pos.x - LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING);
        const auto draw_right_aligned = [&heading_font, &time_pos, &right_x, &dl](std::string_view text, u32 color) {
          const ImVec2 size =
            heading_font->CalcTextSizeA(heading_font_size, heading_font_weight, FLT_MAX, 0.0f, IMSTR_START_END(text));
          right_x -= size.x;
          const ImVec2 pos = ImVec2(right_x, time_pos.y);
          RenderShadowedTextClipped(dl, heading_font, heading_font_size, heading_font_weight, pos, pos + size, color,
                                    text, &size);
        };

        // Points, followed by casual points in the accent colour.
        const auto [points, casual_points] = Achievements::GetLoggedInUserPoints();
        draw_right_aligned(")", text_color);
        heading_str.format("{}", casual_points);
        draw_right_aligned(heading_str, ImGui::GetColorU32(UIStyle.SecondaryStrongColor));
        heading_str.format("{} (", points);
        draw_right_aligned(heading_str, text_color);

        // The trophy is drawn without a shadow, since it is a colour glyph and the shadow would be tinted.
        const std::string_view trophy_icon = ICON_EMOJI_TROPHY;
        const ImVec2 trophy_size = heading_font->CalcTextSizeA(heading_font_size, heading_font_weight, FLT_MAX, 0.0f,
                                                               IMSTR_START_END(trophy_icon));
        right_x -= trophy_size.x + LayoutScale(4.0f);
        dl->AddText(heading_font, heading_font_size, heading_font_weight, ImVec2(right_x, time_pos.y), text_color,
                    IMSTR_START_END(trophy_icon));

        right_x -= LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING);
        draw_right_aligned(Achievements::GetLoggedInUserName(), text_color);

        if (const std::string& badge_path = Achievements::GetLoggedInUserIconURL(); !badge_path.empty())
        {
          const ImVec2 badge_size = ImVec2(UIStyle.LargeFontSize, UIStyle.LargeFontSize);
          const ImVec2 badge_pos =
            ImVec2(right_x - badge_size.x - LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING), time_pos.y);

          dl->AddImage(reinterpret_cast<ImTextureID>(GetCachedTextureAsync(badge_path)), badge_pos,
                       badge_pos + badge_size);
        }
      }
    }
  }
  EndFullscreenWindow();

  // Like the heading, the footer is drawn directly over the background.
  SetFullscreenFooterBackground(FooterBackground::None);
}

void FullscreenUI::DrawLandingWindow()
{
  ImVec2 menu_pos, menu_size;
  DrawLandingTemplate(&menu_pos, &menu_size);

  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.BackgroundTextColor);

  if (BeginHorizontalMenu("landing_window", menu_pos, menu_size, GetTransparentBackgroundColor(), 4))
  {
    ResetFocusHere();

    if (UserThemeableHorizontalButton("fullscreenui/game-list.png", "fullscreenui/game-list.svg", FSUI_VSTR("Library"),
                                      FSUI_VSTR("Launch a game from images scanned from your game directories.")))
    {
      BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, &SwitchToGameList);
    }

    ImGui::SetItemDefaultFocus();

    if (UserThemeableHorizontalButton(
          "fullscreenui/start-disc.png", "fullscreenui/start-disc.svg", FSUI_VSTR("Start Game"),
          FSUI_VSTR("Launch a game from a file, disc, or starts the console without any disc inserted.")))
    {
      BeginTransition([]() { SwitchToMainWindow(MainWindowType::StartGame); });
    }

    if (UserThemeableHorizontalButton("fullscreenui/settings.png", "fullscreenui/settings.svg", FSUI_VSTR("Settings"),
                                      FSUI_VSTR("Changes settings for the application.")))
    {
      BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, []() { SwitchToSettings(); });
    }

    if (UserThemeableHorizontalButton("fullscreenui/exit.png", "fullscreenui/exit.svg", FSUI_VSTR("Exit"),
                                      FSUI_VSTR("Return to desktop mode, or exit the application.")) ||
        (!AreAnyDialogsOpen() && WantsToCloseMenu()))
    {
      BeginTransition([]() { SwitchToMainWindow(MainWindowType::Exit); });
    }
  }
  EndHorizontalMenu();

  ImGui::PopStyleColor();

  if (!AreAnyDialogsOpen())
  {
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadBack, false) || ImGui::IsKeyPressed(ImGuiKey_F1, false))
    {
      EnqueueSoundEffect(SFX_NAV_ACTIVATE);
      OpenCustomDialog(0, "##about_duckstation", LAYOUT_LARGE_POPUP_PADDING, LAYOUT_LARGE_POPUP_ROUNDING,
                       ImVec2(1100.0f, 0.0f), ImVec2(0.0f, 400.0f), &DrawAboutWindow);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false) || ImGui::IsKeyPressed(ImGuiKey_F3, false))
    {
      EnqueueSoundEffect(SFX_NAV_ACTIVATE);
      DoResume();
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadMenu, false) || ImGui::IsKeyPressed(ImGuiKey_F11, false))
    {
      DoToggleFullscreen();
    }
  }

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_XBOX_DPAD_LEFT_RIGHT, FSUI_VSTR("Navigate")),
                                       std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_BURGER_MENU, FSUI_VSTR("Resume Last Session"))},
                            std::array{std::make_pair(ICON_PF_SHARE_CAPTURE, FSUI_VSTR("About")),
                                       std::make_pair(ICON_PF_BUTTON_X, FSUI_VSTR("Toggle Fullscreen")),
                                       std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Exit"))});
  }
  else
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_ARROW_LEFT ICON_PF_ARROW_RIGHT, FSUI_VSTR("Navigate")),
                                       std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_F3, FSUI_VSTR("Resume Last Session"))},
                            std::array{std::make_pair(ICON_PF_F1, FSUI_VSTR("About")),
                                       std::make_pair(ICON_PF_F11, FSUI_VSTR("Toggle Fullscreen")),
                                       std::make_pair(ICON_PF_ESC, FSUI_VSTR("Exit"))});
  }
}

void FullscreenUI::DrawStartGameWindow()
{
  ImVec2 menu_pos, menu_size;
  DrawLandingTemplate(&menu_pos, &menu_size);

  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.BackgroundTextColor);

  if (BeginHorizontalMenu("start_game_window", menu_pos, menu_size, GetTransparentBackgroundColor(), 4))
  {
    ResetFocusHere();

    if (UserThemeableHorizontalButton("fullscreenui/start-file.png", "fullscreenui/start-file.svg",
                                      FSUI_VSTR("Start File"),
                                      FSUI_VSTR("Launch a game by selecting a file/disc image.")))
    {
      DoStartFile();
    }

    if (UserThemeableHorizontalButton("fullscreenui/start-disc.png", "fullscreenui/start-disc.svg",
                                      FSUI_VSTR("Start Disc"),
                                      FSUI_VSTR("Start a game from a disc in your PC's DVD drive.")))
    {
      DoStartDisc();
    }

    if (UserThemeableHorizontalButton("fullscreenui/start-bios.png", "fullscreenui/start-bios.svg",
                                      FSUI_VSTR("Start BIOS"),
                                      FSUI_VSTR("Start the console without any disc inserted.")))
    {
      DoStartBIOS();
    }

    if (UserThemeableHorizontalButton("fullscreenui/back-icon.png", "fullscreenui/back-icon.svg", FSUI_VSTR("Back"),
                                      FSUI_VSTR("Return to the previous menu.")) ||
        (!AreAnyDialogsOpen() && WantsToCloseMenu()))
    {
      ReturnToPreviousWindow();
    }
  }
  EndHorizontalMenu();

  ImGui::PopStyleColor();

  if (!AreAnyDialogsOpen())
  {
    if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadMenu, false) || ImGui::IsKeyPressed(ImGuiKey_F1, false))
    {
      EnqueueSoundEffect(SFX_NAV_ACTIVATE);
      OpenSaveStateSelector(std::string(), std::string(), true);
    }
  }

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_XBOX_DPAD_LEFT_RIGHT, FSUI_VSTR("Navigate")),
                                       std::make_pair(ICON_PF_BUTTON_Y, FSUI_VSTR("Load Global State")),
                                       std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Back"))});
  }
  else
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_ARROW_LEFT ICON_PF_ARROW_RIGHT, FSUI_VSTR("Navigate")),
                                       std::make_pair(ICON_PF_F1, FSUI_VSTR("Load Global State")),
                                       std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_ESC, FSUI_VSTR("Back"))});
  }
}

void FullscreenUI::DrawExitWindow()
{
  ImVec2 menu_pos, menu_size;
  DrawLandingTemplate(&menu_pos, &menu_size);

  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.BackgroundTextColor);

  if (BeginHorizontalMenu("exit_window", menu_pos, menu_size, GetTransparentBackgroundColor(), 3))
  {
    ResetFocusHere();

    if (UserThemeableHorizontalButton("fullscreenui/back-icon.png", "fullscreenui/back-icon.svg", FSUI_VSTR("Back"),
                                      FSUI_VSTR("Return to the previous menu.")) ||
        WantsToCloseMenu())
    {
      ReturnToPreviousWindow();
    }

    if (UserThemeableHorizontalButton("fullscreenui/exit.png", "fullscreenui/exit.svg", FSUI_VSTR("Exit DuckStation"),
                                      FSUI_VSTR("Completely exits the application, returning you to your desktop.")))
    {
      DoRequestExit();
    }

    if (UserThemeableHorizontalButton("fullscreenui/desktop-mode.png", "fullscreenui/desktop-mode.svg",
                                      FSUI_VSTR("Desktop Mode"),
                                      FSUI_VSTR("Exits Big Picture mode, returning to the desktop interface.")))
    {
      DoDesktopMode();
    }
  }
  EndHorizontalMenu();

  ImGui::PopStyleColor();

  SetStandardSelectionFooterText(true);
}

float FullscreenUI::GetBackgroundAlpha()
{
  if (VideoThread::HasGPUBackend())
  {
    // reduce background opacity when changing postfx settings
    if (GetCurrentMainWindow() == MainWindowType::Settings && GetCurrentSettingsPage() == SettingsPage::PostProcessing)
    {
      return 0.50f;
    }
    else
    {
      return UIStyle.IsDarkTheme ? 0.90f : 0.92f;
    }
  }
  else
  {
    return HasBackground() ? (UIStyle.IsDarkTheme ? 0.5f : 0.9f) : 1.0f;
  }
}

void FullscreenUI::DrawPauseMenu()
{
  static constexpr auto switch_submenu = [](PauseSubMenu submenu) {
    s_locals.current_pause_submenu = submenu;
    QueueResetFocus(FocusResetType::ViewChanged);
  };

  static constexpr float top_bar_height = 90.0f;
  static constexpr float top_bar_padding = 10.0f;

  SmallString buffer;

  ImDrawList* const dl = ImGui::GetBackgroundDrawList();
  const ImVec2 display_size(ImGui::GetIO().DisplaySize);
  const ImU32 title_text_color = ImGui::GetColorU32(UIStyle.BackgroundTextColor);
  const ImU32 text_color = ImGui::GetColorU32(DarkerColor(UIStyle.BackgroundTextColor, 0.85f));
  const ImU32 last_text_color = ImGui::GetColorU32(DarkerColor(DarkerColor(UIStyle.BackgroundTextColor, 0.85f)));

  // top bar
  const float scaled_top_bar_height = LayoutScale(top_bar_height);
  {
    const float scaled_text_spacing = LayoutScale(4.0f);
    const float scaled_top_bar_padding = LayoutScale(top_bar_padding);
    const ImVec2 top_bar_min = ImVec2(0.0f, 0.0f);
    const ImVec2 top_bar_max = ImVec2(display_size.x, scaled_top_bar_height);
    if (UIStyle.BlurMenuBackground && BeginBlurBackground(dl, top_bar_min, top_bar_max))
    {
      dl->AddRectFilled(top_bar_min, top_bar_max, ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundColor, 1.0f)), 0.0f);
      EndBlurBackground(dl);
    }
    else
    {
      dl->AddRectFilled(top_bar_min, top_bar_max, ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundColor, 0.95f)), 0.0f);
    }

    const std::string& game_title = VideoThread::GetGameTitle();
    const std::string& game_serial = VideoThread::GetGameSerial();
    const std::string& game_path = VideoThread::GetGamePath();
    const float image_padding = LayoutScale(5.0f); // compensate for font baseline
    const float image_size = scaled_top_bar_height - scaled_top_bar_padding - scaled_top_bar_padding - image_padding;
    {
      // Use the running game's title, so the monogram matches the title shown next to it.
      const ImRect image_rect(scaled_top_bar_padding + image_padding, scaled_top_bar_padding + image_padding,
                              scaled_top_bar_padding + image_size, scaled_top_bar_padding + image_size);
      const auto lock = GameList::GetLock();
      if (const GameList::Entry* entry = GameList::GetEntryForPath(game_path))
        DrawGameListIcon(entry, game_title, dl, image_rect, IM_COL32(255, 255, 255, 255), GameList::IconSource::Cover);
      else
        DrawGeneratedArtwork(dl, image_rect, game_title, GameList::EntryType::Disc, true, IM_COL32(255, 255, 255, 255));
    }

    if (!game_serial.empty())
      buffer.format("{} - {}", game_serial, Path::GetFileName(game_path));
    else
      buffer.assign(Path::GetFileName(game_path));

    ImVec2 text_pos = ImVec2(scaled_top_bar_padding + image_size + scaled_top_bar_padding, scaled_top_bar_padding);
    RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, text_pos, display_size,
                              title_text_color, game_title);
    text_pos.y += UIStyle.LargeFontSize + scaled_text_spacing;

    if (Achievements::IsActive())
    {
      const auto lock = Achievements::GetLock();
      if (const std::string& rp = Achievements::GetRichPresenceString(); !rp.empty())
      {
        RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.MediumFontSize, UIStyle.BoldFontWeight, text_pos,
                                  display_size, text_color, rp);
        text_pos.y += UIStyle.MediumFontSize + scaled_text_spacing;
      }
    }

    RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, text_pos,
                              display_size, last_text_color, buffer);

    // current time / play time
    UpdateCurrentTimeString();

    ImVec2 text_size =
      UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, std::numeric_limits<float>::max(),
                                  -1.0f, IMSTR_START_END(s_locals.current_time_string));
    text_pos = ImVec2(display_size.x - scaled_top_bar_padding - text_size.x, scaled_top_bar_padding);
    RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, text_pos, display_size,
                              title_text_color, s_locals.current_time_string);
    text_pos.y += UIStyle.LargeFontSize + scaled_text_spacing;

    if (!game_serial.empty())
    {
      const std::time_t cached_played_time = GameList::GetCachedPlayedTimeForSerial(game_serial);
      const std::time_t session_time = static_cast<std::time_t>(System::GetSessionPlayedTime());

      buffer.format(FSUI_FSTR("Session: {}"), Host::FormatTimespan(session_time, true));
      text_size =
        UIStyle.Font->CalcTextSizeA(UIStyle.MediumFontSize, UIStyle.NormalFontWeight, std::numeric_limits<float>::max(),
                                    -1.0f, buffer.c_str(), buffer.end_ptr());
      text_pos.x = display_size.x - scaled_top_bar_padding - text_size.x;
      RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, text_pos,
                                display_size, text_color, buffer);
      text_pos.y += UIStyle.MediumFontSize + scaled_text_spacing;

      buffer.format(FSUI_FSTR("All Time: {}"), Host::FormatTimespan(cached_played_time + session_time, true));
      text_size = UIStyle.Font->CalcTextSizeA(UIStyle.MediumFontSize, UIStyle.NormalFontWeight,
                                              std::numeric_limits<float>::max(), -1.0f, IMSTR_START_END(buffer));
      text_pos.x = display_size.x - scaled_top_bar_padding - text_size.x;
      RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, text_pos,
                                display_size, text_color, buffer);
      text_pos.y += UIStyle.MediumFontSize + scaled_text_spacing;
    }
  }

  const ImVec2 window_size(LayoutScale(500.0f),
                           display_size.y - scaled_top_bar_height - LayoutScale(LAYOUT_FOOTER_HEIGHT));
  const ImVec2 window_pos(0.0f, scaled_top_bar_height);

  // background
  dl->AddRectFilled(ImVec2(0.0f, scaled_top_bar_height),
                    ImVec2(display_size.x, display_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT)),
                    ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundColor, 0.9f)));

  DrawAchievementsPauseMenuOverlays(scaled_top_bar_height);

  if (BeginFullscreenWindow(window_pos, window_size, "pause_menu", 0, 0.0f, ImVec2(10.0f, 10.0f),
                            ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                              ImGuiWindowFlags_NoScrollWithMouse))
  {
    static constexpr u32 submenu_item_count[] = {
      12, // None
      4,  // Exit
      3,  // Achievements
    };

    // reduce spacing to fit all the buttons
    ResetFocusHere();
    BeginMenuButtons(submenu_item_count[static_cast<u32>(s_locals.current_pause_submenu)], 1.0f,
                     LAYOUT_MENU_BUTTON_X_PADDING, 8.5f, 0.0f, 3.0f);

    switch (s_locals.current_pause_submenu)
    {
      case PauseSubMenu::None:
      {
        // NOTE: Menu close must come first, because otherwise VM destruction options will race.
        const bool has_game = VideoThread::HasGPUBackend();

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_PLAY, "Resume Game")) ||
            (!AreAnyDialogsOpen() && WantsToCloseMenu()))
        {
          ClosePauseMenu(TransitionEffect::ZoomOut);
        }
        ImGui::SetItemDefaultFocus();

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_FORWARD, "Toggle Fast Forward")))
        {
          ClosePauseMenu(TransitionEffect::ZoomOut);
          DoToggleFastForward();
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_PF_DOWNLOAD, "Load State"), has_game))
          OpenSaveStateSelector(VideoThread::GetGameSerial(), VideoThread::GetGamePath(), true);

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_PF_DISKETTE, "Save State"), has_game))
          OpenSaveStateSelector(VideoThread::GetGameSerial(), VideoThread::GetGamePath(), false);

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_BACKWARD, "Rewind"),
                                     has_game && System::GetAvailableRewindSlots() > 0))
        {
          BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, &SwitchToRewind);
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_PF_GAMEPAD_ALT, "Toggle Analog")))
        {
          ClosePauseMenu(TransitionEffect::ZoomOut);
          DoToggleAnalogMode();
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_WRENCH, "Game Properties"),
                                     has_game && GameList::CanEditGameSettingsForPath(VideoThread::GetGamePath(),
                                                                                      VideoThread::GetGameSerial())))
        {
          BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, []() { SwitchToGameSettings(); });
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_TROPHY, "Achievements"),
                                     Achievements::HasAchievementsOrLeaderboards()))
        {
          // skip second menu and go straight to cheevos if there's no lbs
          if (!Achievements::HasLeaderboards())
            BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, []() { SwitchToAchievements(); });
          else
            BeginTransition([]() { switch_submenu(PauseSubMenu::Achievements); });
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_CAMERA, "Save Screenshot")))
        {
          Host::RunOnCoreThread([]() { System::SaveScreenshot(); });
          ClosePauseMenu(TransitionEffect::ZoomOut);
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Change Disc")))
          Host::RunOnCoreThread([]() { BeginChangeDiscOnCoreThread(false); });

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_SLIDERS, "Settings")))
          BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, []() { SwitchToSettings(); });

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_POWER_OFF, "Close Game")))
        {
          // skip submenu when we can't save anyway
          if (!has_game)
            RequestShutdown(false);
          else
            BeginTransition([]() { switch_submenu(PauseSubMenu::Exit); });
        }
      }
      break;

      case PauseSubMenu::Exit:
      {
        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_PF_NAVIGATION_BACK, "Back To Pause Menu")) ||
            WantsToCloseMenu())
        {
          BeginTransition([]() { switch_submenu(PauseSubMenu::None); });
        }
        else
        {
          ImGui::SetItemDefaultFocus();
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_ARROWS_ROTATE, "Restart Game")))
          RequestRestart();

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_FLOPPY_DISK, "Close and Save State")))
          RequestShutdown(true);

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_POWER_OFF, "Close Without Saving")))
          RequestShutdown(false);
      }
      break;

      case PauseSubMenu::Achievements:
      {
        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_PF_NAVIGATION_BACK, "Back To Pause Menu")) ||
            WantsToCloseMenu())
        {
          BeginTransition([]() { switch_submenu(PauseSubMenu::None); });
        }
        else
        {
          ImGui::SetItemDefaultFocus();
        }

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_TROPHY, "Achievements")))
          BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, []() { SwitchToAchievements(); });

        if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_STOPWATCH, "Leaderboards")))
          BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME, []() { SwitchToLeaderboards(); });
      }
      break;
    }

    EndMenuButtons();
  }

  EndFullscreenWindow();

  SetFullscreenFooterBackground(FooterBackground::Solid);

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_XBOX_DPAD_UP_DOWN, FSUI_VSTR("Change Selection")),
                                       std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Return To Game"))});
  }
  else
  {
    SetFullscreenFooterText(std::array{
      std::make_pair(ICON_PF_ARROW_UP ICON_PF_ARROW_DOWN, FSUI_VSTR("Change Selection")),
      std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")), std::make_pair(ICON_PF_ESC, FSUI_VSTR("Return To Game"))});
  }
}

void FullscreenUI::InitializePlaceholderSaveStateListEntry(SaveStateListEntry* li, s32 slot, bool global)
{
  li->title = (global || slot > 0) ? fmt::format(global ? FSUI_FSTR("Global Slot {0}##global_slot_{0}") :
                                                          FSUI_FSTR("Game Slot {0}##game_slot_{0}"),
                                                 slot) :
                                     FSUI_STR("Quick Save");
  li->summary = FSUI_STR("No save present in this slot.");
  li->timestamp = 0;
  li->slot = slot;
  li->preview_texture = {};
  li->global = global;
}

bool FullscreenUI::InitializeSaveStateListEntryFromSerial(SaveStateListEntry* li, const std::string& serial, s32 slot,
                                                          bool global)
{
  Error error;
  bool exists;
  std::string path = (global ? System::GetGlobalSaveStatePath(slot) : System::GetGameSaveStatePath(serial, slot));
  if (!InitializeSaveStateListEntryFromPath(li, std::move(path), slot, global, &error, &exists))
  {
    InitializePlaceholderSaveStateListEntry(li, slot, global);

    if (exists)
    {
      // Show error instead.
      li->summary = error.TakeDescription();
      return true;
    }

    return false;
  }

  return true;
}

bool FullscreenUI::InitializeSaveStateListEntryFromPath(SaveStateListEntry* li, std::string path, s32 slot, bool global,
                                                        Error* error, bool* exists)
{
  li->state_path = std::move(path);

  std::optional<ExtendedSaveStateInfo> ssi = System::GetExtendedSaveStateInfo(li->state_path.c_str(), error, exists);
  if (!ssi.has_value())
    return false;

  if (global)
  {
    li->title = fmt::format(FSUI_FSTR("Global Slot {0} - {1}##global_slot_{0}"), slot, ssi->serial);
  }
  else
  {
    li->title = (slot > 0) ? fmt::format(FSUI_FSTR("Game Slot {0}##game_slot_{0}"), slot) : FSUI_STR("Game Quick Save");
  }

  li->summary = fmt::format(FSUI_FSTR("Saved {}"), Host::FormatRelativeDateTime(ssi->timestamp, false, false));
  li->timestamp = ssi->timestamp;
  li->slot = slot;
  li->game_path = ssi->GetBootPath();
  li->global = global;
  if (ssi->screenshot.IsValid())
    li->preview_texture = g_gpu_device->FetchAndUploadTextureImage(ssi->screenshot);

  return true;
}

void FullscreenUI::ClearSaveStateEntryList()
{
  for (SaveStateListEntry& entry : s_locals.save_state_selector_slots)
    QueueTextureRecycle(std::move(entry.preview_texture));
  s_locals.save_state_selector_slots.clear();
}

u32 FullscreenUI::PopulateSaveStateListEntries(const std::string& serial,
                                               std::optional<ExtendedSaveStateInfo> undo_save_state, bool is_loading)
{
  ClearSaveStateEntryList();

  if (undo_save_state.has_value())
  {
    SaveStateListEntry li;
    li.title = FSUI_STR("Undo Load State");
    li.summary =
      fmt::format(FSUI_FSTR("Saved {}"), Host::FormatRelativeDateTime(undo_save_state->timestamp, false, false));
    if (undo_save_state->screenshot.IsValid())
      li.preview_texture = g_gpu_device->FetchAndUploadTextureImage(undo_save_state->screenshot);
    s_locals.save_state_selector_slots.push_back(std::move(li));
  }

  if (!serial.empty())
  {
    for (s32 i = 1; i <= System::PER_GAME_SAVE_STATE_SLOTS; i++)
    {
      SaveStateListEntry li;
      if (InitializeSaveStateListEntryFromSerial(&li, serial, i, false) || !is_loading)
        s_locals.save_state_selector_slots.push_back(std::move(li));
    }
  }

  if (System::AreGlobalSaveStatesEnabled())
  {
    for (s32 i = 1; i <= System::GLOBAL_SAVE_STATE_SLOTS; i++)
    {
      SaveStateListEntry li;
      if (InitializeSaveStateListEntryFromSerial(&li, serial, i, true) || !is_loading)
        s_locals.save_state_selector_slots.push_back(std::move(li));
    }
  }

  return static_cast<u32>(s_locals.save_state_selector_slots.size());
}

void FullscreenUI::OpenSaveStateSelector(const std::string& serial, const std::string& path, bool is_loading)
{
  if (VideoThread::HasGPUBackend())
  {
    // need to get the undo state, if any
    Host::RunOnCoreThread([serial = serial, is_loading]() {
      std::optional<ExtendedSaveStateInfo> undo_state;
      if (is_loading)
        undo_state = System::GetUndoSaveStateInfo();
      VideoThread::RunOnThread([serial = std::move(serial), undo_state = std::move(undo_state), is_loading]() mutable {
        if (PopulateSaveStateListEntries(serial, std::move(undo_state), is_loading) > 0)
        {
          s_locals.save_state_selector_loading = is_loading;
          BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME,
                          []() { SwitchToMainWindow(MainWindowType::SaveStateSelector); });
        }
        else
        {
          ShowToast(OSDMessageType::Info, {}, FSUI_STR("No save states found."));
        }
      });
    });
  }
  else
  {
    if (PopulateSaveStateListEntries(serial, std::nullopt, is_loading) > 0)
    {
      s_locals.save_state_selector_loading = is_loading;
      BeginTransition(TransitionEffect::ZoomIn, DEFAULT_TRANSITION_TIME,
                      []() { SwitchToMainWindow(MainWindowType::SaveStateSelector); });
    }
    else
    {
      ShowToast(OSDMessageType::Info, {}, FSUI_STR("No save states found."));
    }
  }
}

void FullscreenUI::RefreshSaveStateSelector()
{
  // Only reached in-game, by restoring a hidden selector. The game or its states may have changed since.
  Host::RunOnCoreThread([serial = VideoThread::GetGameSerial(), is_loading = s_locals.save_state_selector_loading]() {
    std::optional<ExtendedSaveStateInfo> undo_state;
    if (is_loading)
      undo_state = System::GetUndoSaveStateInfo();
    VideoThread::RunOnThread([serial = std::move(serial), undo_state = std::move(undo_state), is_loading]() mutable {
      // The selector closes itself if the list ends up empty.
      if (GetCurrentMainWindow() == MainWindowType::SaveStateSelector)
        PopulateSaveStateListEntries(serial, std::move(undo_state), is_loading);
    });
  });
}

void FullscreenUI::DrawSaveStateSelector()
{
  static constexpr auto do_load_state = [](const SaveStateListEntry& entry) {
    if (VideoThread::HasGPUBackend())
    {
      // Loading undo state?
      if (entry.state_path.empty())
      {
        Host::RunOnCoreThread(&System::UndoLoadState);
      }
      else
      {
        Host::RunOnCoreThread(
          [global = entry.global, slot = entry.slot]() { System::LoadStateFromSlot(global, slot); });
      }

      ClearSaveStateEntryList();
      ClosePauseMenu(TransitionEffect::Fade, LONG_TRANSITION_TIME);
    }
    else
    {
      DoStartPath(entry.game_path, entry.state_path);
    }
  };

  static constexpr auto do_save_state = [](const SaveStateListEntry& entry) {
    Host::RunOnCoreThread([slot = entry.slot, global = entry.global]() { System::SaveStateToSlot(global, slot); });
    ClearSaveStateEntryList();
    ClosePauseMenu(TransitionEffect::Fade, LONG_TRANSITION_TIME);
  };

  ImGuiIO& io = ImGui::GetIO();
  const ImVec2 heading_size = ImVec2(
    io.DisplaySize.x, UIStyle.LargeFontSize + (LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING) * 2.0f) + LayoutScale(2.0f));
  SaveStateListEntry* pressed_entry = nullptr;
  bool closed = false;

  // last state deleted?
  if (s_locals.save_state_selector_slots.empty())
    closed = true;

  if (BeginFullscreenWindow(ImVec2(0.0f, 0.0f), heading_size, "##save_state_selector_title",
                            ModAlpha(UIStyle.PrimaryColor, GetBackgroundAlpha()), 0.0f, ImVec2(), 0, true))
  {
    BeginNavBar();
    if (NavButton(ICON_PF_NAVIGATION_BACK, true, true))
      closed = true;

    NavTitle(s_locals.save_state_selector_loading ? FSUI_VSTR("Load State") : FSUI_VSTR("Save State"));
    EndNavBar();
  }

  EndFullscreenWindow();

  if (IsFocusResetFromWindowChange())
    ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));

  if (BeginFullscreenWindow(
        ImVec2(0.0f, heading_size.y),
        ImVec2(io.DisplaySize.x, io.DisplaySize.y - heading_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT)),
        "##save_state_selector_list", ModAlpha(UIStyle.BackgroundColor, GetBackgroundAlpha()), 0.0f,
        ImVec2(LAYOUT_MENU_WINDOW_X_PADDING, LAYOUT_MENU_WINDOW_Y_PADDING), 0, true) &&
      !s_locals.save_state_selector_slots.empty())
  {
    ResetFocusHere();
    BeginMenuButtons();

    const ImGuiStyle& style = ImGui::GetStyle();

    const float title_spacing = LayoutScale(10.0f);
    const float summary_spacing = LayoutScale(4.0f);
    const float item_spacing = LayoutScale(20.0f);
    const float item_width_with_spacing = std::floor(LayoutScale(LAYOUT_SCREEN_WIDTH / 4.0f));
    const float item_width = item_width_with_spacing - item_spacing;
    const float image_width = item_width - (style.FramePadding.x * 2.0f);
    const float image_height = image_width / 1.33f;
    const ImVec2 image_size(image_width, image_height);
    const float item_height = (style.FramePadding.y * 2.0f) + image_height + title_spacing + UIStyle.LargeFontSize +
                              summary_spacing + UIStyle.MediumFontSize;
    const ImVec2 item_size(item_width, item_height);
    const u32 grid_count_x = static_cast<u32>(std::floor(ImGui::GetContentRegionAvail().x / item_width_with_spacing));
    const float start_x =
      (static_cast<float>(ImGui::GetWindowWidth()) - (item_width_with_spacing * static_cast<float>(grid_count_x))) *
      0.5f;

    u32 grid_x = 0;
    ImGui::SetCursorPosX(start_x);
    for (u32 i = 0;;)
    {
      SaveStateListEntry& entry = s_locals.save_state_selector_slots[i];

      ImGuiWindow* window = ImGui::GetCurrentWindow();
      if (window->SkipItems)
      {
        i++;
        continue;
      }

      const ImGuiID id = window->GetID(static_cast<int>(i));
      const ImVec2 pos(window->DC.CursorPos);
      ImRect bb(pos, pos + item_size);
      ImGui::ItemSize(item_size);
      if (ImGui::ItemAdd(bb, id))
      {
        bool held;
        bool hovered;
        bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, 0);
        if (hovered)
          DrawMenuButtonFrame(bb.Min, bb.Max, held);

        bb.Min += style.FramePadding;
        bb.Max -= style.FramePadding;

        if (GPUTexture* const screenshot = entry.preview_texture.get())
        {
          const ImRect image_rect(
            CenterImage(ImRect(bb.Min, bb.Min + image_size), ImVec2(static_cast<float>(screenshot->GetWidth()),
                                                                    static_cast<float>(screenshot->GetHeight()))));

          ImGui::GetWindowDrawList()->AddImage(screenshot, image_rect.Min, image_rect.Max, ImVec2(0.0f, 0.0f),
                                               ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, 255));
        }
        else
        {
          DrawEmptySlotTile(ImGui::GetWindowDrawList(), ImRect(bb.Min, bb.Min + image_size), LayoutScale(8.0f));
        }

        const ImVec2 title_pos(bb.Min.x, bb.Min.y + image_height + title_spacing);
        const ImRect title_bb(title_pos, ImVec2(bb.Max.x, title_pos.y + UIStyle.LargeFontSize));
        RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, title_bb.Min,
                                  title_bb.Max, ImGui::GetColorU32(ImGuiCol_Text), entry.title, nullptr,
                                  ImVec2(0.0f, 0.0f), 0.0f, &title_bb);

        if (!entry.summary.empty())
        {
          const ImVec2 summary_pos(bb.Min.x, title_pos.y + UIStyle.LargeFontSize + summary_spacing);
          const ImRect summary_bb(summary_pos, ImVec2(bb.Max.x, summary_pos.y + UIStyle.MediumFontSize));
          RenderShadowedTextClipped(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, summary_bb.Min,
                                    summary_bb.Max, ImGui::GetColorU32(ImGuiCol_Text), entry.summary, nullptr,
                                    ImVec2(0.0f, 0.0f), 0.0f, &summary_bb);
        }

        if (pressed)
        {
          // avoid closing while drawing
          pressed_entry = &entry;
        }
        else if (hovered && (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
                             ImGui::IsKeyPressed(ImGuiKey_NavGamepadContextMenu, false) ||
                             ImGui::IsKeyPressed(ImGuiKey_F1, false)))
        {
          CancelPendingMenuClose();

          std::string title;
          if (s_locals.save_state_selector_loading)
            title = FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Load State");
          else
            title = FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Save State");

          ChoiceDialogOptions options;
          options.reserve(3);
          options.emplace_back(title, false);
          if (!entry.state_path.empty())
            options.emplace_back(FSUI_ICONVSTR(ICON_FA_FOLDER_MINUS, "Delete Save"), false);
          options.emplace_back(FSUI_ICONVSTR(ICON_FA_SQUARE_XMARK, "Close Menu"), false);

          OpenChoiceDialog(
            0, std::move(title), false, std::move(options),
            [i](s32 index, const std::string& title, bool checked) mutable {
              if (index < 0 || i >= s_locals.save_state_selector_slots.size())
                return;

              SaveStateListEntry& entry = s_locals.save_state_selector_slots[i];
              if (index == 0)
              {
                // load state
                if (s_locals.save_state_selector_loading)
                  do_load_state(entry);
                else
                  do_save_state(entry);
              }
              else if (!entry.state_path.empty() && index == 1)
              {
                // delete state
                if (!FileSystem::FileExists(entry.state_path.c_str()))
                {
                  ShowToast(OSDMessageType::Error, {},
                            fmt::format(FSUI_FSTR("{} does not exist."), RemoveHash(entry.title)));
                }
                else if (FileSystem::DeleteFile(entry.state_path.c_str()))
                {
                  ShowToast(OSDMessageType::Quick, {}, fmt::format(FSUI_FSTR("{} deleted."), RemoveHash(entry.title)));

                  // need to preserve the texture, since it's going to be drawn this frame
                  QueueTextureRecycle(std::move(entry.preview_texture));

                  if (s_locals.save_state_selector_loading)
                  {
                    s_locals.save_state_selector_slots.erase(s_locals.save_state_selector_slots.begin() + i);
                  }
                  else
                  {
                    entry.state_path = {};
                    InitializePlaceholderSaveStateListEntry(&entry, entry.slot, entry.global);
                  }
                }
                else
                {
                  ShowToast(OSDMessageType::Quick, {},
                            fmt::format(FSUI_FSTR("Failed to delete {}."), RemoveHash(entry.title)));
                }
              }
            });
        }
      }

      // avoid triggering imgui warning
      i++;
      if (i == s_locals.save_state_selector_slots.size())
        break;

      grid_x++;
      if (grid_x == grid_count_x)
      {
        grid_x = 0;
        ImGui::SetCursorPosX(start_x);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + item_spacing);
      }
      else
      {
        ImGui::SameLine(start_x + static_cast<float>(grid_x) * (item_width + item_spacing));
      }
    }

    EndMenuButtons();
    SetWindowNavWrapping(true, true);
  }

  EndFullscreenWindow();

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_XBOX_DPAD, FSUI_VSTR("Select State")),
                 std::make_pair(ICON_PF_BUTTON_Y, FSUI_VSTR("Delete State")),
                 std::make_pair(ICON_PF_BUTTON_A, s_locals.save_state_selector_loading ? FSUI_VSTR("Load State") :
                                                                                         FSUI_VSTR("Save State")),
                 std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Cancel"))});
  }
  else
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_ARROW_UP ICON_PF_ARROW_DOWN ICON_PF_ARROW_LEFT ICON_PF_ARROW_RIGHT,
                                FSUI_VSTR("Select State")),
                 std::make_pair(ICON_PF_F1, FSUI_VSTR("Delete State")),
                 std::make_pair(ICON_PF_ENTER, s_locals.save_state_selector_loading ? FSUI_VSTR("Load State") :
                                                                                      FSUI_VSTR("Save State")),
                 std::make_pair(ICON_PF_ESC, FSUI_VSTR("Cancel"))});
  }

  if (pressed_entry)
  {
    if (s_locals.save_state_selector_loading)
      do_load_state(*pressed_entry);
    else
      do_save_state(*pressed_entry);
  }
  else if ((!AreAnyDialogsOpen() && WantsToCloseMenu()) || closed)
  {
    ClearSaveStateEntryList();
    ReturnToPreviousWindow(TransitionEffect::ZoomOut);
  }
}

bool FullscreenUI::OpenLoadStateSelectorForGameResume(const GameList::Entry* entry)
{
  Error error;
  bool exists;
  SaveStateListEntry slentry;
  if (!InitializeSaveStateListEntryFromPath(&slentry, System::GetGameSaveStatePath(entry->serial, -1), -1, false,
                                            &error, &exists))
  {
    if (!exists)
      return false;

    OpenConfirmMessageDialog(
      0, ICON_EMOJI_NO_ENTRY_SIGN, FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Load Resume State"),
      fmt::format(
        FSUI_FSTR("A resume save state was found for this game, but it is corrupted and cannot be loaded:\n\n{}\n\n"
                  "Do you want to delete the save state and boot the game anyway?"),
        error.GetDescription()),
      [path = System::GetGameSaveStatePath(entry->serial, -1), game_path = entry->path](bool accepted) {
        if (accepted)
        {
          Error error;
          if (FileSystem::DeleteFile(path.c_str(), &error))
            ShowToast(OSDMessageType::Info, {}, FSUI_STR("Save state deleted."));
          else
            ShowToast(OSDMessageType::Error, FSUI_STR("Failed to delete save state."), error.TakeDescription());

          DoStartPath(std::move(game_path));
        }
      },
      FSUI_ICONSTR(ICON_FA_FOLDER_MINUS, "Delete And Boot"), FSUI_ICONSTR(ICON_FA_XMARK, "Cancel"));
    ClearSaveStateEntryList();
    return true;
  }

  slentry.game_path = entry->path;
  s_locals.save_state_selector_slots.push_back(std::move(slentry));
  OpenResumeStateSelector();
  return true;
}

void FullscreenUI::OpenResumeStateSelector()
{
  OpenCustomDialog(0, "##resume_state_selector", 30.0f, 40.0f, ImVec2(850.0f, 0.0f), ImVec2(0.0f, 300.0f),
                   &DrawResumeStateSelector, &ClearSaveStateEntryList);
}

void FullscreenUI::DrawResumeStateSelector()
{
  SaveStateListEntry& entry = s_locals.save_state_selector_slots.front();

  SmallString sick;
  sick.format(FSUI_FSTR("Do you want to continue from the automatic save created {}?"),
              Host::FormatRelativeDateTime(entry.timestamp, false, false));
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  TextAlignedMultiLine(0.5f, IMSTR_START_END(sick));
  ImGui::PopFont();

  const GPUTexture* image = entry.preview_texture ? entry.preview_texture.get() : GetPlaceholderTexture();
  const float image_height = LayoutScale(400.0f);
  const float image_width =
    image_height * (static_cast<float>(image->GetWidth()) / static_cast<float>(image->GetHeight()));
  const ImVec2 pos(ImGui::GetCursorScreenPos() +
                   ImVec2((ImGui::GetCurrentWindow()->WorkRect.GetWidth() - image_width) * 0.5f, LayoutScale(20.0f)));
  const ImRect image_bb(pos, pos + ImVec2(image_width, image_height));
  ImGui::GetWindowDrawList()->AddImage(
    static_cast<ImTextureID>(entry.preview_texture ? entry.preview_texture.get() : GetPlaceholderTexture()),
    image_bb.Min, image_bb.Max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
    ImGui::GetColorU32(IM_COL32(255, 255, 255, 255)));

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + image_height + LayoutScale(40.0f));

  ResetFocusHere();
  BeginHorizontalMenuButtons(4);

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Load State"), true, LAYOUT_CENTER_ALIGN_TEXT))
  {
    std::string game_path = std::move(entry.game_path);
    std::string state_path = std::move(entry.state_path);
    ClearSaveStateEntryList();
    CloseCurrentDialogImmediately();
    DoStartPath(std::move(game_path), std::move(state_path));
  }

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_PLAY, "Clean Boot"), true, LAYOUT_CENTER_ALIGN_TEXT))
  {
    std::string game_path = std::move(entry.game_path);
    ClearSaveStateEntryList();
    CloseCurrentDialogImmediately();
    DoStartPath(std::move(game_path));
  }

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_TRASH, "Delete State"), true, LAYOUT_CENTER_ALIGN_TEXT))
  {
    Error error;
    if (FileSystem::DeleteFile(entry.state_path.c_str(), &error))
    {
      ShowToast(OSDMessageType::Info, {}, FSUI_STR("Save state deleted."));

      std::string game_path = std::move(entry.game_path);
      ClearSaveStateEntryList();
      CloseCurrentDialogImmediately();
      DoStartPath(std::move(game_path));
    }
    else
    {
      ShowToast(OSDMessageType::Error, FSUI_STR("Failed to delete save state."), error.TakeDescription());
    }
  }

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_SQUARE_XMARK, "Cancel"), true, LAYOUT_CENTER_ALIGN_TEXT))
    CloseCurrentDialog();

  EndHorizontalMenuButtons();

  SetStandardSelectionFooterText(false);
}

//////////////////////////////////////////////////////////////////////////
// Rewinding
//////////////////////////////////////////////////////////////////////////

std::string FullscreenUI::GetRewindTimeString(float seconds_behind, bool short_time)
{
  if (seconds_behind < 0.05f) // would be displayed as 0.0
    return FSUI_STR("Now");

  if (seconds_behind < 60.0f)
    return fmt::format(short_time ? FSUI_FSTR("-{:.1f}s") : FSUI_FSTR("{:.1f} seconds ago"), seconds_behind);

  const u32 total_seconds = static_cast<u32>(seconds_behind);
  return fmt::format(short_time ? FSUI_FSTR("-{0}m {1}s") : FSUI_FSTR("{0}m {1}s ago"), total_seconds / 60,
                     total_seconds % 60);
}

void FullscreenUI::SetRewindScreenshotTexture(RewindScreenshotCacheEntry& entry, u32 rewind_slot,
                                              const System::RewindSlotMetadata& metadata, bool short_time)
{
  if (entry.slot == rewind_slot)
    return;

  entry.slot = rewind_slot;

  // Use gameplay time instead of wall-clock time, so that time spent paused doesn't count.
  const float seconds_behind =
    static_cast<float>(System::GetFrameNumber() - metadata.frame_number) / System::GetVideoFrameRate();
  entry.time_summary = GetRewindTimeString(seconds_behind, short_time);

  if (metadata.screenshot_width == 0 || metadata.screenshot_height == 0)
  {
    g_gpu_device->RecycleTexture(std::move(entry.texture));
    return;
  }

  if (!g_gpu_device->ResizeTexture(&entry.texture, metadata.screenshot_width, metadata.screenshot_height,
                                   GPUTexture::Type::Texture, GPUTextureFormat::RGBA8, GPUTexture::Flags::None, false))
  {
    g_gpu_device->RecycleTexture(std::move(entry.texture));
    return;
  }

  if (!entry.texture->Update(0, 0, metadata.screenshot_width, metadata.screenshot_height,
                             metadata.screenshot_data.data(), metadata.screenshot_width * sizeof(u32)))
  {
    ERROR_LOG("Failed to upload rewind screenshot");
    g_gpu_device->RecycleTexture(std::move(entry.texture));
  }
}

void FullscreenUI::ClearRewindScreenshotCache()
{
  static constexpr auto clear_slot = [](RewindScreenshotCacheEntry& entry) {
    entry.slot = std::numeric_limits<u32>::max();
    entry.time_summary = {};
    if (entry.texture)
      QueueTextureRecycle(std::move(entry.texture));
  };

  for (RewindScreenshotCacheEntry& cache : s_locals.rewind_screenshot_cache)
    clear_slot(cache);

  clear_slot(s_locals.selected_rewind_screenshot_cache);
  s_locals.rewind_screenshot_count = 0;
}

void FullscreenUI::ToggleRewindWindow()
{
  if (!System::IsValid() || System::GetRewindSlotCount() == 0)
    return;

  PauseAndToggleMenuFromCoreThread(MainWindowType::Rewind, &FullscreenUI::SwitchToRewind);
}

void FullscreenUI::SwitchToRewind()
{
  const u32 available_slots = VideoThread::HasGPUBackend() ? System::GetAvailableRewindSlots() : 0;
  if (available_slots == 0) [[unlikely]]
  {
    ShowToast(OSDMessageType::Info, {}, FSUI_STR("No rewind states are available yet."));
    ClosePauseMenuImmediately();
    return;
  }

  // get all screenshots
  System::FlushRewindScreenshots();

  // Spread the thumbnails evenly over the available slots, so that they line up with the timeline. The leftmost
  // thumbnail is always the earliest state, and the rightmost is the most recent.
  ClearRewindScreenshotCache();
  const u32 num_thumbnails = std::min(available_slots, MAX_REWIND_SCREENSHOTS);
  s_locals.rewind_screenshot_count = static_cast<u8>(num_thumbnails);
  for (u32 i = 0; i < num_thumbnails; i++)
  {
    const u32 slot =
      (num_thumbnails > 1) ? static_cast<u32>((static_cast<u64>(i) * (available_slots - 1)) / (num_thumbnails - 1)) : 0;
    SetRewindScreenshotTexture(s_locals.rewind_screenshot_cache[i], slot, System::GetRewindSlotMetadata(slot), true);
  }

  // start at the most recent slot
  s_locals.rewind_selected_slot = available_slots - 1;
  s_locals.rewind_wheel_accum = 0.0f;
  SetRewindScreenshotTexture(s_locals.selected_rewind_screenshot_cache, s_locals.rewind_selected_slot,
                             System::GetRewindSlotMetadata(s_locals.rewind_selected_slot), false);
  SwitchToMainWindow(MainWindowType::Rewind);
}

void FullscreenUI::DrawRewindWindow()
{
  static constexpr float MIN_IMAGE_ASPECT_RATIO = 4.0f / 3.0f;

  // shouldn't happen...
  const u32 available_slots = VideoThread::HasGPUBackend() ? System::GetAvailableRewindSlots() : 0;
  if (available_slots == 0) [[unlikely]]
  {
    ClearRewindScreenshotCache();
    ClosePauseMenu();
    return;
  }

  // slots can be invalidated underneath us, e.g. settings change
  s_locals.rewind_selected_slot = std::min(s_locals.rewind_selected_slot, available_slots - 1);

  if (!AreAnyDialogsOpen())
  {
    // single step with the dpad/shoulder buttons/arrow keys, larger steps with the triggers/page up/down
    const u32 large_step = std::max(available_slots / 10, 1u);
    const u32 prev_selected_slot = s_locals.rewind_selected_slot;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) ||
        ImGui::IsKeyPressed(ImGuiKey_NavGamepadTweakSlow, true) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true))
    {
      s_locals.rewind_selected_slot -= std::min(s_locals.rewind_selected_slot, 1u);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) ||
             ImGui::IsKeyPressed(ImGuiKey_NavGamepadTweakFast, true) || ImGui::IsKeyPressed(ImGuiKey_RightArrow, true))
    {
      s_locals.rewind_selected_slot = std::min(s_locals.rewind_selected_slot + 1, available_slots - 1);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_GamepadL2, true) || ImGui::IsKeyPressed(ImGuiKey_PageUp, true))
    {
      s_locals.rewind_selected_slot -= std::min(s_locals.rewind_selected_slot, large_step);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR2, true) || ImGui::IsKeyPressed(ImGuiKey_PageDown, true))
    {
      s_locals.rewind_selected_slot = std::min(s_locals.rewind_selected_slot + large_step, available_slots - 1);
    }

    if (s_locals.rewind_selected_slot != prev_selected_slot)
      EnqueueSoundEffect(SFX_NAV_MOVE);
  }

  const ImGuiIO& io = ImGui::GetIO();
  const ImVec2 heading_size = ImVec2(io.DisplaySize.x, LayoutScale(LAYOUT_PAGE_HEADER_HEIGHT));
  bool close = false;
  bool load_selected_slot = false;

  if (BeginPageHeader("rewind_header", GetPageBackgroundColor(), true))
  {
    close = PageHeaderBackButton();
    PageHeaderTitle(FSUI_VSTR("Rewind"));
  }
  EndPageHeader();

  if (BeginFullscreenWindow(
        ImVec2(0.0f, heading_size.y),
        ImVec2(io.DisplaySize.x, io.DisplaySize.y - heading_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT)),
        "##rewind_selector", GetPageBackgroundColor(), 0.0f, ImVec2(20.0f, 16.0f), 0, true))
  {
    const ImVec2 content_min = ImGui::GetCursorScreenPos();
    const ImVec2 content_size = ImGui::GetContentRegionAvail();
    const float rounding = LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING);
    ImDrawList* const dl = ImGui::GetWindowDrawList();

    // same direction as the game list carousel, scrolling up goes further back
    if (ImGui::IsWindowHovered() && !AreAnyDialogsOpen())
    {
      s_locals.rewind_wheel_accum -= io.MouseWheel + io.MouseWheelH;
      const float steps = std::trunc(s_locals.rewind_wheel_accum);
      s_locals.rewind_wheel_accum -= steps;
      s_locals.rewind_selected_slot =
        static_cast<u32>(std::clamp(static_cast<s32>(s_locals.rewind_selected_slot) + static_cast<s32>(steps), 0,
                                    static_cast<s32>(available_slots - 1)));
    }

    // shape everything to the most recent screenshot, so that widescreen isn't letterboxed. don't use the selected one,
    // otherwise the layout would shift while scrubbing if the aspect ratio has changed
    const System::RewindSlotMetadata& latest_metadata = System::GetRewindSlotMetadata(available_slots - 1);
    const float image_aspect_ratio = (latest_metadata.screenshot_width > 0 && latest_metadata.screenshot_height > 0) ?
                                       std::max(static_cast<float>(latest_metadata.screenshot_width) /
                                                  static_cast<float>(latest_metadata.screenshot_height),
                                                MIN_IMAGE_ASPECT_RATIO) :
                                       MIN_IMAGE_ASPECT_RATIO;

    // thumbnails fill the width along the bottom, with the timeline above, and the current item gets what's left
    const float thumbnail_width =
      std::min(LayoutScale(180.0f), ImFloor((content_size.x - LayoutScale(4.0f) * (MAX_REWIND_SCREENSHOTS - 1)) /
                                            static_cast<float>(MAX_REWIND_SCREENSHOTS)));
    const float thumbnail_height = ImCeil(thumbnail_width / image_aspect_ratio);
    const float thumbnail_y = ImFloor(content_min.y + content_size.y - thumbnail_height);
    const float timeline_height = LayoutScale(28.0f);
    const float timeline_y = thumbnail_y - LayoutScale(10.0f) - timeline_height;
    const float main_height = timeline_y - LayoutScale(12.0f) - content_min.y;

    // current item
    {
      const bool reset_focus = ResetFocusHere();

      // centered card, with the image filling the top, and the time and button in a row below
      const ImVec2 row_padding = LayoutScale(16.0f, 12.0f);
      const float button_height = LayoutScale(36.0f);
      const float row_height = button_height + row_padding.y * 2.0f;
      const float image_width = std::min(ImFloor((main_height - row_height) * image_aspect_ratio), content_size.x);
      const float image_height = ImCeil(image_width / image_aspect_ratio);
      const ImRect image_box =
        ImRectFromExtent(ImVec2(content_min.x + ImFloor((content_size.x - image_width) * 0.5f),
                                content_min.y + ImFloor((main_height - image_height - row_height) * 0.5f)),
                         image_width, image_height);
      dl->AddRectFilled(image_box.Min, ImVec2(image_box.Max.x, image_box.Max.y + row_height),
                        ImGui::GetColorU32(ModAlpha(UIStyle.SurfaceColor, 0.75f)), rounding);

      RewindScreenshotCacheEntry& cache = s_locals.selected_rewind_screenshot_cache;
      SetRewindScreenshotTexture(cache, s_locals.rewind_selected_slot,
                                 System::GetRewindSlotMetadata(s_locals.rewind_selected_slot), false);
      if (cache.texture)
      {
        const ImRect screenshot_rect = CenterImage(image_box, cache.texture.get());
        dl->AddImageRounded(cache.texture.get(), screenshot_rect.Min, screenshot_rect.Max, ImVec2(0.0f, 0.0f),
                            ImVec2(1.0f, 1.0f), IM_COL32_WHITE, rounding, ImDrawFlags_RoundTop);
      }

      const TextStyle time_style = UIStyle.HeadingText.WithSize(UIStyle.MediumLargeFontSize);
      const SmallString button_text(FSUI_ICONVSTR(ICON_FA_BACKWARD, "Rewind Here"));
      const float button_text_width = UIStyle.Font
                                        ->CalcTextSizeA(UIStyle.MediumFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f,
                                                        button_text.c_str(), button_text.end_ptr())
                                        .x;
      const ImVec2 button_size(ImCeil(button_text_width) + LayoutScale(20.0f) * 2.0f, button_height);
      const ImVec2 button_pos(image_box.Max.x - row_padding.x - button_size.x, image_box.Max.y + row_padding.y);

      const float time_y = button_pos.y + ImFloor((button_height - time_style.font_size) * 0.5f);
      RenderShadowedTextEllipsis(dl, ImVec2(image_box.Min.x + row_padding.x, time_y),
                                 ImVec2(button_pos.x - LayoutScale(10.0f), time_y + time_style.font_size), time_style,
                                 cache.time_summary);

      ImGui::SetCursorScreenPos(button_pos);
      ImGui::PushFont(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.BoldFontWeight);
      ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_size.y * 0.5f);
      ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.SecondaryTextColor);
      ImGui::PushStyleColor(ImGuiCol_Border, UIStyle.AccentColor);
      ImGui::PushStyleColor(ImGuiCol_Button, UIStyle.SecondaryColor);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, DarkerColor(UIStyle.SecondaryColor, 1.1f));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, DarkerColor(UIStyle.SecondaryColor, 0.9f));
      load_selected_slot = ImGui::Button(button_text.c_str(), button_size);
      if (reset_focus)
        ImGui::SetItemDefaultFocus();
      ImGui::PopStyleColor(5);
      ImGui::PopStyleVar();
      ImGui::PopFont();
    }

    // timeline
    {
      const float handle_width = LayoutScale(LAYOUT_TIMELINE_HANDLE_WIDTH);

      // the track runs between the centers of the first and last thumbnails, so that the handle sits above the
      // thumbnail for the selected slot
      const float bar_height = LayoutScale(24.0f);
      const ImVec2 bar_pos = ImVec2(content_min.x + ImFloor((thumbnail_width - handle_width) * 0.5f),
                                    timeline_y + ImFloor((timeline_height - bar_height) * 0.5f));
      const float handle_range = content_size.x - thumbnail_width;

      // the button is larger than the track, so that the user doesn't have to keep it in the track exactly
      ImGui::SetCursorScreenPos(ImVec2(content_min.x, timeline_y));
      ImGui::InvisibleButton("##rewind_timeline", ImVec2(content_size.x, timeline_height), ImGuiButtonFlags_NoNavFocus);

      // keep following the pointer while it is held, even if it drifts off the track
      const bool held = ImGui::IsItemActive();
      if (held)
      {
        // same as ImGui's sliders, stops drag scrolling from taking over
        GImGui->ActiveIdUsingNavDirMask = (1 << ImGuiDir_Left) | (1 << ImGuiDir_Right);

        const float fraction = std::clamp((io.MousePos.x - bar_pos.x - handle_width * 0.5f) / handle_range, 0.0f, 1.0f);
        s_locals.rewind_selected_slot =
          static_cast<u32>(std::round(fraction * static_cast<float>(available_slots - 1)));
      }

      const float selected_fraction =
        (available_slots > 1) ?
          (static_cast<float>(s_locals.rewind_selected_slot) / static_cast<float>(available_slots - 1)) :
          1.0f;
      DrawTimelineBar(dl, bar_pos, ImVec2(handle_range + handle_width, bar_height), LayoutScale(8.0f),
                      selected_fraction,
                      ImGui::GetColorU32((held || ImGui::IsItemHovered()) ? DarkerColor(UIStyle.AccentColor, 1.1f) :
                                                                            UIStyle.AccentColor),
                      ImGui::GetColorU32(ModAlpha(UIStyle.MutedTextColor, 0.25f)));
    }

    // thumbnails
    {
      const float thumbnail_rounding = LayoutScale(6.0f);
      const float label_padding = LayoutScale(5.0f);
      const float gradient_height = ImFloor(UIStyle.MediumFontSize + label_padding + LayoutScale(16.0f));
      const ImVec2 thumbnail_size(thumbnail_width, thumbnail_height);
      for (u32 i = 0; i < s_locals.rewind_screenshot_count; i++)
      {
        const RewindScreenshotCacheEntry& cache = s_locals.rewind_screenshot_cache[i];
        const float thumbnail_fraction =
          (s_locals.rewind_screenshot_count > 1) ?
            (static_cast<float>(i) / static_cast<float>(s_locals.rewind_screenshot_count - 1)) :
            1.0f;
        const ImVec2 thumbnail_pos(content_min.x + ImFloor(thumbnail_fraction * (content_size.x - thumbnail_width)),
                                   thumbnail_y);

        ImGui::SetCursorScreenPos(thumbnail_pos);
        ImGui::PushID(static_cast<int>(i));
        const bool clicked = ImGui::InvisibleButton("##rewind_thumbnail", thumbnail_size, ImGuiButtonFlags_NoNavFocus);
        ImGui::PopID();
        if (clicked && cache.slot < available_slots)
          s_locals.rewind_selected_slot = cache.slot;

        const ImRect thumbnail_rect = ImRectFromExtent(thumbnail_pos, thumbnail_size);
        const bool selected = (s_locals.rewind_selected_slot == cache.slot);
        dl->AddRectFilled(thumbnail_rect.Min, thumbnail_rect.Max, ImGui::GetColorU32(UIStyle.SurfaceColor),
                          thumbnail_rounding);

        // dimmed unless selected
        if (cache.texture)
        {
          const ImRect screenshot_rect = CenterImage(thumbnail_rect, cache.texture.get());
          dl->AddImageRounded(cache.texture.get(), screenshot_rect.Min, screenshot_rect.Max, ImVec2(0.0f, 0.0f),
                              ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, selected ? 255 : 160), thumbnail_rounding);
        }

        // time goes over the image, the gradient keeps it readable. multi-color rects can't be rounded, so the bottom
        // corners are drawn separately
        const ImU32 gradient_color = ImGui::GetColorU32(IM_COL32(0, 0, 0, 200));
        const float corner_y = thumbnail_rect.Max.y - ImCeil(thumbnail_rounding);
        dl->AddRectFilledMultiColor(ImVec2(thumbnail_rect.Min.x, thumbnail_rect.Max.y - gradient_height),
                                    ImVec2(thumbnail_rect.Max.x, corner_y), IM_COL32_BLACK_TRANS, IM_COL32_BLACK_TRANS,
                                    gradient_color, gradient_color);
        dl->AddRectFilled(ImVec2(thumbnail_rect.Min.x, corner_y), thumbnail_rect.Max, gradient_color,
                          thumbnail_rounding, ImDrawFlags_RoundBottom);

        // not a theme color, since it's always on top of the dark gradient
        RenderShadowedTextClipped(
          dl, ImVec2(thumbnail_rect.Min.x, thumbnail_rect.Max.y - label_padding - UIStyle.MediumFontSize),
          thumbnail_rect.Max,
          UIStyle.BodyText.WithWeight(selected ? UIStyle.BoldFontWeight : UIStyle.NormalFontWeight)
            .WithColor(IM_COL32(255, 255, 255, selected ? 255 : 200)),
          cache.time_summary, LAYOUT_CENTER_ALIGN_TEXT);

        if (selected)
        {
          dl->AddRect(thumbnail_rect.Min, thumbnail_rect.Max, ImGui::GetColorU32(UIStyle.AccentColor),
                      thumbnail_rounding, LayoutScale(3.0f));
        }
      }
    }

    SetWindowNavWrapping(false, true);
  }
  EndFullscreenWindow();

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{
      std::make_pair(ICON_PF_XBOX_DPAD_LEFT_RIGHT, FSUI_VSTR("Change State")),
      std::make_pair(ICON_PF_LEFT_TRIGGER_L2 ICON_PF_RIGHT_TRIGGER_R2, FSUI_VSTR("Fast Scroll")),
      std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Rewind")), std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Back"))});
  }
  else
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_ARROW_LEFT ICON_PF_ARROW_RIGHT, FSUI_VSTR("Change State")),
                 std::make_pair(ICON_PF_PAGE_UP ICON_PF_PAGE_DOWN, FSUI_VSTR("Fast Scroll")),
                 std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Rewind")), std::make_pair(ICON_PF_ESC, FSUI_VSTR("Back"))});
  }

  if (load_selected_slot)
  {
    Host::RunOnCoreThread([slot = s_locals.rewind_selected_slot]() { System::LoadRewindSlot(slot); });

    ClearRewindScreenshotCache();
    ClosePauseMenu(TransitionEffect::Fade, LONG_TRANSITION_TIME);
  }
  else if (close || (!AreAnyDialogsOpen() && WantsToCloseMenu()))
  {
    ClearRewindScreenshotCache();
    ReturnToPreviousWindow(TransitionEffect::ZoomOut);
  }
}

//////////////////////////////////////////////////////////////////////////
// Overlays
//////////////////////////////////////////////////////////////////////////

void FullscreenUI::ExitFullscreenAndOpenURL(std::string_view url)
{
  Host::RunOnCoreThread([url = std::string(url)]() {
    VideoThread::SetFullscreen(false);
    Host::OpenURL(url);
  });
}

void FullscreenUI::CopyTextToClipboard(std::string title, std::string_view text)
{
  if (Host::CopyTextToClipboard(text))
    ShowToast(OSDMessageType::Quick, {}, std::move(title));
  else
    ShowToast(OSDMessageType::Error, {}, FSUI_STR("Failed to copy text to clipboard."));
}

void FullscreenUI::DrawAboutWindow()
{
  const ImVec2 image_size = LayoutScale(64.0f, 64.0f);
  const float indent = image_size.x + LayoutScale(8.0f);
  GPUTexture* const logo_texture = GetUserThemeableTexture("images/duck.png", "images/duck.svg", nullptr, image_size);
  ImGui::GetWindowDrawList()->AddImage(logo_texture, ImGui::GetCursorScreenPos(),
                                       ImGui::GetCursorScreenPos() + image_size);
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  ImGui::TextUnformatted("DuckStation");
  ImGui::PopFont();
  ImGui::PushStyleColor(ImGuiCol_Text, DarkerColor(UIStyle.BackgroundTextColor));
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
  ImGui::TextUnformatted(g_scm_tag_str);
  ImGui::PopStyleColor();

  ImGui::NewLine();
  ImGui::TextWrapped("%s", FSUI_CSTR("DuckStation is a free simulator/emulator of the Sony PlayStation(TM) "
                                     "console, focusing on playability, speed, and long-term maintainability."));
  ImGui::NewLine();
  ImGui::TextWrapped("%s",
                     FSUI_CSTR("Duck icon by icons8 (https://icons8.com/icon/74847/platforms.undefined.short-title)"));
  ImGui::NewLine();
  ImGui::TextWrapped(
    "%s", FSUI_CSTR("\"PlayStation\" and \"PSX\" are registered trademarks of Sony Interactive Entertainment Europe "
                    "Limited. This software is not affiliated in any way with Sony Interactive Entertainment."));

  ImGui::NewLine();

  BeginHorizontalMenuButtons(4);
  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_GLOBE, "GitHub Repository")))
    ExitFullscreenAndOpenURL("https://github.com/stenzek/duckstation/");
  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_COMMENT, "Discord Server")))
    ExitFullscreenAndOpenURL("https://www.duckstation.org/discord.html");
  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_PEOPLE_CARRY_BOX, "Contributor List")))
    ExitFullscreenAndOpenURL("https://github.com/stenzek/duckstation/blob/master/CONTRIBUTORS.md");

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_SQUARE_XMARK, "Close")) || WantsToCloseMenu())
    CloseCurrentDialog();
  else
    SetStandardSelectionFooterText(true);

  EndHorizontalMenuButtons();
}
