// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "achievements.h"
#include "bios.h"
#include "cheats.h"
#include "controller.h"
#include "core.h"
#include "core_private.h"
#include "fullscreenui_private.h"
#include "game_database.h"
#include "game_list.h"
#include "gpu.h"
#include "gte.h"
#include "host.h"
#include "settings.h"
#include "system.h"
#include "video_presenter.h"
#include "video_thread.h"

#include "util/cd_image.h"
#include "util/cd_image_hasher.h"
#include "util/gpu_device.h"
#include "util/http_cache.h"
#include "util/imgui_gsvector.h"
#include "util/imgui_manager.h"
#include "util/ini_settings_interface.h"
#include "util/input_manager.h"
#include "util/input_manager_private.h"
#include "util/object_archive.h"
#include "util/postprocessing.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/threading.h"

#include "IconsEmoji.h"
#include "IconsFontAwesome.h"
#include "IconsPromptFont.h"

#include <limits>
#include <mutex>

LOG_CHANNEL(FullscreenUI);

namespace FullscreenUI {

namespace {

class InputBindingDialog : public PopupDialog
{
public:
  InputBindingDialog();
  ~InputBindingDialog() override;

  void Draw() override;
  void ClearState();

  void Start(SettingsInterface* bsi, InputBindingType type, std::string_view section, std::string_view key,
             std::string_view display_name);

  /// Asks for each button and axis of a controller in turn.
  void StartBindAll(SettingsInterface* bsi, std::string_view section, const ControllerInfo* ci);

private:
  static constexpr float INPUT_BINDING_TIMEOUT_SECONDS = 5.0f;
  static constexpr float BIND_ALL_TIMEOUT_SECONDS = 10.0f;

  void StartCapture(bool continue_sequence);
  void OnCaptureUpdate(u32 capture_id, SmallString binding, bool completed);
  void SetStep(u32 step);
  void NextStep();
  void Finish();

  std::string m_binding_section;
  std::string m_binding_key;
  std::string m_display_name;
  std::string m_capture_binding;
  const ControllerInfo* m_bind_all_info = nullptr;
  std::vector<const ControllerBindingInfo*> m_steps;
  u32 m_step = 0;
  u32 m_capture_id = 0;
  float m_time_remaining = 0.0f;
  InputBindingType m_binding_type = InputBindingType::Unknown;
  bool m_game_settings = false;
};

/// Shows a macro's sequence, and records it or sets it up from a single bind.
class MacroDialog : public PopupDialog
{
public:
  MacroDialog();
  ~MacroDialog() override;

  void Draw() override;
  void ClearState();

  void Open(SettingsInterface* bsi, std::string_view section, u32 macro_index, const ControllerInfo* ci);

private:
  static constexpr float FIRST_INPUT_TIMEOUT_SECONDS = 10.0f;
  static constexpr float IDLE_TIMEOUT_SECONDS = 3.0f;

  void DrawSequence(float width);
  void OpenQuickSetupDialog();
  void StartRecording();
  void OnRecordedAction(u32 recording_id, const InputManager::MacroSequenceAction& action);
  void StopRecording(bool save);
  void LoadSequence();
  void SaveSequence();

  std::string m_section;
  const ControllerInfo* m_ci = nullptr;
  std::vector<InputManager::MacroSequenceAction> m_actions;
  std::vector<InputManager::MacroSequenceAction> m_recorded; // frames are from the start of the recording
  std::vector<u32> m_held_binds;
  u32 m_macro_index = 0;
  u32 m_recording_id = 0;
  float m_time_remaining = 0.0f;
  bool m_game_settings = false;
  bool m_loop = false;
  bool m_recording = false;
  bool m_scroll_to_bottom = false;
};

struct PostProcessingStageInfo
{
  std::string name;
  std::vector<PostProcessing::ShaderOption> options;
  bool enabled;
};

struct ImageTrackInfo
{
  std::string summary;
  CDImageHasher::Hash hash;
  const char* status_icon;
  std::optional<bool> verified;
  bool is_audio;
};

} // namespace

static void PopulateHotkeyList();
static void PopulateImageTrackList();
static void StartImageVerification();
static void ProcessImageVerificationResults(std::string path, GameDatabase::TrackVerificationResult verification,
                                            bool result, bool cancelled, Error error);

static void DrawSummarySettingsPage();
static void DrawSummarySettingsTrackList();
static void OpenGameTitleActions(const std::string_view& path, const std::string_view& title, bool has_custom_title,
                                 bool is_disc_set_title);
static void OpenGameSerialActions(const std::string& path, const std::string& serial, bool has_custom_serial);
static void SaveCustomTitle(const std::string& path, const std::string& title);
static void SaveCustomSerial(const std::string& path, const std::string& serial);
static void DrawInterfaceSettingsPage();
static void DrawGameListSettingsPage();
static void DrawBIOSSettingsPage();
static void InstallBIOS(std::string source_path, bool replace);
static void DrawConsoleSettingsPage();
static void DrawEmulationSettingsPage();
static void DrawGraphicsSettingsPage();
static void DrawPostProcessingSettingsPage();
static void DrawAudioSettingsPage();
static void DrawMemoryCardSettingsPage();
static void DrawControllerSettingsPage();
static void DrawAchievementsSettingsPage(std::unique_lock<Threading::Mutex>& settings_lock);
static void DrawAchievementsSettingsHeader(SettingsInterface* bsi, std::unique_lock<Threading::Mutex>& settings_lock);
static void DrawAdvancedSettingsPage();
static void DrawPatchesOrCheatsSettingsPage(bool cheats);

static void DrawCoverDownloaderWindow();
static void SaveCoverDownloaderURLs();
static void DrawAchievementsLoginWindow();
static void StartAchievementsDatabaseRefresh();
static void StartAchievementsProgressRefresh();
static void ClearWebCache();

static bool ShouldShowAdvancedSettings();
static bool IsEditingGameSettings(SettingsInterface* bsi);
static SettingsInterface* GetEditingSettingsInterface();
static SettingsInterface* GetEditingSettingsInterface(bool game_settings);
static void SetSettingsChanged(SettingsInterface* bsi);
static void SetPostProcessingSettingsChanged(SettingsInterface* bsi);
static bool GetEffectiveBoolSetting(SettingsInterface* bsi, const char* section, const char* key, bool default_value);
static s32 GetEffectiveIntSetting(SettingsInterface* bsi, const char* section, const char* key, s32 default_value);
static u32 GetEffectiveUIntSetting(SettingsInterface* bsi, const char* section, const char* key, u32 default_value);
static float GetEffectiveFloatSetting(SettingsInterface* bsi, const char* section, const char* key,
                                      float default_value);
static TinyString GetEffectiveTinyStringSetting(SettingsInterface* bsi, const char* section, const char* key,
                                                std::string_view default_value = {});
static void BeginResetSettings();
static void DoCopyGameSettings();
static void DoClearGameSettings();
static void CopyGlobalControllerSettingsToGame();
static void BeginResetControllerSettings();
static void DoLoadInputProfile();
static void DoSaveInputProfile();
static void DoSaveNewInputProfile();
static void DoSaveInputProfile(const std::string& name);
static MultitapMode GetEffectiveMultitapMode(SettingsInterface* bsi);

static bool DrawToggleSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                              const char* section, const char* key, bool default_value, bool enabled = true,
                              bool allow_tristate = true);
static void DrawIntListSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                               const char* section, const char* key, int default_value,
                               std::span<const char* const> options, bool translate_options = true,
                               int option_offset = 0, bool enabled = true,
                               std::string_view tr_context = FSUI_TR_CONTEXT);
static void DrawIntListSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                               const char* section, const char* key, int default_value, std::span<const u8> values,
                               const char* (*to_display_name_function)(u8 value), bool enabled = true);
static void DrawIntRangeSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                const char* section, const char* key, int default_value, int min_value, int max_value,
                                const char* format = "%d", bool enabled = true);
static void DrawIntRangeSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                const char* section, const char* key, int default_value, int min_value, int max_value,
                                SmallString (*format_function)(const void* param, int value),
                                const void* format_function_param = nullptr, bool enabled = true,
                                void (*changed_callback)() = nullptr);
static void DrawIntSpinBoxSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                  const char* section, const char* key, int default_value, int min_value, int max_value,
                                  int step_value, const char* format = "%d", bool enabled = true,
                                  void (*changed_callback)() = nullptr);
static void DrawIntSpinBoxSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                  const char* section, const char* key, int default_value, int min_value, int max_value,
                                  int step_value, SmallString (*format_function)(const void* param, int value),
                                  const void* format_function_param = nullptr, bool enabled = true,
                                  void (*changed_callback)() = nullptr);
static void DrawFloatSpinBoxSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                    const char* section, const char* key, float default_value, float min_value,
                                    float max_value, float step_value, float multiplier, const char* format = "%f",
                                    bool enabled = true);
static bool DrawIntRectSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                               const char* section, const char* left_key, int default_left, const char* top_key,
                               int default_top, const char* right_key, int default_right, const char* bottom_key,
                               int default_bottom, int min_value, int max_value, const char* format = "%d",
                               bool enabled = true);
static void DrawStringListSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                  const char* section, const char* key, const char* default_value,
                                  std::span<const char* const> options, std::span<const char* const> option_values,
                                  bool enabled = true, bool use_dropdown = false,
                                  void (*changed_callback)(std::string_view) = nullptr,
                                  std::string_view tr_context = FSUI_TR_CONTEXT);
template<typename DataType, typename SizeType>
static void DrawEnumSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                            const char* section, const char* key, DataType default_value,
                            std::optional<DataType> (*from_string_function)(std::string_view str),
                            const char* (*to_string_function)(DataType value),
                            const char* (*to_display_string_function)(DataType value), SizeType option_count,
                            bool enabled = true, bool use_dropdown = true, void (*changed_callback)() = nullptr);
static void DrawSpeedSelectorSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                     const char* section, const char* key, float default_value, bool enabled = true);
static void DrawCPUOverclockSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                    bool enabled = true);
static void DrawFolderSetting(SettingsInterface* bsi, std::string_view title, const char* section, const char* key,
                              const std::string& runtime_var);

static void PopulateGraphicsAdapterList();
static void PopulateGameListDirectoryCache(const SettingsInterface& si);
static void PopulatePatchesAndCheatsList();
static void PopulatePostProcessingChain(const SettingsInterface& si, const char* section);
static void BeginEffectBinding(SettingsInterface* bsi, InputBindingType type, const char* section, const char* key,
                               std::string_view display_name);
static void DrawInputBindingButton(SettingsInterface* bsi, InputBindingType type, const char* section, const char* name,
                                   std::string_view display_name, std::string_view icon_name, bool show_type = true);
static void StartAutomaticBindingForPort(u32 port);
static void StartClearBindingsForPort(u32 port);
static const ControllerBindingInfo* FindMacroBind(const ControllerInfo* ci, u32 bind_index);
static bool MacroSequenceContainsBind(std::string_view sequence, char separator, std::string_view name);
static std::vector<InputManager::MacroSequenceAction> LoadMacroSequence(const SettingsInterface* bsi,
                                                                        const char* section, u32 macro_index,
                                                                        const ControllerInfo* ci, bool* loop);
static void SaveMacroSequence(SettingsInterface* bsi, const char* section, u32 macro_index, const ControllerInfo* ci,
                              std::span<const InputManager::MacroSequenceAction> actions, bool loop);

namespace {
struct SettingsLocals
{
  SettingsPage settings_page = SettingsPage::Interface;
  std::unique_ptr<INISettingsInterface> game_settings_interface;
  std::unique_ptr<GameList::Entry> game_settings_entry;
  std::vector<std::pair<std::string, bool>> game_list_directories_cache;
  GPUDevice::AdapterInfoList graphics_adapter_list_cache;
  std::vector<std::string> fullscreen_mode_list_cache;
  Cheats::CodeInfoList game_patch_list;
  std::vector<std::string> enabled_game_patch_cache;
  bool compatibility_patches_expanded = false;
  std::vector<std::string> expanded_patch_groups;
  Cheats::CodeInfoList game_cheats_list;
  std::vector<std::string> enabled_game_cheat_cache;
  std::vector<std::string_view> game_cheat_groups;
  std::vector<PostProcessingStageInfo> postprocessing_stages;
  std::vector<const HotkeyInfo*> hotkey_list_cache;
  std::vector<ImageTrackInfo> image_track_list;
  std::string image_track_summary;
  size_t rewind_slot_size = 0;
  s8 selected_controller_port = -1;
  bool settings_changed = false;
  bool game_settings_changed = false;
  bool postprocessing_changed = false;
  bool cover_downloader_urls_loaded = false;
  bool cover_downloader_use_serial_names = false;
  GPURenderer graphics_adapter_list_cache_renderer = GPURenderer::Count;
  std::unique_ptr<std::string> achievements_login_error;
  char achievements_login_username[256] = {};
  char achievements_login_password[256] = {};
  char cover_downloader_template_urls[512] = {};
};

} // namespace

ALIGN_TO_CACHE_LINE static SettingsLocals s_settings_locals;

} // namespace FullscreenUI

bool FullscreenUI::ShouldShowAdvancedSettings()
{
  return Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "ShowDebugMenu", false);
}

bool FullscreenUI::IsEditingGameSettings(SettingsInterface* bsi)
{
  return (bsi == s_settings_locals.game_settings_interface.get());
}

SettingsInterface* FullscreenUI::GetEditingSettingsInterface()
{
  return s_settings_locals.game_settings_interface ? s_settings_locals.game_settings_interface.get() :
                                                     Core::GetBaseSettingsLayer();
}

SettingsInterface* FullscreenUI::GetEditingSettingsInterface(bool game_settings)
{
  return (game_settings && s_settings_locals.game_settings_interface) ?
           s_settings_locals.game_settings_interface.get() :
           Core::GetBaseSettingsLayer();
}

void FullscreenUI::SetSettingsChanged(SettingsInterface* bsi)
{
  if (bsi && bsi == s_settings_locals.game_settings_interface.get())
    s_settings_locals.game_settings_changed = true;
  else
    s_settings_locals.settings_changed = true;
}

void FullscreenUI::SetPostProcessingSettingsChanged(SettingsInterface* bsi)
{
  // Reloaded once the settings are saved at the end of the frame.
  SetSettingsChanged(bsi);
  s_settings_locals.postprocessing_changed = true;
}

bool FullscreenUI::GetEffectiveBoolSetting(SettingsInterface* bsi, const char* section, const char* key,
                                           bool default_value)
{
  if (IsEditingGameSettings(bsi))
  {
    std::optional<bool> value = bsi->GetOptionalBoolValue(section, key, std::nullopt);
    if (value.has_value())
      return value.value();
  }

  return Core::GetBaseSettingsLayer()->GetBoolValue(section, key, default_value);
}

s32 FullscreenUI::GetEffectiveIntSetting(SettingsInterface* bsi, const char* section, const char* key,
                                         s32 default_value)
{
  if (IsEditingGameSettings(bsi))
  {
    std::optional<s32> value = bsi->GetOptionalIntValue(section, key, std::nullopt);
    if (value.has_value())
      return value.value();
  }

  return Core::GetBaseSettingsLayer()->GetIntValue(section, key, default_value);
}

u32 FullscreenUI::GetEffectiveUIntSetting(SettingsInterface* bsi, const char* section, const char* key,
                                          u32 default_value)
{
  if (IsEditingGameSettings(bsi))
  {
    std::optional<u32> value = bsi->GetOptionalUIntValue(section, key, std::nullopt);
    if (value.has_value())
      return value.value();
  }

  return Core::GetBaseSettingsLayer()->GetUIntValue(section, key, default_value);
}

float FullscreenUI::GetEffectiveFloatSetting(SettingsInterface* bsi, const char* section, const char* key,
                                             float default_value)
{
  if (IsEditingGameSettings(bsi))
  {
    std::optional<float> value = bsi->GetOptionalFloatValue(section, key, std::nullopt);
    if (value.has_value())
      return value.value();
  }

  return Core::GetBaseSettingsLayer()->GetFloatValue(section, key, default_value);
}

TinyString FullscreenUI::GetEffectiveTinyStringSetting(SettingsInterface* bsi, const char* section, const char* key,
                                                       std::string_view default_value)
{
  TinyString ret;
  std::optional<TinyString> value;

  if (IsEditingGameSettings(bsi))
    value = bsi->GetOptionalTinyStringValue(section, key, std::nullopt);

  if (value.has_value())
    ret = std::move(value.value());
  else
    ret = Core::GetBaseSettingsLayer()->GetTinyStringValue(section, key, default_value);

  return ret;
}

void FullscreenUI::DrawInputBindingButton(SettingsInterface* bsi, InputBindingType type, const char* section,
                                          const char* name, std::string_view display_name, std::string_view icon_name,
                                          bool show_type)
{
  if (type == InputBindingType::Pointer || type == InputBindingType::RelativePointer)
    return;

  SmallString title;
  SmallString value = bsi->GetSmallStringValue(section, name);
  const bool oneline = value.count('&') <= 1;
  if (oneline && type != InputBindingType::Pointer && type != InputBindingType::Device)
    InputManager::PrettifyInputBinding(value, true, &GetControllerIconMapping);

  if (show_type)
  {
    if (!icon_name.empty())
    {
      title.format("{} {}", icon_name, display_name);
    }
    else
    {
      switch (type)
      {
        case InputBindingType::Button:
          title.format(ICON_FA_CIRCLE_DOT " {}", display_name);
          break;
        case InputBindingType::Axis:
        case InputBindingType::HalfAxis:
          title.format(ICON_FA_BULLSEYE " {}", display_name);
          break;
        case InputBindingType::Motor:
          title.format(ICON_FA_BELL " {}", display_name);
          break;
        case InputBindingType::LED:
          title.format(ICON_FA_LIGHTBULB " {}", display_name);
          break;
        case InputBindingType::Macro:
          title.format(ICON_FA_PIZZA_SLICE " {}", display_name);
          break;
        case InputBindingType::Device:
          title.format(ICON_FA_GAMEPAD " {}", display_name);
          break;
        default:
          title = display_name;
          break;
      }
    }
  }
  else
  {
    title = display_name;
  }

  title.append_format("##{}/{}", section, name);

  bool clicked;
  if (oneline)
  {
    if (value.empty())
      value.assign(FSUI_VSTR("-"));

    clicked = MenuButtonWithValue(title, {}, value);
  }
  else
  {
    clicked = MenuButton(title, value);
  }

  if (clicked)
  {
    if (type == InputBindingType::Motor || type == InputBindingType::LED)
      BeginEffectBinding(bsi, type, section, name, display_name);
    else
      PushDialog<InputBindingDialog>()->Start(bsi, type, section, name, display_name);
  }
  else if (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
           (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_NavGamepadMenu, false)))
  {
    CancelPendingMenuClose();
    bsi->DeleteValue(section, name);
    SetSettingsChanged(bsi);
  }
}

FullscreenUI::InputBindingDialog::InputBindingDialog() = default;

FullscreenUI::InputBindingDialog::~InputBindingDialog()
{
  // in case the dialog was removed without going through ClearState()
  if (m_binding_type != InputBindingType::Unknown)
    Host::RunOnCoreThread(&InputManager::StopBindingCapture);
}

void FullscreenUI::InputBindingDialog::Start(SettingsInterface* bsi, InputBindingType type, std::string_view section,
                                             std::string_view key, std::string_view display_name)
{
  m_binding_type = type;
  m_binding_section = section;
  m_binding_key = key;
  m_display_name = display_name;
  m_capture_binding = {};
  m_bind_all_info = nullptr;
  m_steps = {};
  m_step = 0;
  m_game_settings = IsEditingGameSettings(bsi);
  m_time_remaining = INPUT_BINDING_TIMEOUT_SECONDS;
  SetTitleAndOpen("##input_binding_dialog");

  // A capture started for another binding is replaced.
  StartCapture(false);
}

void FullscreenUI::InputBindingDialog::StartBindAll(SettingsInterface* bsi, std::string_view section,
                                                    const ControllerInfo* ci)
{
  // Motors and other effects have their own UI, like with automatic mapping.
  m_steps = {};
  for (const ControllerBindingInfo& bi : ci->bindings)
  {
    if (bi.type == InputBindingType::Button || bi.type == InputBindingType::Axis ||
        bi.type == InputBindingType::HalfAxis)
    {
      m_steps.push_back(&bi);
    }
  }
  if (m_steps.empty())
    return;

  m_binding_section = section;
  m_bind_all_info = ci;
  m_game_settings = IsEditingGameSettings(bsi);
  SetStep(0);
  SetTitleAndOpen("##input_binding_dialog");
  StartCapture(false);
}

void FullscreenUI::InputBindingDialog::SetStep(u32 step)
{
  const ControllerBindingInfo* bi = m_steps[step];
  m_step = step;
  m_binding_type = bi->type;
  m_binding_key = bi->name;
  m_display_name = m_bind_all_info->GetBindingDisplayName(*bi);
  m_capture_binding = {};
  m_time_remaining = BIND_ALL_TIMEOUT_SECONDS;
}

void FullscreenUI::InputBindingDialog::StartCapture(bool continue_sequence)
{
  // Updates from an earlier capture can still be queued, so each is tagged with the capture it came from. Only the
  // video thread touches the dialog's state, and the dialog can be gone by the time an update arrives.
  // A sequence keeps the mouse for its buttons, even with mouse mapping.
  const u32 capture_id = ++m_capture_id;
  const bool capture_pointer = m_steps.empty();
  Host::RunOnCoreThread(
    [serial = GetSerial(), capture_id, type = m_binding_type, continue_sequence, capture_pointer]() {
      InputManager::StartBindingCapture(
        [serial, capture_id, type](std::span<const InputBindingKey> keys, bool completed) {
          VideoThread::RunOnThread(
            [serial, capture_id, completed,
             binding = InputManager::ConvertInputBindingKeysToString(type, keys.data(), keys.size())]() mutable {
              // serials are unique, so the dialog with this serial can only be an input binding dialog
              if (InputBindingDialog* const dialog = FindDialog<InputBindingDialog>(serial))
                dialog->OnCaptureUpdate(capture_id, std::move(binding), completed);
            });
        },
        continue_sequence, capture_pointer);
    });
}

void FullscreenUI::InputBindingDialog::OnCaptureUpdate(u32 capture_id, SmallString binding, bool completed)
{
  if (capture_id != m_capture_id || m_binding_type == InputBindingType::Unknown)
    return;

  if (!completed)
  {
    // show the binding as it's built up
    InputManager::PrettifyInputBinding(binding, true, &GetControllerIconMapping);
    m_capture_binding = binding.view();
    return;
  }

  {
    const auto lock = Core::GetSettingsLock();
    SettingsInterface* bsi = GetEditingSettingsInterface(m_game_settings);
    bsi->SetStringValue(m_binding_section.c_str(), m_binding_key.c_str(), binding.c_str());
    SetSettingsChanged(bsi);
  }

  NextStep();
}

void FullscreenUI::InputBindingDialog::NextStep()
{
  // The capture isn't stopped between steps, the next one replaces it, so releases in between are still seen.
  if ((m_step + 1) < m_steps.size())
  {
    SetStep(m_step + 1);
    StartCapture(true);
    return;
  }

  Finish();
}

void FullscreenUI::InputBindingDialog::Finish()
{
  // allow the dialog to fade out, but stop receiving any more events
  m_binding_type = InputBindingType::Unknown;
  Host::RunOnCoreThread(&InputManager::StopBindingCapture);
  StartClose();
}

void FullscreenUI::InputBindingDialog::ClearState()
{
  PopupDialog::ClearState();

  if (m_binding_type != InputBindingType::Unknown)
    Host::RunOnCoreThread(&InputManager::StopBindingCapture);

  m_binding_type = InputBindingType::Unknown;
  m_binding_section = {};
  m_binding_key = {};
  m_display_name = {};
  m_capture_binding = {};
  m_bind_all_info = nullptr;
  m_steps = {};
  m_step = 0;
}

void FullscreenUI::InputBindingDialog::Draw()
{
  if (!IsOpen())
    return;

  if (m_time_remaining > 0.0f)
  {
    m_time_remaining -= ImGui::GetIO().DeltaTime;
    if (m_time_remaining <= 0.0f)
    {
      // skips to the next step, if any
      m_time_remaining = 0.0f;
      NextStep();
    }
  }

  if (!BeginRender(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                   LayoutScale(500.0f, 0.0f)))
  {
    ClearState();
    return;
  }

  const float width = ImGui::GetContentRegionAvail().x;
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  ImGui::TextAligned(
    0.5f, width, "%s",
    SmallString::from_format(FSUI_FSTR("Setting {} binding {}."), m_binding_section, m_display_name).c_str());
  ImGui::PopFont();

  if (!m_steps.empty())
  {
    ImGui::TextAligned(
      0.5f, width, "%s",
      TinyString::from_format(FSUI_FSTR("Step {} of {}"), m_step + 1, static_cast<u32>(m_steps.size())).c_str());
  }

  ImGui::Dummy(LayoutScale(0.0f, 10.0f));

  if (!m_capture_binding.empty())
    ImGui::TextAligned(0.5f, width, m_capture_binding.c_str());
  else
    ImGui::TextAligned(0.5f, width, FSUI_CSTR("Push a controller button or axis now."));

  ImGui::Dummy(LayoutScale(0.0f, 10.0f));

  // time left to push the binding
  const float timeout = m_steps.empty() ? INPUT_BINDING_TIMEOUT_SECONDS : BIND_ALL_TIMEOUT_SECONDS;
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(3.0f));
  ImGui::PushStyleColor(ImGuiCol_PlotHistogram, UIStyle.SecondaryColor);
  ImGui::ProgressBar(m_time_remaining / timeout, ImVec2(width, LayoutScale(6.0f)), "");
  ImGui::PopStyleColor();
  ImGui::PopStyleVar();

  // The capture takes the pad and keyboard, so these are for the mouse, which it leaves alone.
  if (!m_steps.empty() && m_binding_type != InputBindingType::Unknown)
  {
    ImGui::Dummy(LayoutScale(0.0f, 10.0f));

    BeginHorizontalMenuButtons(3, 150.0f);
    const bool skip = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_FORWARD, "Skip"));
    const bool clear = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_ERASER, "Clear"));
    const bool cancel = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Cancel"));
    EndHorizontalMenuButtons();

    if (clear)
    {
      const auto lock = Core::GetSettingsLock();
      SettingsInterface* bsi = GetEditingSettingsInterface(m_game_settings);
      bsi->DeleteValue(m_binding_section.c_str(), m_binding_key.c_str());
      SetSettingsChanged(bsi);
    }

    if (skip || clear)
      NextStep();
    else if (cancel)
      Finish();
  }

  EndRender();
}

const ControllerBindingInfo* FullscreenUI::FindMacroBind(const ControllerInfo* ci, u32 bind_index)
{
  for (const ControllerBindingInfo& bi : ci->bindings)
  {
    if (bi.bind_index == bind_index)
      return &bi;
  }

  return nullptr;
}

bool FullscreenUI::MacroSequenceContainsBind(std::string_view sequence, char separator, std::string_view name)
{
  // Binds can have a value after a colon, and the legacy settings join them with " & ".
  for (size_t pos = 0; pos < sequence.size();)
  {
    const size_t end = std::min(sequence.find(separator, pos), sequence.size());
    std::string_view token = StringUtil::StripWhitespace(sequence.substr(pos, end - pos));
    if (token.substr(0, token.find(':')) == name)
      return true;

    pos = end + 1;
  }

  return false;
}

std::vector<InputManager::MacroSequenceAction> FullscreenUI::LoadMacroSequence(const SettingsInterface* bsi,
                                                                               const char* section, u32 macro_index,
                                                                               const ControllerInfo* ci, bool* loop)
{
  // Macros from before sequences were added are shown converted, and only rewritten when changed.
  const std::string sequence =
    bsi->GetStringValue(section, TinyString::from_format("Macro{}Sequence", macro_index + 1).c_str());
  const bool loop_value = bsi->GetBoolValue(section, TinyString::from_format("Macro{}Loop", macro_index + 1), false);
  if (!sequence.empty())
  {
    *loop = loop_value;
    return InputManager::ParseMacroSequence(sequence, *ci);
  }

  std::vector<InputManager::MacroSequenceAction> actions = InputManager::ConvertLegacyMacroToSequence(
    bsi->GetSmallStringValue(section, TinyString::from_format("Macro{}Binds", macro_index + 1)),
    bsi->GetFloatValue(section, TinyString::from_format("Macro{}Pressure", macro_index + 1), 1.0f),
    bsi->GetUIntValue(section, TinyString::from_format("Macro{}Frequency", macro_index + 1), 0u), *ci);
  *loop = !actions.empty() || loop_value;
  return actions;
}

void FullscreenUI::SaveMacroSequence(SettingsInterface* bsi, const char* section, u32 macro_index,
                                     const ControllerInfo* ci,
                                     std::span<const InputManager::MacroSequenceAction> actions, bool loop)
{
  const TinyString sequence_key = TinyString::from_format("Macro{}Sequence", macro_index + 1);
  const TinyString loop_key = TinyString::from_format("Macro{}Loop", macro_index + 1);
  const std::string sequence = InputManager::FormatMacroSequence(actions, *ci);
  if (sequence.empty())
  {
    bsi->DeleteValue(section, sequence_key);
    bsi->DeleteValue(section, loop_key);
  }
  else
  {
    bsi->SetStringValue(section, sequence_key, sequence.c_str());
    bsi->SetBoolValue(section, loop_key, loop);
  }

  // The sequence replaces the settings from before sequences were added.
  bsi->DeleteValue(section, TinyString::from_format("Macro{}Binds", macro_index + 1));
  bsi->DeleteValue(section, TinyString::from_format("Macro{}Pressure", macro_index + 1));
  bsi->DeleteValue(section, TinyString::from_format("Macro{}Frequency", macro_index + 1));
  SetSettingsChanged(bsi);
}

FullscreenUI::MacroDialog::MacroDialog() = default;

FullscreenUI::MacroDialog::~MacroDialog()
{
  // in case the dialog was removed without going through ClearState()
  if (m_recording)
    InputManager::StopMacroRecording();
}

void FullscreenUI::MacroDialog::Open(SettingsInterface* bsi, std::string_view section, u32 macro_index,
                                     const ControllerInfo* ci)
{
  m_section = section;
  m_macro_index = macro_index;
  m_ci = ci;
  m_game_settings = IsEditingGameSettings(bsi);
  m_actions = LoadMacroSequence(bsi, m_section.c_str(), m_macro_index, m_ci, &m_loop);
  SetTitleAndOpen(fmt::format(FSUI_FSTR("Macro {} Sequence"), macro_index + 1));
}

void FullscreenUI::MacroDialog::ClearState()
{
  PopupDialog::ClearState();

  if (m_recording)
    InputManager::StopMacroRecording();

  m_recording = false;
  m_section = {};
  m_ci = nullptr;
  m_actions = {};
  m_recorded = {};
  m_held_binds = {};
}

void FullscreenUI::MacroDialog::LoadSequence()
{
  const auto lock = Core::GetSettingsLock();
  m_actions =
    LoadMacroSequence(GetEditingSettingsInterface(m_game_settings), m_section.c_str(), m_macro_index, m_ci, &m_loop);
}

void FullscreenUI::MacroDialog::SaveSequence()
{
  const auto lock = Core::GetSettingsLock();
  SaveMacroSequence(GetEditingSettingsInterface(m_game_settings), m_section.c_str(), m_macro_index, m_ci, m_actions,
                    m_loop);
}

void FullscreenUI::MacroDialog::OpenQuickSetupDialog()
{
  // Shared with the button selection dialog's callback.
  struct QuickSetupState
  {
    u32 bind_index = InputManager::MacroSequenceAction::WAIT_BIND_INDEX;
    s32 interval = 0;
  };

  OpenCustomDialog(
    FSUI_STR("Quick Setup"), LAYOUT_SMALL_POPUP_PADDING, LAYOUT_SMALL_POPUP_PADDING, ImVec2(600.0f, 0.0f), ImVec2(),
    [serial = GetSerial(), ci = m_ci, state = std::make_shared<QuickSetupState>()]() {
      BeginMenuButtons();
      ResetFocusHere();

      const ControllerBindingInfo* bi = FindMacroBind(ci, state->bind_index);
      if (MenuButtonWithValue(FSUI_ICONVSTR(ICON_FA_GAMEPAD, "Button"), FSUI_VSTR("The button to hold or toggle."),
                              bi ? ci->GetBindingDisplayName(*bi) : FSUI_VSTR("-")))
      {
        ChoiceDialogOptions options;
        std::vector<u32> option_binds;
        for (const ControllerBindingInfo& obi : ci->bindings)
        {
          if (obi.type == InputBindingType::Motor)
            continue;

          options.emplace_back(ci->GetBindingDisplayName(obi), obi.bind_index == state->bind_index);
          option_binds.push_back(obi.bind_index);
        }

        OpenChoiceDialog(FSUI_VSTR("Select Button"), false, std::move(options),
                         [state, option_binds = std::move(option_binds)](s32 index, const std::string&, bool) {
                           if (index >= 0 && static_cast<size_t>(index) < option_binds.size())
                             state->bind_index = option_binds[index];
                         });
      }

      ImGui::SetNextItemWidth(ImGui::GetCurrentWindow()->WorkRect.GetWidth());
      ImGui::SliderInt("##interval", &state->interval, 0, 60,
                       (state->interval == 0) ? FSUI_CSTR("Hold") : FSUI_CSTR("Toggle every %d frames"),
                       ImGuiSliderFlags_NoInput);

      EndMenuButtons();

      ImGui::Dummy(LayoutScale(0.0f, 10.0f));

      BeginHorizontalMenuButtons(2, 200.0f);
      const bool apply = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_CHECK, "Apply"), bi != nullptr);
      const bool cancel = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Cancel"));
      EndHorizontalMenuButtons();

      if (apply)
      {
        // Replaces the sequence with one which holds the button, or toggles it (turbo).
        if (MacroDialog* const dialog = FindDialog<MacroDialog>(serial))
        {
          dialog->m_actions =
            InputManager::ConvertLegacyMacroToSequence(bi->name, 1.0f, static_cast<u32>(state->interval), *ci);
          dialog->m_loop = true;
          dialog->SaveSequence();
        }

        CloseCurrentDialog();
      }
      else if (cancel)
      {
        CloseCurrentDialog();
      }
    });
}

void FullscreenUI::MacroDialog::StartRecording()
{
  m_recording = true;
  m_recorded = {};
  m_held_binds = {};
  m_time_remaining = FIRST_INPUT_TIMEOUT_SECONDS;

  // Updates from an earlier recording can still be queued, so each is tagged with the recording it came from. Serials
  // are unique, so the dialog with this serial can only be a macro dialog.
  InputManager::MacroRecordingCallback callback =
    [serial = GetSerial(), recording_id = ++m_recording_id](const InputManager::MacroSequenceAction& action) {
      VideoThread::RunOnThread([serial, recording_id, action]() {
        if (MacroDialog* const dialog = FindDialog<MacroDialog>(serial))
          dialog->OnRecordedAction(recording_id, action);
      });
    };

  const auto lock = Core::GetSettingsLock();
  InputManager::StartMacroRecording(*GetEditingSettingsInterface(m_game_settings), m_section, *m_ci,
                                    std::move(callback));
}

void FullscreenUI::MacroDialog::OnRecordedAction(u32 recording_id, const InputManager::MacroSequenceAction& action)
{
  if (recording_id != m_recording_id || !m_recording)
    return;

  // Recording stops once nothing has been pressed for a while.
  const auto it = std::ranges::find(m_held_binds, action.bind_index);
  if (action.value != 0.0f && it == m_held_binds.end())
    m_held_binds.push_back(action.bind_index);
  else if (action.value == 0.0f && it != m_held_binds.end())
    m_held_binds.erase(it);
  m_time_remaining = IDLE_TIMEOUT_SECONDS;

  m_recorded.push_back(action);
  m_actions = InputManager::ConvertRecordedMacroActions(m_recorded, false);
  m_scroll_to_bottom = true;
}

void FullscreenUI::MacroDialog::StopRecording(bool save)
{
  m_recording = false;
  InputManager::StopMacroRecording();
  QueueResetFocus(FocusResetType::Other);

  // Nothing recorded leaves the sequence as it was.
  if (!save || m_recorded.empty())
  {
    LoadSequence();
    return;
  }

  m_actions = InputManager::ConvertRecordedMacroActions(m_recorded, true);
  m_recorded = {};
  m_held_binds = {};
  m_scroll_to_bottom = true;
  SaveSequence();
}

void FullscreenUI::MacroDialog::DrawSequence(float width)
{
  // TODO: Edit individual actions.
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, LayoutScale(10.0f, 10.0f));
  ImGui::PushStyleColor(ImGuiCol_ChildBg, UIStyle.PopupFrameBackgroundColor);
  ImGui::PushFont(nullptr, UIStyle.MediumFontSize, UIStyle.NormalFontWeight);

  if (ImGui::BeginChild("##sequence", ImVec2(width, LayoutScale(230.0f)), ImGuiChildFlags_AlwaysUseWindowPadding,
                        ImGuiWindowFlags_NoNav))
  {
    if (m_actions.empty())
    {
      ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.MutedTextColor);
      TextUnformatted(FSUI_VSTR("No inputs."));
      ImGui::PopStyleColor();
    }

    // Press/release markers and waits get their own columns, with a line between rows.
    const float marker_width = LayoutScale(36.0f);
    const float row_padding = LayoutScale(8.0f);
    const float row_width = ImGui::GetContentRegionAvail().x;
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    for (const InputManager::MacroSequenceAction& action : m_actions)
    {
      const ImVec2 row_pos = ImGui::GetCursorScreenPos();
      ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.MutedTextColor);
      if (action.bind_index == InputManager::MacroSequenceAction::WAIT_BIND_INDEX)
      {
        // Waits are dimmed.
        TextUnformatted(TinyString::from_format(ICON_FA_HOURGLASS_HALF "  {}",
                                                TinyString::from_format(FSUI_FSTR("{} frames"), action.frames)));
        ImGui::PopStyleColor();
      }
      else
      {
        const bool released = (action.value == 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, released ? UIStyle.MutedTextColor : UIStyle.AccentColor);
        TextUnformatted(released ? std::string_view(ICON_FA_ARROW_UP) : std::string_view(ICON_FA_ARROW_DOWN));
        ImGui::PopStyleColor();
        ImGui::PopStyleColor();

        const ControllerBindingInfo* bi = FindMacroBind(m_ci, action.bind_index);
        ImGui::SameLine(marker_width);
        if (bi && bi->icon_name && bi->icon_name[0] != '\0')
          TextUnformatted(TinyString::from_format("{} {}", bi->icon_name, m_ci->GetBindingDisplayName(*bi)));
        else
          TextUnformatted(bi ? m_ci->GetBindingDisplayName(*bi) : std::string_view());

        // Only partial presses of analog inputs need a value.
        if (action.value != 0.0f && action.value != 1.0f)
        {
          const TinyString value = TinyString::from_format("{}%", static_cast<int>(std::round(action.value * 100.0f)));
          ImGui::SameLine(row_width - ImGui::CalcTextSize(value.c_str()).x);
          ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.MutedTextColor);
          TextUnformatted(value);
          ImGui::PopStyleColor();
        }
      }

      // The same padding above and below the line.
      const float line_y = row_pos.y + ImGui::GetTextLineHeight() + row_padding;
      dl->AddLine(ImVec2(row_pos.x, line_y), ImVec2(row_pos.x + row_width, line_y),
                  ImGui::GetColorU32(UIStyle.BorderColor));
      ImGui::Dummy(ImVec2(
        0.0f, std::max(line_y + row_padding - ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y, 0.0f)));
    }

    if (m_scroll_to_bottom)
    {
      ImGui::SetScrollHereY(1.0f);
      m_scroll_to_bottom = false;
    }
  }
  ImGui::EndChild();

  // Summary of the sequence below the list.
  if (!m_actions.empty())
  {
    u32 num_inputs = 0, total_frames = 0;
    for (const InputManager::MacroSequenceAction& action : m_actions)
    {
      if (action.bind_index == InputManager::MacroSequenceAction::WAIT_BIND_INDEX)
        total_frames += action.frames;
      else
        num_inputs++;
    }

    ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.MutedTextColor);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + LayoutScale(10.0f));
    TextUnformatted(TinyString::from_format(FSUI_FSTR("{0} inputs, {1} frames"), num_inputs, total_frames));
    ImGui::PopStyleColor();
  }

  ImGui::PopFont();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
}

void FullscreenUI::MacroDialog::Draw()
{
  if (!IsOpen())
    return;

  // Holding an input keeps the recording going.
  if (m_recording && m_held_binds.empty())
  {
    m_time_remaining -= ImGui::GetIO().DeltaTime;
    if (m_time_remaining <= 0.0f)
    {
      m_time_remaining = 0.0f;
      StopRecording(true);
    }
  }

  if (!BeginRender(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                   LayoutScale(800.0f, 0.0f)))
  {
    ClearState();
    return;
  }

  const float width = ImGui::GetContentRegionAvail().x;
  DrawSequence(width);
  ImGui::Dummy(LayoutScale(0.0f, 10.0f));

  if (m_recording)
  {
    const float timeout = m_recorded.empty() ? FIRST_INPUT_TIMEOUT_SECONDS : IDLE_TIMEOUT_SECONDS;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(3.0f));
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, UIStyle.SecondaryColor);
    ImGui::ProgressBar(m_time_remaining / timeout, ImVec2(width, LayoutScale(6.0f)), "");
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImGui::Dummy(LayoutScale(0.0f, 10.0f));

    // The recording takes the pad and keyboard, so the buttons are for the mouse, which it leaves alone.
    BeginHorizontalMenuButtons(2, 200.0f);
    const bool stop = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_STOP, "Stop"));
    const bool cancel = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Cancel"));
    EndHorizontalMenuButtons();

    if (stop || cancel)
      StopRecording(stop);
  }
  else
  {
    BeginHorizontalMenuButtons(4, 200.0f);
    ResetFocusHere();
    const bool record = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_CIRCLE, "Record"));
    const bool clear = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_ERASER, "Clear"), !m_actions.empty());
    const bool quick_setup = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_WAND_MAGIC_SPARKLES, "Quick Setup"));
    const bool close = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Close"));
    EndHorizontalMenuButtons();

    if (record)
    {
      StartRecording();
    }
    else if (clear)
    {
      m_actions = {};
      SaveSequence();
    }
    else if (quick_setup)
    {
      OpenQuickSetupDialog();
    }
    else if (close)
    {
      StartClose();
    }
  }

  EndRender();
}

void FullscreenUI::BeginEffectBinding(SettingsInterface* bsi, InputBindingType type, const char* section,
                                      const char* key, std::string_view display_name)
{
  // vibration motors use a list to select
  const bool game_settings = IsEditingGameSettings(bsi);
  Host::RunOnCoreThread([type, section = std::string(section), key = std::string(key),
                         display_name = std::string(display_name), game_settings]() mutable {
    const InputManager::DeviceEffectList effects = InputManager::EnumerateDeviceEffects(type);
    std::vector<std::pair<std::string, std::string>> effect_names;
    for (const auto& [eff_type, eff_key] : effects)
    {
      SmallString binding = InputManager::ConvertInputBindingKeyToString(eff_type, eff_key);
      std::string name(binding);
      InputManager::PrettifyInputBinding(binding, false);
      effect_names.emplace_back(std::move(name), std::string(binding));
    }

    VideoThread::RunOnThread([type, section = std::move(section), key = std::move(key),
                              display_name = std::move(display_name), effect_names = std::move(effect_names),
                              game_settings]() mutable {
      if (effect_names.empty())
      {
        ShowToast(OSDMessageType::Info, {},
                  (type == InputBindingType::Motor) ? FSUI_STR("No devices with vibration motors were detected.") :
                                                      FSUI_STR("No devices with LEDs were detected."));
        return;
      }

      SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
      const TinyString current_binding = bsi->GetTinyStringValue(section.c_str(), key.c_str());
      size_t current_index = effect_names.size();
      ChoiceDialogOptions options;
      options.reserve(effect_names.size() + 1);
      for (size_t i = 0; i < effect_names.size(); i++)
      {
        const bool this_index = (current_binding.view() == effect_names[i].first);
        current_index = this_index ? i : current_index;
        options.emplace_back(std::move(effect_names[i].second), this_index);
      }

      // empty/no mapping value
      if (type == InputBindingType::Motor)
        options.emplace_back(FSUI_STR("No Vibration"), current_binding.empty());
      else if (type == InputBindingType::LED)
        options.emplace_back(FSUI_STR("No LED"), current_binding.empty());

      // add current value to list if it's not currently available
      if (!current_binding.empty() && current_index == effect_names.size())
        options.emplace_back(std::make_pair(std::string(current_binding.view()), true));

      OpenChoiceDialog(display_name, false, std::move(options),
                       [game_settings, section = std::string(section), key = std::string(key),
                        effect_names = std::move(effect_names)](s32 index, const std::string& title, bool checked) {
                         if (index < 0)
                           return;

                         const auto lock = Core::GetSettingsLock();
                         SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                         if (static_cast<size_t>(index) == effect_names.size())
                         {
                           bsi->DeleteValue(section.c_str(), key.c_str());
                         }
                         else
                         {
                           bsi->SetStringValue(section.c_str(), key.c_str(),
                                               effect_names[static_cast<size_t>(index)].first.c_str());
                         }
                         SetSettingsChanged(bsi);
                       });
    });
  });
}

bool FullscreenUI::DrawToggleSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                     const char* section, const char* key, bool default_value,
                                     bool enabled /* = true */, bool allow_tristate /* = true */)
{
  if (!allow_tristate || !IsEditingGameSettings(bsi))
  {
    bool value = bsi->GetBoolValue(section, key, default_value);
    if (!ToggleButton(title, summary, &value, enabled))
      return false;

    bsi->SetBoolValue(section, key, value);
  }
  else
  {
    std::optional<bool> value(false);
    if (!bsi->FindBoolValue(section, key, &value.value()))
      value.reset();
    if (!ThreeWayToggleButton(title, summary, &value, enabled))
      return false;

    if (value.has_value())
      bsi->SetBoolValue(section, key, value.value());
    else
      bsi->DeleteValue(section, key);
  }

  SetSettingsChanged(bsi);
  return true;
}

void FullscreenUI::DrawIntListSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                      const char* section, const char* key, int default_value,
                                      std::span<const char* const> options, bool translate_options /* = true */,
                                      int option_offset /* = 0 */, bool enabled /* = true */,
                                      std::string_view tr_context /* = TR_CONTEXT */)
{
  const bool game_settings = IsEditingGameSettings(bsi);

  const std::optional<int> value =
    bsi->GetOptionalIntValue(section, key, game_settings ? std::nullopt : std::optional<int>(default_value));
  const int index = value.has_value() ? (value.value() - option_offset) : std::numeric_limits<int>::min();
  const std::string_view value_text =
    (value.has_value()) ?
      ((index < 0 || static_cast<size_t>(index) >= options.size()) ?
         FSUI_VSTR("Unknown") :
         (translate_options ? Host::TranslateToStringView(tr_context, options[index]) : options[index])) :
      FSUI_VSTR("Use Global Setting");

  const bool use_dropdown = (options.size() <= 5);
  if (MenuActionButton(title, summary, value_text, use_dropdown, enabled))
  {
    DropdownDialogOptions cd_options;
    cd_options.reserve(options.size() + 1);
    if (game_settings)
      cd_options.emplace_back(FSUI_STR("Use Global Setting"), !value.has_value());
    for (size_t i = 0; i < options.size(); i++)
    {
      cd_options.emplace_back(translate_options ? Host::TranslateToString(tr_context, options[i]) :
                                                  std::string(options[i]),
                              (i == static_cast<size_t>(index)));
    }
    if (!use_dropdown)
    {
      OpenChoiceDialog(title, false, std::move(cd_options),
                       [game_settings, section = TinyString(section), key = TinyString(key),
                        option_offset](s32 index, const std::string& title, bool checked) {
                         if (index < 0)
                           return;

                         const auto lock = Core::GetSettingsLock();
                         SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                         if (game_settings)
                         {
                           if (index == 0)
                             bsi->DeleteValue(section, key);
                           else
                             bsi->SetIntValue(section, key, index - 1 + option_offset);
                         }
                         else
                         {
                           bsi->SetIntValue(section, key, index + option_offset);
                         }

                         SetSettingsChanged(bsi);
                       });
    }
    else
    {
      OpenDropdownDialog(title, std::move(cd_options),
                         [game_settings, section = TinyString(section), key = TinyString(key),
                          option_offset](s32 index, const std::string& title) {
                           if (index < 0)
                             return;

                           const auto lock = Core::GetSettingsLock();
                           SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                           if (game_settings)
                           {
                             if (index == 0)
                               bsi->DeleteValue(section, key);
                             else
                               bsi->SetIntValue(section, key, index - 1 + option_offset);
                           }
                           else
                           {
                             bsi->SetIntValue(section, key, index + option_offset);
                           }

                           SetSettingsChanged(bsi);
                         });
    }
  }
}

void FullscreenUI::DrawIntListSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                      const char* section, const char* key, int default_value,
                                      std::span<const u8> values, const char* (*to_display_name_function)(u8 value),
                                      bool enabled /* = true */)
{
  static constexpr auto value_to_index = [](s32 value, const std::span<const u8> values) {
    for (size_t i = 0; i < values.size(); i++)
    {
      if (values[i] == value)
        return static_cast<int>(i);
    }

    return -1;
  };

  const bool game_settings = IsEditingGameSettings(bsi);

  const std::optional<int> value =
    bsi->GetOptionalIntValue(section, key, game_settings ? std::nullopt : std::optional<int>(default_value));
  const int index = value.has_value() ? value_to_index(value.value(), values) : -1;
  const std::string_view value_text =
    (value.has_value()) ?
      ((index < 0) ? FSUI_VSTR("Unknown") : std::string_view(to_display_name_function(values[index]))) :
      FSUI_VSTR("Use Global Setting");

  if (MenuActionButton(title, summary, value_text, false, enabled))
  {
    ChoiceDialogOptions cd_options;
    cd_options.reserve(values.size() + 1);
    if (game_settings)
      cd_options.emplace_back(FSUI_STR("Use Global Setting"), !value.has_value());
    for (size_t i = 0; i < values.size(); i++)
      cd_options.emplace_back(to_display_name_function(values[i]), (i == static_cast<size_t>(index)));
    OpenChoiceDialog(title, false, std::move(cd_options),
                     [game_settings, section = TinyString(section), key = TinyString(key),
                      values](s32 index, const std::string& title, bool checked) {
                       if (index < 0)
                         return;

                       const auto lock = Core::GetSettingsLock();
                       SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                       if (game_settings)
                       {
                         if (index == 0)
                           bsi->DeleteValue(section, key);
                         else
                           bsi->SetIntValue(section, key, values[index - 1]);
                       }
                       else
                       {
                         bsi->SetIntValue(section, key, values[index]);
                       }

                       SetSettingsChanged(bsi);
                     });
  }
}

void FullscreenUI::DrawIntRangeSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                       const char* section, const char* key, int default_value, int min_value,
                                       int max_value, const char* format /* = "%d" */, bool enabled /* = true */)
{
  DrawIntRangeSetting(
    bsi, title, summary, section, key, default_value, min_value, max_value,
    [](const void* param, int value) { return SmallString::from_sprintf(static_cast<const char*>(param), value); },
    format, enabled, nullptr);
}

void FullscreenUI::DrawIntRangeSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                       const char* section, const char* key, int default_value, int min_value,
                                       int max_value, SmallString (*format_function)(const void* param, int value),
                                       const void* format_function_param, bool enabled, void (*changed_callback)())
{
  const bool game_settings = IsEditingGameSettings(bsi);
  const std::optional<int> value =
    bsi->GetOptionalIntValue(section, key, game_settings ? std::nullopt : std::optional<int>(default_value));
  SmallString sstr = value.has_value() ? format_function(format_function_param, value.value()) :
                                         SmallString(FSUI_VSTR("Use Global Setting"));

  const bool pressed = MenuActionButton(title, summary, sstr, false, enabled);

  // use setting key to avoid id conflicts
  sstr.format("{}##{}-intrange", title, key);
  if (pressed)
    OpenFixedPopupDialog(sstr);

  if (!IsFixedPopupDialogOpen(sstr) ||
      !BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                             LayoutScale(600.0f, 0.0f), LayoutScale(0.0, 250.0f)))
  {
    return;
  }

  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);
  TextAlignedMultiLine(0.0f, IMSTR_START_END(summary));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Value Range"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::TextUnformatted(format_function(format_function_param, min_value).c_str());
  ImGui::SameLine();
  ImGui::TextUnformatted(" - ");
  ImGui::SameLine();
  ImGui::TextUnformatted(format_function(format_function_param, max_value).c_str());
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Default Value"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::TextUnformatted(format_function(format_function_param, default_value).c_str());
  ImGui::PopFont();
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  BeginMenuButtons();
  ResetFocusHere();

  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
  ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, LayoutScale(15.0f));

  ImGui::SetNextItemWidth(ImGui::GetCurrentWindow()->WorkRect.GetWidth());
  s32 dlg_value = static_cast<s32>(value.value_or(default_value));

  if (ImGui::SliderInt("##value", &dlg_value, min_value, max_value,
                       format_function(format_function_param, dlg_value).c_str(),
                       ImGuiSliderFlags_NoInput | ImGuiSliderFlags_NoFormat))
  {
    if (IsEditingGameSettings(bsi) && dlg_value == default_value)
      bsi->DeleteValue(section, key);
    else
      bsi->SetIntValue(section, key, dlg_value);

    SetSettingsChanged(bsi);

    if (changed_callback)
      changed_callback();
  }

  ImGui::PopStyleVar(4);

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
    CloseFixedPopupDialog();
  EndMenuButtons();

  EndFixedPopupDialog();
}

void FullscreenUI::DrawFloatSpinBoxSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                           const char* section, const char* key, float default_value, float min_value,
                                           float max_value, float step_value, float multiplier,
                                           const char* format /* = "%f" */, bool enabled /* = true */)
{
  const bool game_settings = IsEditingGameSettings(bsi);
  const std::optional<float> value =
    bsi->GetOptionalFloatValue(section, key, game_settings ? std::nullopt : std::optional<float>(default_value));
  SmallString sstr = value.has_value() ? SmallString::from_sprintf(format, value.value() * multiplier) :
                                         SmallString(FSUI_VSTR("Use Global Setting"));

  static bool manual_input = false;
  static bool activate_manual_input = false;

  const bool pressed = MenuActionButton(title, summary, sstr, false, enabled);

  // use setting key to avoid id conflicts
  sstr.format("{}##{}-floatspin", title, key);
  if (pressed)
  {
    OpenFixedPopupDialog(sstr);
    manual_input = false;
    activate_manual_input = false;
  }

  if (!IsFixedPopupDialogOpen(sstr) ||
      !BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                             LayoutScale(650.0f, 0.0f), LayoutScale(0.0, 250.0f)))
  {
    return;
  }

  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);
  TextAlignedMultiLine(0.0f, IMSTR_START_END(summary));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Value Range"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::Text(format, min_value * multiplier);
  ImGui::SameLine();
  ImGui::TextUnformatted(" - ");
  ImGui::SameLine();
  ImGui::Text(format, max_value * multiplier);
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Default Value"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::Text(format, default_value * multiplier);
  ImGui::PopFont();
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  ResetFocusHere();

  float dlg_value = value.value_or(default_value) * multiplier;
  bool dlg_value_changed = false;

  char str_value[32];
  std::snprintf(str_value, std::size(str_value), format, dlg_value);

  if (manual_input)
  {
    BeginMenuButtons();

    const float end = ImGui::GetCurrentWindow()->WorkRect.GetWidth();
    ImGui::SetNextItemWidth(end);

    // round trip to drop any suffixes (e.g. percent)
    if (auto tmp_value = StringUtil::FromChars<float>(str_value); tmp_value.has_value())
    {
      std::snprintf(str_value, std::size(str_value),
                    ((tmp_value.value() - std::floor(tmp_value.value())) < 0.01f) ? "%.0f" : "%f", tmp_value.value());
    }

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

    const ImGuiInputTextFlags input_flags =
      ImGuiInputTextFlags_CharsDecimal |
      (std::exchange(activate_manual_input, false) ? ImGuiInputTextFlags_AlwaysActivate : ImGuiInputTextFlags_None);
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputText, false);
    if (ImGui::InputText("##value", str_value, std::size(str_value), input_flags))
    {
      dlg_value = StringUtil::FromChars<float>(str_value).value_or(dlg_value);
      dlg_value_changed = true;
    }
    ImGui::PopItemFlag();
    HandleOnScreenKeyboard(OnScreenKeyboardMode::Numeric, true, min_value < 0.0f);

    ImGui::PopStyleVar(2);

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  }
  else
  {
    BeginHorizontalMenuButtons(5);
    HorizontalMenuButton(str_value, false);

    float step = 0;
    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
    if (HorizontalMenuButton(ICON_FA_CHEVRON_UP))
      step = step_value;
    if (HorizontalMenuButton(ICON_FA_CHEVRON_DOWN))
      step = -step_value;
    ImGui::PopItemFlag();
    if (HorizontalMenuButton(ICON_FA_KEYBOARD))
    {
      manual_input = true;
      activate_manual_input = true;
      QueueResetFocus(FocusResetType::Other);
    }
    if (HorizontalMenuButton(ICON_FA_ARROW_ROTATE_LEFT))
    {
      bsi->DeleteValue(section, key);
      SetSettingsChanged(bsi);
    }

    EndHorizontalMenuButtons(10.0f);

    if (step != 0)
    {
      dlg_value += step * multiplier;
      dlg_value_changed = true;
    }

    BeginMenuButtons();
  }

  if (dlg_value_changed)
  {
    dlg_value = std::clamp(dlg_value / multiplier, min_value, max_value);
    bsi->SetFloatValue(section, key, dlg_value);
    SetSettingsChanged(bsi);
  }

  if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
    CloseFixedPopupDialog();
  EndMenuButtons();

  EndFixedPopupDialog();
}

bool FullscreenUI::DrawIntRectSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                      const char* section, const char* left_key, int default_left, const char* top_key,
                                      int default_top, const char* right_key, int default_right, const char* bottom_key,
                                      int default_bottom, int min_value, int max_value, const char* format /* = "%d" */,
                                      bool enabled /* = true */)
{
  const bool game_settings = IsEditingGameSettings(bsi);
  const std::optional<int> left_value =
    bsi->GetOptionalIntValue(section, left_key, game_settings ? std::nullopt : std::optional<int>(default_left));
  const std::optional<int> top_value =
    bsi->GetOptionalIntValue(section, top_key, game_settings ? std::nullopt : std::optional<int>(default_top));
  const std::optional<int> right_value =
    bsi->GetOptionalIntValue(section, right_key, game_settings ? std::nullopt : std::optional<int>(default_right));
  const std::optional<int> bottom_value =
    bsi->GetOptionalIntValue(section, bottom_key, game_settings ? std::nullopt : std::optional<int>(default_bottom));
  SmallString sstr = SmallString::from_format(
    "{}/{}/{}/{}",
    left_value.has_value() ? TinyString::from_sprintf(format, left_value.value()) : TinyString(FSUI_VSTR("Default")),
    top_value.has_value() ? TinyString::from_sprintf(format, top_value.value()) : TinyString(FSUI_VSTR("Default")),
    right_value.has_value() ? TinyString::from_sprintf(format, right_value.value()) : TinyString(FSUI_VSTR("Default")),
    bottom_value.has_value() ? TinyString::from_sprintf(format, bottom_value.value()) :
                               TinyString(FSUI_VSTR("Default")));

  const bool pressed = MenuActionButton(title, summary, sstr, false, enabled);

  // use setting key to avoid id conflicts
  sstr.format("{}##{}-intrect", title, left_key);
  if (pressed)
    OpenFixedPopupDialog(sstr);

  if (!IsFixedPopupDialogOpen(sstr) ||
      !BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                             ImVec2(LayoutScale(500.0f), 0.0f), LayoutScale(0.0, 250.0f)))
  {
    return false;
  }

  s32 dlg_left_value = static_cast<s32>(left_value.value_or(default_left));
  s32 dlg_top_value = static_cast<s32>(top_value.value_or(default_top));
  s32 dlg_right_value = static_cast<s32>(right_value.value_or(default_right));
  s32 dlg_bottom_value = static_cast<s32>(bottom_value.value_or(default_bottom));
  bool changed = false;

  BeginMenuButtons();
  ResetFocusHere();

  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
  ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, LayoutScale(15.0f));

  const float midpoint = LayoutScale(150.0f);
  const float end = (ImGui::GetCurrentWindow()->WorkRect.GetWidth() - midpoint) + ImGui::GetStyle().WindowPadding.x;
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  ImGui::TextUnformatted(IMSTR_START_END(FSUI_VSTR("Left: ")));
  ImGui::PopFont();
  ImGui::SameLine(midpoint);
  ImGui::SetNextItemWidth(end);
  const bool left_modified =
    ImGui::SliderInt("##left", &dlg_left_value, min_value, max_value, format, ImGuiSliderFlags_NoInput);
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  ImGui::TextUnformatted(IMSTR_START_END(FSUI_VSTR("Top: ")));
  ImGui::PopFont();
  ImGui::SameLine(midpoint);
  ImGui::SetNextItemWidth(end);
  const bool top_modified =
    ImGui::SliderInt("##top", &dlg_top_value, min_value, max_value, format, ImGuiSliderFlags_NoInput);
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  ImGui::TextUnformatted(IMSTR_START_END(FSUI_VSTR("Right: ")));
  ImGui::PopFont();
  ImGui::SameLine(midpoint);
  ImGui::SetNextItemWidth(end);
  const bool right_modified =
    ImGui::SliderInt("##right", &dlg_right_value, min_value, max_value, format, ImGuiSliderFlags_NoInput);
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  ImGui::PushFont(nullptr, 0.0f, UIStyle.BoldFontWeight);
  ImGui::TextUnformatted(IMSTR_START_END(FSUI_VSTR("Bottom: ")));
  ImGui::PopFont();
  ImGui::SameLine(midpoint);
  ImGui::SetNextItemWidth(end);
  const bool bottom_modified =
    ImGui::SliderInt("##bottom", &dlg_bottom_value, min_value, max_value, format, ImGuiSliderFlags_NoInput);
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  if (left_modified)
  {
    if (IsEditingGameSettings(bsi) && dlg_left_value == default_left)
      bsi->DeleteValue(section, left_key);
    else
      bsi->SetIntValue(section, left_key, dlg_left_value);
  }
  if (top_modified)
  {
    if (IsEditingGameSettings(bsi) && dlg_top_value == default_top)
      bsi->DeleteValue(section, top_key);
    else
      bsi->SetIntValue(section, top_key, dlg_top_value);
  }
  if (right_modified)
  {
    if (IsEditingGameSettings(bsi) && dlg_right_value == default_right)
      bsi->DeleteValue(section, right_key);
    else
      bsi->SetIntValue(section, right_key, dlg_right_value);
  }
  if (bottom_modified)
  {
    if (IsEditingGameSettings(bsi) && dlg_bottom_value == default_bottom)
      bsi->DeleteValue(section, bottom_key);
    else
      bsi->SetIntValue(section, bottom_key, dlg_bottom_value);
  }

  changed = (left_modified || top_modified || right_modified || bottom_modified);
  if (changed)
    SetSettingsChanged(bsi);

  ImGui::PopStyleVar(4);

  if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
    CloseFixedPopupDialog();
  EndMenuButtons();

  EndFixedPopupDialog();

  return changed;
}

void FullscreenUI::DrawIntSpinBoxSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                         const char* section, const char* key, int default_value, int min_value,
                                         int max_value, int step_value, const char* format /* = "%d" */,
                                         bool enabled /* = true */, void (*changed_callback)() /* = nullptr */)
{
  DrawIntSpinBoxSetting(
    bsi, title, summary, section, key, default_value, min_value, max_value, step_value,
    [](const void* param, int value) { return SmallString::from_sprintf(static_cast<const char*>(param), value); },
    format, enabled, changed_callback);
}

void FullscreenUI::DrawIntSpinBoxSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                         const char* section, const char* key, int default_value, int min_value,
                                         int max_value, int step_value,
                                         SmallString (*format_function)(const void* param, int value),
                                         const void* format_function_param, bool enabled, void (*changed_callback)())
{
  const bool game_settings = IsEditingGameSettings(bsi);
  const std::optional<int> value =
    bsi->GetOptionalIntValue(section, key, game_settings ? std::nullopt : std::optional<int>(default_value));
  SmallString sstr = value.has_value() ? format_function(format_function_param, value.value()) :
                                         SmallString(FSUI_VSTR("Use Global Setting"));

  static bool manual_input = false;
  static bool activate_manual_input = false;

  const bool pressed = MenuActionButton(title, summary, sstr, false, enabled);

  // use setting key to avoid id conflicts
  sstr.format("{}##{}-intspin", title, key);
  if (pressed)
  {
    OpenFixedPopupDialog(sstr);
    manual_input = false;
    activate_manual_input = false;
  }

  if (!IsFixedPopupDialogOpen(sstr) ||
      !BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                             LayoutScale(650.0f, 0.0f), LayoutScale(0.0, 250.0f)))
  {
    return;
  }

  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);
  TextAlignedMultiLine(0.0f, IMSTR_START_END(summary));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Value Range"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::TextUnformatted(format_function(format_function_param, min_value).c_str());
  ImGui::SameLine();
  ImGui::TextUnformatted(" - ");
  ImGui::SameLine();
  ImGui::TextUnformatted(format_function(format_function_param, max_value).c_str());
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Default Value"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::TextUnformatted(format_function(format_function_param, default_value).c_str());
  ImGui::PopFont();
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  ResetFocusHere();

  s32 dlg_value = static_cast<s32>(value.value_or(default_value));
  bool dlg_value_changed = false;

  if (manual_input)
  {
    BeginMenuButtons();

    const float end = ImGui::GetCurrentWindow()->WorkRect.GetWidth();
    ImGui::SetNextItemWidth(end);

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

    char str_value[32];
    std::snprintf(str_value, std::size(str_value), "%d", dlg_value);
    const ImGuiInputTextFlags input_flags =
      ImGuiInputTextFlags_CharsDecimal |
      (std::exchange(activate_manual_input, false) ? ImGuiInputTextFlags_AlwaysActivate : ImGuiInputTextFlags_None);
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputText, false);
    if (ImGui::InputText("##value", str_value, std::size(str_value), input_flags))
    {
      dlg_value = StringUtil::FromChars<s32>(str_value).value_or(dlg_value);
      dlg_value_changed = true;
    }
    ImGui::PopItemFlag();
    HandleOnScreenKeyboard(OnScreenKeyboardMode::Numeric, false, min_value < 0);

    ImGui::PopStyleVar(2);

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  }
  else
  {
    BeginHorizontalMenuButtons(5);
    HorizontalMenuButton(format_function(format_function_param, dlg_value), false);

    s32 step = 0;
    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
    if (HorizontalMenuButton(ICON_FA_CHEVRON_UP))
      step = step_value;
    if (HorizontalMenuButton(ICON_FA_CHEVRON_DOWN))
      step = -step_value;
    ImGui::PopItemFlag();
    if (HorizontalMenuButton(ICON_FA_KEYBOARD))
    {
      manual_input = true;
      activate_manual_input = true;
      QueueResetFocus(FocusResetType::Other);
    }
    if (HorizontalMenuButton(ICON_FA_ARROW_ROTATE_LEFT))
    {
      bsi->DeleteValue(section, key);
      SetSettingsChanged(bsi);

      if (changed_callback)
        changed_callback();
    }

    EndHorizontalMenuButtons(10.0f);

    if (step != 0)
    {
      dlg_value += step;
      dlg_value_changed = true;
    }

    BeginMenuButtons();
  }

  if (dlg_value_changed)
  {
    dlg_value = std::clamp(dlg_value, min_value, max_value);
    bsi->SetIntValue(section, key, dlg_value);
    SetSettingsChanged(bsi);

    if (changed_callback)
      changed_callback();
  }

  if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
    CloseFixedPopupDialog();
  EndMenuButtons();

  EndFixedPopupDialog();
}

void FullscreenUI::DrawStringListSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                         const char* section, const char* key, const char* default_value,
                                         std::span<const char* const> options,
                                         std::span<const char* const> option_values, bool enabled /* = true */,
                                         bool use_dropdown /* = false */,
                                         void (*changed_callback)(std::string_view) /* = nullptr */,
                                         std::string_view tr_context /* = TR_CONTEXT */)
{
  const bool game_settings = IsEditingGameSettings(bsi);
  const std::optional<SmallString> value(bsi->GetOptionalSmallStringValue(
    section, key, game_settings ? std::nullopt : std::optional<const char*>(default_value)));

  DebugAssert(options.size() == option_values.size());

  size_t index = options.size();
  if (value.has_value())
  {
    for (size_t i = 0; i < options.size(); i++)
    {
      if (value == option_values[i])
      {
        index = i;
        break;
      }
    }
  }

  if (MenuActionButton(title, summary,
                       value.has_value() ?
                         ((index < options.size()) ? TRANSLATE_SV(tr_context, options[index]) : FSUI_VSTR("Unknown")) :
                         FSUI_VSTR("Use Global Setting"),
                       use_dropdown, enabled))
  {
    ChoiceDialogOptions cd_options;
    cd_options.reserve(options.size() + 1);
    if (game_settings)
      cd_options.emplace_back(FSUI_STR("Use Global Setting"), !value.has_value());
    for (size_t i = 0; i < options.size(); i++)
    {
      cd_options.emplace_back(TRANSLATE_STR(tr_context, options[i]),
                              (value.has_value() && i == static_cast<size_t>(index)));
    }

    if (use_dropdown)
    {
      OpenDropdownDialog(title, std::move(cd_options),
                         [game_settings, section, key, default_value, option_values,
                          changed_callback](s32 index, const std::string& title) {
                           if (index < 0)
                             return;

                           const auto lock = Core::GetSettingsLock();
                           SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                           if (game_settings)
                           {
                             if (index == 0)
                               bsi->DeleteValue(section, key);
                             else
                               bsi->SetStringValue(section, key, option_values[index - 1]);

                             if (changed_callback)
                               changed_callback(Core::GetStringSettingValue(section, key, default_value));
                           }
                           else
                           {
                             bsi->SetStringValue(section, key, option_values[index]);

                             if (changed_callback)
                               changed_callback(option_values[index]);
                           }

                           SetSettingsChanged(bsi);
                         });
    }
    else
    {
      OpenChoiceDialog(title, false, std::move(cd_options),
                       [game_settings, section, key, default_value, option_values,
                        changed_callback](s32 index, const std::string& title, bool checked) {
                         if (index < 0)
                           return;

                         const auto lock = Core::GetSettingsLock();
                         SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                         if (game_settings)
                         {
                           if (index == 0)
                             bsi->DeleteValue(section, key);
                           else
                             bsi->SetStringValue(section, key, option_values[index - 1]);

                           if (changed_callback)
                             changed_callback(Core::GetStringSettingValue(section, key, default_value));
                         }
                         else
                         {
                           bsi->SetStringValue(section, key, option_values[index]);

                           if (changed_callback)
                             changed_callback(option_values[index]);
                         }

                         SetSettingsChanged(bsi);
                       });
    }
  }
}

template<typename DataType, typename SizeType>
void FullscreenUI::DrawEnumSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                   const char* section, const char* key, DataType default_value,
                                   std::optional<DataType> (*from_string_function)(std::string_view str),
                                   const char* (*to_string_function)(DataType value),
                                   const char* (*to_display_string_function)(DataType value), SizeType option_count,
                                   bool enabled /* = true */, bool use_dropdown /* = true */,
                                   void (*changed_callback)() /* = nullptr*/)
{
  const bool game_settings = IsEditingGameSettings(bsi);

  std::optional<DataType> typed_value;
  if (std::string_view value; bsi->FindStringValue(section, key, &value))
    typed_value = from_string_function(value);
  if (!typed_value.has_value() && !game_settings)
    typed_value = default_value;

  if (MenuActionButton(title, summary,
                       typed_value.has_value() ? to_display_string_function(typed_value.value()) :
                                                 FSUI_CSTR("Use Global Setting"),
                       use_dropdown, enabled))
  {
    DropdownDialogOptions cd_options;
    cd_options.reserve(static_cast<u32>(option_count) + 1);
    if (game_settings)
      cd_options.emplace_back(FSUI_STR("Use Global Setting"), !typed_value.has_value());
    for (u32 i = 0; i < static_cast<u32>(option_count); i++)
      cd_options.emplace_back(to_display_string_function(static_cast<DataType>(i)),
                              (typed_value.has_value() && i == static_cast<u32>(typed_value.value())));

    static constexpr auto apply_option = [](const TinyString& section, const TinyString& key,
                                            const char* (*to_string_function)(DataType value), bool game_settings,
                                            s32 index) {
      if (index < 0)
        return;

      const auto lock = Core::GetSettingsLock();
      SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
      if (game_settings)
      {
        if (index == 0)
          bsi->DeleteValue(section, key);
        else
          bsi->SetStringValue(section, key, to_string_function(static_cast<DataType>(index - 1)));
      }
      else
      {
        bsi->SetStringValue(section, key, to_string_function(static_cast<DataType>(index)));
      }

      SetSettingsChanged(bsi);
    };

    if (use_dropdown)
    {
      OpenDropdownDialog(title, std::move(cd_options),
                         [section = TinyString(section), key = TinyString(key), to_string_function, changed_callback,
                          game_settings](s32 index, const std::string& title) {
                           apply_option(section, key, to_string_function, game_settings, index);
                           if (changed_callback)
                             changed_callback();
                         });
    }
    else
    {
      OpenChoiceDialog(title, false, std::move(cd_options),
                       [section = TinyString(section), key = TinyString(key), to_string_function, changed_callback,
                        game_settings](s32 index, const std::string& title, bool checked) {
                         apply_option(section, key, to_string_function, game_settings, index);
                         if (changed_callback)
                           changed_callback();
                       });
    }
  }
}

void FullscreenUI::DrawFolderSetting(SettingsInterface* bsi, std::string_view title, const char* section,
                                     const char* key, const std::string& runtime_var)
{
  if (MenuButton(title, runtime_var))
  {
    OpenDirectorySelector(title, runtime_var, EmuFolders::GetDefaultPath(&runtime_var),
                          [game_settings = IsEditingGameSettings(bsi), section = TinyString(section),
                           key = TinyString(key)](const std::string& dir) {
                            if (dir.empty())
                              return;

                            const auto lock = Core::GetSettingsLock();
                            SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                            std::string relative_path(Path::MakeRelative(dir, EmuFolders::DataRoot));
                            bsi->SetStringValue(section.c_str(), key.c_str(), relative_path.c_str());
                            SetSettingsChanged(bsi);

                            Host::RunOnCoreThread(&System::UpdateFolderPaths);
                            if (key == "Covers")
                              RemoveCoverCacheEntry({});
                          });
  }
}

void FullscreenUI::StartAutomaticBindingForPort(u32 port)
{
  Host::RunOnCoreThread([port]() {
    InputManager::DeviceList devices = InputManager::EnumerateDevices();
    VideoThread::RunOnThread([port, devices = std::move(devices)]() mutable {
      if (devices.empty())
      {
        ShowToast(OSDMessageType::Info, {}, FSUI_STR("Automatic mapping failed, no devices are available."));
        return;
      }

      std::vector<std::string> names;
      ChoiceDialogOptions options;
      options.reserve(devices.size());
      names.reserve(devices.size());
      for (auto& [key, name, display_name] : devices)
      {
        names.push_back(std::move(name));
        options.emplace_back(std::move(display_name), false);
      }
      OpenChoiceDialog(FSUI_STR("Select Device"), false, std::move(options),
                       [port, names = std::move(names)](s32 index, const std::string& title, bool checked) {
                         if (index < 0)
                           return;

                         Error error;
                         GenericInputBindingMapping mapping;
                         if (!InputManager::GetGenericBindingMapping(names[index], &mapping, &error))
                         {
                           FullscreenUI::OpenInfoMessageDialog(
                             ICON_EMOJI_NO_ENTRY_SIGN, FSUI_VSTR("Automatic Mapping Failed"), error.TakeDescription());
                           return;
                         }

                         bool result;
                         {
                           const auto lock = Core::GetSettingsLock();
                           SettingsInterface* bsi = GetEditingSettingsInterface();
                           result = InputManager::MapController(*bsi, port, mapping, true);
                           SetSettingsChanged(bsi);
                         }
                         if (result)
                         {
                           ShowToast(OSDMessageType::Quick, {},
                                     fmt::format(FSUI_FSTR("Automatic mapping completed for {}."), names[index]));
                         }
                         else
                         {
                           FullscreenUI::OpenInfoMessageDialog(
                             ICON_EMOJI_NO_ENTRY_SIGN, FSUI_VSTR("Automatic Mapping Failed"), error.TakeDescription());
                         }
                       });
    });
  });
}

void FullscreenUI::StartClearBindingsForPort(u32 port)
{
  OpenConfirmMessageDialog(
    ICON_EMOJI_WARNING, FSUI_STR("Clear Mappings"),
    FSUI_STR("Are you sure you want to clear all mappings for this controller?\n\nYou cannot undo this action."),
    [port](bool result) {
      if (!result)
        return;

      const auto lock = Core::GetSettingsLock();
      SettingsInterface* bsi = GetEditingSettingsInterface();
      InputManager::ClearPortBindings(*bsi, port);
      ShowToast(OSDMessageType::Quick, {}, FSUI_STR("Controller mapping cleared."));
    });
}

void FullscreenUI::PopulateHotkeyList()
{
  if (!s_settings_locals.hotkey_list_cache.empty())
    return;

  // sort hotkeys by category so we don't duplicate the groups
  const auto hotkeys = Core::GetHotkeyList();
  s_settings_locals.hotkey_list_cache.reserve(hotkeys.size());

  // this mess is needed to preserve the category order
  for (const HotkeyInfo& hk : hotkeys)
  {
    size_t j;
    for (j = 0; j < s_settings_locals.hotkey_list_cache.size(); j++)
    {
      if (std::strcmp(hk.category, s_settings_locals.hotkey_list_cache[j]->category) == 0)
        break;
    }
    if (j != s_settings_locals.hotkey_list_cache.size())
    {
      // already done
      continue;
    }

    // add all hotkeys with this category
    for (const HotkeyInfo& other_hk : hotkeys)
    {
      if (std::strcmp(hk.category, other_hk.category) != 0)
        continue;

      s_settings_locals.hotkey_list_cache.push_back(&other_hk);
    }
  }
}

void FullscreenUI::ClearSettingsState()
{
  s_settings_locals.game_list_directories_cache = {};
  s_settings_locals.game_settings_entry.reset();
  s_settings_locals.game_settings_interface.reset();
  s_settings_locals.game_settings_changed = false;
  s_settings_locals.game_patch_list = {};
  s_settings_locals.enabled_game_patch_cache = {};
  s_settings_locals.game_cheats_list = {};
  s_settings_locals.enabled_game_cheat_cache = {};
  s_settings_locals.game_cheat_groups = {};
  s_settings_locals.postprocessing_stages = {};
  s_settings_locals.fullscreen_mode_list_cache = {};
  s_settings_locals.graphics_adapter_list_cache = {};
  s_settings_locals.hotkey_list_cache = {};
  s_settings_locals.image_track_list = {};
  s_settings_locals.image_track_summary = {};
}

void FullscreenUI::SwitchToSettings(SettingsPage page /* = SettingsPage::Interface */)
{
  s_settings_locals.game_settings_entry.reset();
  s_settings_locals.game_settings_interface.reset();
  s_settings_locals.settings_changed = false;
  s_settings_locals.game_patch_list = {};
  s_settings_locals.enabled_game_patch_cache = {};
  s_settings_locals.game_cheats_list = {};
  s_settings_locals.enabled_game_cheat_cache = {};
  s_settings_locals.game_cheat_groups = {};
  s_settings_locals.image_track_list = {};
  s_settings_locals.image_track_summary = {};
  s_settings_locals.selected_controller_port = -1;

  PopulateHotkeyList();

  const auto lock = Core::GetSettingsLock();
  const SettingsInterface* const sif = GetEditingSettingsInterface();
  PopulateGameListDirectoryCache(*Core::GetBaseSettingsLayer());
  PopulatePostProcessingChain(*sif, PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME);

  // Rewind slot size depends on the running system, so has to be queried on the core thread.
  Host::RunOnCoreThread([]() {
    VideoThread::RunOnThread([size = System::GetRewindSlotSize()]() { s_settings_locals.rewind_slot_size = size; });
  });

  SwitchToMainWindow(MainWindowType::Settings);
  s_settings_locals.settings_page = page;
}

bool FullscreenUI::SwitchToGameSettings(SettingsPage page)
{
  return SwitchToGameSettingsForPath(VideoThread::GetGamePath(), page);
}

bool FullscreenUI::SwitchToGameSettingsForPath(const std::string& path, SettingsPage page)
{
  auto lock = GameList::GetLock();
  const GameList::Entry* entry = !path.empty() ? GameList::GetEntryForPath(path) : nullptr;

  // playlists will always contain the first disc's serial, so use the current game instead
  if (!entry || entry->serial.empty() || (entry->type == GameList::EntryType::Playlist && VideoThread::HasGPUBackend()))
  {
    Host::RunOnCoreThread([page]() {
      Error error;
      GameList::Entry dynamic_entry;
      if (System::PopulateGameListEntryFromCurrentGame(&dynamic_entry, &error))
      {
        VideoThread::RunOnThread([dynamic_entry = std::move(dynamic_entry), page]() {
          if (IsInitialized())
            SwitchToGameSettings(&dynamic_entry, page);
        });
      }
      else
      {
        VideoThread::RunOnThread([error_str = error.TakeDescription()]() mutable {
          ShowToast(OSDMessageType::Info, {}, std::move(error_str));
          ClosePauseMenuImmediately();
        });
      }
    });

    return false;
  }

  SwitchToGameSettings(entry, page);
  return true;
}

void FullscreenUI::SwitchToGameSettings(const GameList::Entry* entry, SettingsPage page)
{
  s_settings_locals.game_settings_entry = std::make_unique<GameList::Entry>(*entry);
  s_settings_locals.game_settings_interface = System::GetGameSettingsInterface(
    s_settings_locals.game_settings_entry->dbentry, s_settings_locals.game_settings_entry->serial, false);
  PopulateImageTrackList();
  PopulatePatchesAndCheatsList();
  s_settings_locals.compatibility_patches_expanded = false;
  s_settings_locals.expanded_patch_groups.clear();
  PopulatePostProcessingChain(*s_settings_locals.game_settings_interface,
                              PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME);
  // Rewind slot size depends on the running system, so has to be queried on the core thread.
  Host::RunOnCoreThread([]() {
    VideoThread::RunOnThread([size = System::GetRewindSlotSize()]() { s_settings_locals.rewind_slot_size = size; });
  });
  s_settings_locals.settings_page = page;
  s_settings_locals.selected_controller_port = -1;
  SwitchToMainWindow(MainWindowType::Settings);
}

void FullscreenUI::PopulateGraphicsAdapterList()
{
  Error error;
  std::optional<GPUDevice::AdapterInfoList> adapter_list = GPUDevice::GetAdapterListForAPI(
    Settings::GetRenderAPIForRenderer(s_settings_locals.graphics_adapter_list_cache_renderer),
    g_gpu_device->HasMainSwapChain() ? g_gpu_device->GetMainSwapChain()->GetWindowInfo().type :
                                       WindowInfoType::Surfaceless,
    &error);
  if (adapter_list.has_value())
  {
    s_settings_locals.graphics_adapter_list_cache = std::move(adapter_list.value());
  }
  else
  {
    ERROR_LOG("Failed to enumerate graphics adapters: {}", error.GetDescription());
    s_settings_locals.graphics_adapter_list_cache = {};
  }
}

void FullscreenUI::PopulateGameListDirectoryCache(const SettingsInterface& si)
{
  s_settings_locals.game_list_directories_cache.clear();
  for (std::string& dir : si.GetStringList(GameList::CONFIG_SECTION_NAME, "Paths"))
    s_settings_locals.game_list_directories_cache.emplace_back(std::move(dir), false);
  for (std::string& dir : si.GetStringList(GameList::CONFIG_SECTION_NAME, "RecursivePaths"))
    s_settings_locals.game_list_directories_cache.emplace_back(std::move(dir), true);
}

void FullscreenUI::PopulatePatchesAndCheatsList()
{
  s_settings_locals.game_patch_list = Cheats::GetCodeInfoList(
    s_settings_locals.game_settings_entry->serial, s_settings_locals.game_settings_entry->hash, false, true, true);
  s_settings_locals.game_cheats_list = Cheats::GetCodeInfoList(
    s_settings_locals.game_settings_entry->serial, s_settings_locals.game_settings_entry->hash, true,
    s_settings_locals.game_settings_interface->GetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "LoadCheatsFromDatabase",
                                                            true),
    s_settings_locals.game_settings_interface->GetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "SortList", false));
  s_settings_locals.game_cheat_groups = Cheats::GetCodeListUniquePrefixes(s_settings_locals.game_cheats_list, true);
  s_settings_locals.enabled_game_patch_cache = s_settings_locals.game_settings_interface->GetStringList(
    Cheats::PATCHES_CONFIG_SECTION, Cheats::PATCH_ENABLE_CONFIG_KEY);
  s_settings_locals.enabled_game_cheat_cache = s_settings_locals.game_settings_interface->GetStringList(
    Cheats::CHEATS_CONFIG_SECTION, Cheats::PATCH_ENABLE_CONFIG_KEY);
}

void FullscreenUI::BeginResetSettings()
{
  OpenConfirmMessageDialog(ICON_EMOJI_WARNING, FSUI_STR("Restore Defaults"),
                           FSUI_STR("Are you sure you want to restore the default settings? Any preferences will be "
                                    "lost.\n\nYou cannot undo this action."),
                           [](bool result) {
                             if (!result)
                               return;

                             Core::SetDefaultSettings(true, true, false, true);
                             ShowToast(OSDMessageType::Quick, {}, FSUI_STR("Settings reset to default."));
                           });
}

void FullscreenUI::DoCopyGameSettings()
{
  if (!s_settings_locals.game_settings_interface)
    return;

  OpenCustomDialog(
    FSUI_ICONSTR(ICON_FA_COPY, "Copy Global Settings"), LAYOUT_SMALL_POPUP_PADDING, LAYOUT_SMALL_POPUP_PADDING,
    ImVec2(750.0f, 0.0f), ImVec2(), [copy_post_processing = false, copy_media_capture = false]() mutable {
      ImGui::PushFont(nullptr, LayoutScale(52.0f), 0.0f);
      ImGui::TextUnformatted(ICON_EMOJI_WARNING);
      ImGui::PopFont();
      ImGui::SameLine();
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + LayoutScale(10.0f));
      ImGui::TextWrapped("%s", FSUI_CSTR("The configuration for this game will be replaced by the current global "
                                         "settings.\n\nAny current setting values will be overwritten."));

      ImGui::Dummy(LayoutScale(0.0f, 10.0f));

      BeginMenuButtons();
      ResetFocusHere();
      ToggleButton(FSUI_ICONVSTR(ICON_FA_WAND_MAGIC_SPARKLES, "Copy Post-Processing Settings"),
                   FSUI_VSTR("Includes the post-processing shaders and border overlay."), &copy_post_processing);
      ToggleButton(FSUI_ICONVSTR(ICON_FA_VIDEO, "Copy Media Capture Settings"),
                   FSUI_VSTR("Includes the video and audio capture options."), &copy_media_capture);
      EndMenuButtons();

      ImGui::Dummy(LayoutScale(0.0f, 10.0f));

      BeginHorizontalMenuButtons(2, 200.0f);
      const bool copy = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_COPY, "Copy"));
      const bool cancel = HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Cancel"));
      EndHorizontalMenuButtons();

      SetStandardSelectionFooterText(false);

      if (copy || cancel)
        CloseCurrentDialog();
      if (!copy)
        return;

      const auto lock = Core::GetSettingsLock();
      if (!s_settings_locals.game_settings_interface)
        return;

      Core::CopyGlobalSettings(*s_settings_locals.game_settings_interface, *GetEditingSettingsInterface(false),
                               copy_post_processing, copy_media_capture);
      SetSettingsChanged(s_settings_locals.game_settings_interface.get());
      if (copy_post_processing)
      {
        PopulatePostProcessingChain(*s_settings_locals.game_settings_interface,
                                    PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME);
        SetPostProcessingSettingsChanged(s_settings_locals.game_settings_interface.get());
      }

      ShowToast(OSDMessageType::Info, {},
                fmt::format(FSUI_FSTR("Game settings initialized with global settings for '{}'."),
                            Path::GetFileTitle(s_settings_locals.game_settings_interface->GetPath())));
    });
}

void FullscreenUI::DoClearGameSettings()
{
  if (!s_settings_locals.game_settings_interface)
    return;

  s_settings_locals.game_settings_interface->Clear();
  if (!s_settings_locals.game_settings_interface->GetPath().empty())
    FileSystem::DeleteFile(s_settings_locals.game_settings_interface->GetPath().c_str());

  SetSettingsChanged(s_settings_locals.game_settings_interface.get());

  ShowToast(OSDMessageType::Info, {},
            fmt::format(FSUI_FSTR("Game settings have been cleared for '{}'."),
                        Path::GetFileTitle(s_settings_locals.game_settings_interface->GetPath())));
}

FullscreenUI::SettingsPage FullscreenUI::GetCurrentSettingsPage()
{
  return s_settings_locals.settings_page;
}

void FullscreenUI::DrawSettingsWindow()
{
  ImGuiIO& io = ImGui::GetIO();
  const ImVec2 heading_size = ImVec2(
    io.DisplaySize.x, UIStyle.LargeFontSize + (LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING) * 2.0f) + LayoutScale(2.0f));

  const float bg_alpha = GetBackgroundAlpha();
  const bool blur_background = CanBlurBackground() && s_settings_locals.settings_page != SettingsPage::PostProcessing;

  // light themes draw directly over the menu background, rather than washing it out
  const u32 page_background = (UIStyle.IsDarkTheme || VideoThread::HasGPUBackend()) ?
                                ModAlpha(UIStyle.BackgroundColor, bg_alpha) :
                                GetTransparentBackgroundColor();

  static constexpr const SettingsPage global_pages[] = {
    SettingsPage::Interface, SettingsPage::GameList,     SettingsPage::BIOS,       SettingsPage::Console,
    SettingsPage::Emulation, SettingsPage::MemoryCards,  SettingsPage::Graphics,   SettingsPage::PostProcessing,
    SettingsPage::Audio,     SettingsPage::Achievements, SettingsPage::Controller, SettingsPage::Advanced};
  static constexpr const SettingsPage per_game_pages[] = {
    SettingsPage::Summary, SettingsPage::Console,     SettingsPage::Emulation,    SettingsPage::Patches,
    SettingsPage::Cheats,  SettingsPage::MemoryCards, SettingsPage::Graphics,     SettingsPage::PostProcessing,
    SettingsPage::Audio,   SettingsPage::Controller,  SettingsPage::Achievements, SettingsPage::Advanced};
  static constexpr std::array<std::pair<const char*, const char*>, static_cast<u32>(SettingsPage::Count)> titles = {
    {{FSUI_NSTR("Summary"), ICON_FA_FILE},
     {FSUI_NSTR("Interface Settings"), ICON_FA_TV},
     {FSUI_NSTR("Game List Settings"), ICON_FA_LIST_UL},
     {FSUI_NSTR("Console Settings"), ICON_PF_CONSOLE},
     {FSUI_NSTR("Emulation Settings"), ICON_FA_GEAR},
     {FSUI_NSTR("BIOS Settings"), ICON_PF_MICROCHIP},
     {FSUI_NSTR("Controller Settings"), ICON_PF_GAMEPAD_ALT},
     {FSUI_NSTR("Memory Card Settings"), ICON_PF_MEMORY_CARD},
     {FSUI_NSTR("Graphics Settings"), ICON_PF_PICTURE},
     {FSUI_NSTR("Post-Processing Settings"), ICON_FA_WAND_MAGIC_SPARKLES},
     {FSUI_NSTR("Audio Settings"), ICON_PF_SOUND},
     {FSUI_NSTR("Achievements Settings"), ICON_FA_TROPHY},
     {FSUI_NSTR("Advanced Settings"), ICON_FA_TRIANGLE_EXCLAMATION},
     {FSUI_NSTR("Patches"), ICON_PF_SPARKLING},
     {FSUI_NSTR("Cheats"), ICON_PF_CHEATS}}};

  const bool game_settings = IsEditingGameSettings(GetEditingSettingsInterface());
  const u32 count =
    (game_settings ? static_cast<u32>(std::size(per_game_pages)) : static_cast<u32>(std::size(global_pages))) -
    BoolToUInt32(!ShouldShowAdvancedSettings());
  const SettingsPage* pages = game_settings ? per_game_pages : global_pages;
  u32 index = 0;
  for (u32 i = 0; i < count; i++)
  {
    if (pages[i] == s_settings_locals.settings_page)
    {
      index = i;
      break;
    }
  }

  if (BeginFullscreenWindow(ImVec2(0.0f, 0.0f), heading_size, "settings_category",
                            ModAlpha(UIStyle.PrimaryColor, bg_alpha), 0.0f, ImVec2(), 0, blur_background))
  {
    BeginNavBar();

    if (NavButton(ICON_PF_NAVIGATION_BACK, true, true))
      ReturnToPreviousWindow(TransitionEffect::ZoomOut);

    NavTitle(
      s_settings_locals.game_settings_entry ?
        s_settings_locals.game_settings_entry->GetDisplayTitle(Core::GetBaseBoolSettingValue(
          GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES)) :
        Host::TranslateToStringView(FSUI_TR_CONTEXT, titles[static_cast<u32>(pages[index])].first));

    RightAlignNavButtons(count);

    for (u32 i = 0; i < count; i++)
    {
      if (NavButton(titles[static_cast<u32>(pages[i])].second, i == index, true, true))
      {
        BeginTransition([page = pages[i]]() {
          s_settings_locals.settings_page = page;
          QueueResetFocus(FocusResetType::Other);
        });
      }
    }

    EndNavBar();
  }

  EndFullscreenWindow();

  const bool is_split_window = (s_settings_locals.settings_page == SettingsPage::Controller);
  bool window_visible;
  if (!is_split_window)
  {
    // we have to do this here, because otherwise it uses target, and jumps a frame later.
    // don't do it for popups opening/closing, otherwise we lose our position
    if (IsFocusResetFromWindowChange())
      ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));

    window_visible = BeginFullscreenWindow(
      ImVec2(0.0f, heading_size.y),
      ImVec2(io.DisplaySize.x, io.DisplaySize.y - heading_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT)),
      TinyString::from_format("settings_page_{}", static_cast<u32>(s_settings_locals.settings_page)).c_str(),
      page_background, 0.0f, ImVec2(LAYOUT_MENU_WINDOW_X_PADDING, 0.0f), 0, blur_background);

    if (ImGui::IsWindowFocused() && WantsToCloseMenu())
      ReturnToPreviousWindow(TransitionEffect::ZoomOut);
  }
  else
  {
    // split windows should have Y padding as well
    window_visible = BeginFullscreenWindow(
      ImVec2(0.0f, heading_size.y),
      ImVec2(io.DisplaySize.x, io.DisplaySize.y - heading_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT)),
      TinyString::from_format("settings_page_{}", static_cast<u32>(s_settings_locals.settings_page)).c_str(),
      page_background, 0.0f, ImVec2(), 0, true);

    if (SplitWindowIsNavWindow() && WantsToCloseMenu())
      ReturnToPreviousWindow(TransitionEffect::ZoomOut);
  }

  if (window_visible)
  {
    auto lock = Core::GetSettingsLock();

    switch (s_settings_locals.settings_page)
    {
      case SettingsPage::Summary:
        DrawSummarySettingsPage();
        break;

      case SettingsPage::Interface:
        DrawInterfaceSettingsPage();
        break;

      case SettingsPage::GameList:
        DrawGameListSettingsPage();
        break;

      case SettingsPage::BIOS:
        DrawBIOSSettingsPage();
        break;

      case SettingsPage::Emulation:
        DrawEmulationSettingsPage();
        break;

      case SettingsPage::Console:
        DrawConsoleSettingsPage();
        break;

      case SettingsPage::Graphics:
        DrawGraphicsSettingsPage();
        break;

      case SettingsPage::PostProcessing:
        DrawPostProcessingSettingsPage();
        break;

      case SettingsPage::Audio:
        DrawAudioSettingsPage();
        break;

      case SettingsPage::MemoryCards:
        DrawMemoryCardSettingsPage();
        break;

      case SettingsPage::Controller:
        DrawControllerSettingsPage();
        break;

      case SettingsPage::Achievements:
        DrawAchievementsSettingsPage(lock);
        break;

      case SettingsPage::Advanced:
        DrawAdvancedSettingsPage();
        break;

      case SettingsPage::Patches:
        DrawPatchesOrCheatsSettingsPage(false);
        break;

      case SettingsPage::Cheats:
        DrawPatchesOrCheatsSettingsPage(true);
        break;

      default:
        break;
    }
  }

  EndFullscreenWindow();

  if (!ImGui::IsPopupOpen(0u, ImGuiPopupFlags_AnyPopup) && !WasSplitWindowChanged())
  {
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) ||
        ImGui::IsKeyPressed(ImGuiKey_NavGamepadTweakSlow, true) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true))
    {
      EnqueueSoundEffect(SFX_NAV_MOVE);
      BeginTransition(TransitionEffect::SlideLeft, SHORT_TRANSITION_TIME,
                      [page = pages[(index == 0) ? (count - 1) : (index - 1)]]() {
                        s_settings_locals.settings_page = page;
                        QueueResetFocus(FocusResetType::Other);
                      });
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) ||
             ImGui::IsKeyPressed(ImGuiKey_NavGamepadTweakFast, true) || ImGui::IsKeyPressed(ImGuiKey_RightArrow, true))
    {
      EnqueueSoundEffect(SFX_NAV_MOVE);
      BeginTransition(TransitionEffect::SlideRight, SHORT_TRANSITION_TIME, [page = pages[(index + 1) % count]]() {
        s_settings_locals.settings_page = page;
        QueueResetFocus(FocusResetType::Other);
      });
    }
  }

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{
      std::make_pair(ICON_PF_LEFT_TRIGGER_LT ICON_PF_RIGHT_TRIGGER_RT, FSUI_VSTR("Scroll Page")),
      std::make_pair(ICON_PF_XBOX_DPAD_LEFT_RIGHT, FSUI_VSTR("Change Page")),
      std::make_pair(ICON_PF_XBOX_DPAD_UP_DOWN, FSUI_VSTR("Navigate")),
      is_split_window ? std::make_pair(ICON_PF_BUTTON_X, FSUI_VSTR("Clear Binding")) :
                        std::pair<const char*, std::string_view>(),
      std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")), std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Back"))});
  }
  else
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_PAGE_UP ICON_PF_PAGE_DOWN, FSUI_VSTR("Scroll Page")),
                 std::make_pair(ICON_PF_ARROW_LEFT ICON_PF_ARROW_RIGHT, FSUI_VSTR("Change Page")),
                 std::make_pair(ICON_PF_ARROW_UP ICON_PF_ARROW_DOWN, FSUI_VSTR("Navigate")),
                 is_split_window ? std::make_pair(ICON_PF_MOUSE_BUTTON_2, FSUI_VSTR("Clear Binding")) :
                                   std::pair<const char*, std::string_view>(),
                 std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")), std::make_pair(ICON_PF_ESC, FSUI_VSTR("Back"))});
  }

  if (s_settings_locals.settings_changed)
  {
    s_settings_locals.settings_changed = false;
    Host::CommitBaseSettingChanges();
    Host::RunOnCoreThread([reload_post_processing = std::exchange(s_settings_locals.postprocessing_changed, false)]() {
      System::ApplySettings(false);
      if (reload_post_processing && System::IsValid())
        VideoPresenter::ReloadPostProcessingSettings(true, true, false);
    });
  }
  if (s_settings_locals.game_settings_changed)
  {
    s_settings_locals.game_settings_changed = false;
    if (s_settings_locals.game_settings_interface)
    {
      Error error;

      if (s_settings_locals.game_settings_interface->IsEmpty())
      {
        // prevent empty ini from being saved if it was modified and transitioned back to empty
        s_settings_locals.game_settings_interface->SetDirty(false);

        if (FileSystem::FileExists(s_settings_locals.game_settings_interface->GetPath().c_str()))
        {
          INFO_LOG("Removing empty game settings {}", s_settings_locals.game_settings_interface->GetPath());
          if (!FileSystem::DeleteFile(s_settings_locals.game_settings_interface->GetPath().c_str(), &error))
          {
            OpenInfoMessageDialog(ICON_EMOJI_WARNING, FSUI_STR("Error"),
                                  fmt::format(FSUI_FSTR("An error occurred while deleting empty game settings:\n{}"),
                                              error.GetDescription()));
          }
        }
      }
      else
      {
        s_settings_locals.game_settings_interface->RemoveEmptySections();

        if (!s_settings_locals.game_settings_interface->Save(&error))
        {
          OpenInfoMessageDialog(
            ICON_EMOJI_WARNING, FSUI_STR("Error"),
            fmt::format(FSUI_FSTR("An error occurred while saving game settings:\n{}"), error.GetDescription()));
        }
      }

      System::ReloadSettingsForPath(s_settings_locals.game_settings_interface->GetPath(),
                                    std::exchange(s_settings_locals.postprocessing_changed, false));
    }
  }
}

void FullscreenUI::DrawSummarySettingsPage()
{
  BeginMenuButtons();
  ResetFocusHere();

  if (!s_settings_locals.game_settings_entry || s_settings_locals.game_settings_entry->is_runtime_populated)
  {
    MenuButton(FSUI_ICONVSTR(ICON_EMOJI_WARNING,
                             "This game was not scanned by DuckStation. Some functionality is not available."),
               {}, false);
  }

  MenuHeading(FSUI_VSTR("Details"));

  if (s_settings_locals.game_settings_entry)
  {
    const float title_width = LayoutScale(200.0f);
    const bool allow_customization = !s_settings_locals.game_settings_entry->is_runtime_populated;
    const bool show_localized_titles = Core::GetBaseSettingsLayer()->GetBoolValue(
      GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES);
    const std::string_view title = s_settings_locals.game_settings_entry->GetDisplayTitle(show_localized_titles);
    if (MenuButtonWithInlineValue(s_settings_locals.game_settings_entry->has_custom_title ?
                                    FSUI_ICONVSTR(ICON_FA_WINDOW_MAXIMIZE, "Title (*)") :
                                    FSUI_ICONVSTR(ICON_FA_WINDOW_MAXIMIZE, "Title"),
                                  title, {}, true, title_width))
    {
      if (allow_customization)
      {
        OpenGameTitleActions(s_settings_locals.game_settings_entry->path, title,
                             s_settings_locals.game_settings_entry->has_custom_title, false);
      }
      else
      {
        CopyTextToClipboard(FSUI_STR("Game title copied to clipboard."), title);
      }
    }

    if (s_settings_locals.game_settings_entry->disc_set_member)
    {
      const std::string_view disc_set_name = s_settings_locals.game_settings_entry->GetDiscSetEntry()->GetSaveTitle();
      std::string disc_set_title;
      bool has_custom_disc_set_title = false;
      {
        const auto lock = GameList::GetLock();
        const GameList::Entry* const disc_set_entry = GameList::GetEntryForPath(disc_set_name);
        if (disc_set_entry)
        {
          disc_set_title = disc_set_entry->GetDisplayTitle(show_localized_titles);
          has_custom_disc_set_title = disc_set_entry->has_custom_title;
        }
      }

      if (!disc_set_title.empty() &&
          MenuButtonWithInlineValue(has_custom_disc_set_title ?
                                      FSUI_ICONVSTR(ICON_FA_LAYER_GROUP, "Disc Set Title (*)") :
                                      FSUI_ICONVSTR(ICON_FA_LAYER_GROUP, "Disc Set Title"),
                                    disc_set_title, {}, true, title_width))
      {
        if (allow_customization)
          OpenGameTitleActions(disc_set_name, disc_set_title, has_custom_disc_set_title, true);
        else
          CopyTextToClipboard(FSUI_STR("Disc set title copied to clipboard."), disc_set_title);
      }
    }

    if (MenuButtonWithInlineValue(s_settings_locals.game_settings_entry->has_custom_serial ?
                                    FSUI_ICONVSTR(ICON_FA_PAGER, "Serial (*)") :
                                    FSUI_ICONVSTR(ICON_FA_PAGER, "Serial"),
                                  s_settings_locals.game_settings_entry->serial, {}, true, title_width))
    {
      if (allow_customization)
      {
        OpenGameSerialActions(s_settings_locals.game_settings_entry->path,
                              s_settings_locals.game_settings_entry->serial,
                              s_settings_locals.game_settings_entry->has_custom_serial);
      }
      else
      {
        CopyTextToClipboard(FSUI_STR("Game serial copied to clipboard."),
                            s_settings_locals.game_settings_entry->serial);
      }
    }

    if (MenuButtonWithInlineValue(FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Type"),
                                  GameList::GetEntryTypeDisplayName(s_settings_locals.game_settings_entry->type), {},
                                  true, title_width))
    {
      CopyTextToClipboard(FSUI_STR("Game type copied to clipboard."),
                          GameList::GetEntryTypeDisplayName(s_settings_locals.game_settings_entry->type));
    }
    if (MenuButtonWithInlineValue(FSUI_ICONVSTR(ICON_FA_GLOBE, "Region"),
                                  Settings::GetDiscRegionDisplayName(s_settings_locals.game_settings_entry->region), {},
                                  true, title_width))
    {
      CopyTextToClipboard(FSUI_STR("Game region copied to clipboard."),
                          Settings::GetDiscRegionDisplayName(s_settings_locals.game_settings_entry->region));
    }
    if (MenuButtonWithInlineValue(FSUI_ICONVSTR(ICON_FA_STAR, "Compatibility"),
                                  GameDatabase::GetCompatibilityRatingDisplayName(
                                    s_settings_locals.game_settings_entry->dbentry ?
                                      s_settings_locals.game_settings_entry->dbentry->compatibility :
                                      GameDatabase::CompatibilityRating::Unknown),
                                  {}, true, title_width))
    {
      CopyTextToClipboard(FSUI_STR("Game compatibility rating copied to clipboard."),
                          GameDatabase::GetCompatibilityRatingDisplayName(
                            s_settings_locals.game_settings_entry->dbentry ?
                              s_settings_locals.game_settings_entry->dbentry->compatibility :
                              GameDatabase::CompatibilityRating::Unknown));
    }
    if (MenuButtonWithInlineValue(FSUI_ICONVSTR(ICON_FA_FILE, "Path"), s_settings_locals.game_settings_entry->path, {},
                                  true, title_width))
    {
      CopyTextToClipboard(FSUI_STR("Game path copied to clipboard."), s_settings_locals.game_settings_entry->path);
    }
  }

  if (!s_settings_locals.image_track_list.empty())
    DrawSummarySettingsTrackList();

  MenuHeading(FSUI_VSTR("Options"));

  DebugAssert(s_settings_locals.game_settings_entry);
  if (s_settings_locals.game_settings_entry->dbentry && s_settings_locals.game_settings_entry->dbentry->disc_set)
  {
    // only enable for first disc
    const bool is_first_disc = (s_settings_locals.game_settings_entry->dbentry->serial ==
                                s_settings_locals.game_settings_entry->dbentry->disc_set->serials.front());
    DrawToggleSetting(
      GetEditingSettingsInterface(), FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Use Separate Disc Settings"),
      FSUI_VSTR(
        "Uses separate game settings for each disc of multi-disc games. Can only be set on the first/main disc."),
      Settings::INTERFACE_SECTION_NAME, "UseSeparateConfigForDiscSet", !is_first_disc, is_first_disc, false);
  }

  if (MenuButton(FSUI_ICONVSTR(ICON_FA_COPY, "Copy Settings"),
                 FSUI_VSTR("Copies the current global settings to this game.")))
  {
    DoCopyGameSettings();
  }
  if (MenuButton(FSUI_ICONVSTR(ICON_FA_TRASH, "Clear Settings"), FSUI_VSTR("Clears all settings set for this game.")))
  {
    DoClearGameSettings();
  }

  EndMenuButtons();
}

void FullscreenUI::OpenGameTitleActions(const std::string_view& path, const std::string_view& title,
                                        bool has_custom_title, bool is_disc_set_title)
{
  ChoiceDialogOptions options;
  options.reserve(has_custom_title ? 4 : 3);
  options.emplace_back(FSUI_ICONSTR(ICON_FA_FILE_PEN, "Change Title"), false);
  if (has_custom_title)
    options.emplace_back(FSUI_ICONSTR(ICON_FA_ARROW_ROTATE_LEFT, "Reset Title"), false);
  options.emplace_back(FSUI_ICONSTR(ICON_FA_COPY, "Copy Title"), false);
  options.emplace_back(FSUI_ICONSTR(ICON_FA_SQUARE_XMARK, "Close Menu"), false);

  OpenChoiceDialog(is_disc_set_title ? FSUI_ICONVSTR(ICON_FA_LAYER_GROUP, "Disc Set Title") :
                                       FSUI_ICONVSTR(ICON_FA_WINDOW_MAXIMIZE, "Game Title"),
                   false, std::move(options),
                   [path = std::string(path), title = std::string(title), has_custom_title,
                    is_disc_set_title](s32 index, const std::string&, bool) mutable {
                     if (index < 0)
                       return;

                     if (index == 0)
                     {
                       OpenInputStringDialog(is_disc_set_title ?
                                               FSUI_ICONSTR(ICON_FA_LAYER_GROUP, "Change Disc Set Title") :
                                               FSUI_ICONSTR(ICON_FA_WINDOW_MAXIMIZE, "Change Game Title"),
                                             is_disc_set_title ? FSUI_STR("Enter a new title for this disc set.") :
                                                                 FSUI_STR("Enter a new title for this game."),
                                             FSUI_STR("Title:"), FSUI_ICONSTR(ICON_FA_CHECK, "Save"), title,
                                             [path = std::move(path)](std::string new_title) mutable {
                                               if (!new_title.empty())
                                                 SaveCustomTitle(std::move(path), std::move(new_title));
                                             });
                     }
                     else if (has_custom_title && index == 1)
                     {
                       SaveCustomTitle(std::move(path), {});
                     }
                     else if (index == (has_custom_title ? 2 : 1))
                     {
                       CopyTextToClipboard(is_disc_set_title ? FSUI_STR("Disc set title copied to clipboard.") :
                                                               FSUI_STR("Game title copied to clipboard."),
                                           title);
                     }
                   });
}

void FullscreenUI::OpenGameSerialActions(const std::string& path, const std::string& serial, bool has_custom_serial)
{
  ChoiceDialogOptions options;
  options.reserve(has_custom_serial ? 4 : 3);
  options.emplace_back(FSUI_ICONSTR(ICON_FA_FILE_PEN, "Change Serial"), false);
  if (has_custom_serial)
    options.emplace_back(FSUI_ICONSTR(ICON_FA_ARROW_ROTATE_LEFT, "Reset Serial"), false);
  options.emplace_back(FSUI_ICONSTR(ICON_FA_COPY, "Copy Serial"), false);
  options.emplace_back(FSUI_ICONSTR(ICON_FA_SQUARE_XMARK, "Close Menu"), false);

  OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_PAGER, "Game Serial"), false, std::move(options),
                   [path, serial, has_custom_serial](s32 index, const std::string&, bool) mutable {
                     if (index < 0)
                       return;

                     if (index == 0)
                     {
                       OpenInputStringDialog(FSUI_ICONSTR(ICON_FA_PAGER, "Change Game Serial"),
                                             FSUI_STR("Enter a new serial for this game."), FSUI_STR("Serial:"),
                                             FSUI_ICONSTR(ICON_FA_CHECK, "Save"), serial,
                                             [path = std::move(path)](std::string new_serial) mutable {
                                               StringUtil::StripWhitespace(&new_serial);
                                               if (!new_serial.empty())
                                                 SaveCustomSerial(std::move(path), std::move(new_serial));
                                             });
                     }
                     else if (has_custom_serial && index == 1)
                     {
                       SaveCustomSerial(std::move(path), {});
                     }
                     else if (index == (has_custom_serial ? 2 : 1))
                     {
                       CopyTextToClipboard(FSUI_STR("Game serial copied to clipboard."), serial);
                     }
                   });
}

void FullscreenUI::SaveCustomTitle(const std::string& path, const std::string& title)
{
  if (!GameList::SaveCustomTitleForPath(path, title))
  {
    ShowToast(OSDMessageType::Error, {}, FSUI_STR("Failed to save custom title."));
    return;
  }

  if (!s_settings_locals.game_settings_entry || s_settings_locals.game_settings_entry->path != path)
    return;

  const auto lock = GameList::GetLock();
  const GameList::Entry* const entry = GameList::GetEntryForPath(path);
  if (entry)
  {
    SwitchToGameSettings(entry, SettingsPage::Summary);
    ShowToast(OSDMessageType::Info, {}, FSUI_STR("Game title updated."));
  }
}

void FullscreenUI::SaveCustomSerial(const std::string& path, const std::string& serial)
{
  if (!GameList::SaveCustomSerialForPath(path, serial))
  {
    ShowToast(OSDMessageType::Error, {}, FSUI_STR("Failed to save custom serial."));
    return;
  }

  const auto lock = GameList::GetLock();
  const GameList::Entry* const entry = GameList::GetEntryForPath(path);
  if (entry)
  {
    SwitchToGameSettings(entry, SettingsPage::Summary);
    ShowToast(OSDMessageType::Info, {}, FSUI_STR("Game serial updated."));
  }
}

void FullscreenUI::DrawSummarySettingsTrackList()
{
  DebugAssert(!s_settings_locals.image_track_list.empty());

  MenuHeading(s_settings_locals.image_track_summary);

  const ImageTrackInfo& first_track = s_settings_locals.image_track_list.front();
  if (!first_track.verified.has_value())
  {
    if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_FILE_CIRCLE_CHECK, "Verify")))
      StartImageVerification();
  }
  else
  {
    if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "Search on redump.info")))
    {
      ExitFullscreenAndOpenURL(GameDatabase::GetRedumpSearchURL(
        first_track.hash, s_settings_locals.game_settings_entry->serial, first_track.verified.value()));
    }
  }

  TinyString title, value;
  const float min_width = LayoutScale(200.0f);
  for (size_t i = 0; i < s_settings_locals.image_track_list.size(); i++)
  {
    const ImageTrackInfo& track = s_settings_locals.image_track_list[i];
    title.format("{} {} {}", track.is_audio ? ICON_FA_FILE_AUDIO : ICON_FA_COMPACT_DISC, FSUI_VSTR("Track"), i + 1);

    const bool enable = track.verified.has_value();
    if (!enable)
    {
      value = FSUI_VSTR("<not computed>");
    }
    else
    {
      CDImageHasher::HashToString(track.hash, &value);
      value.append_format(" {}", track.status_icon);
    }

    if (MenuButtonWithInlineValue(title, track.summary, value, enable, min_width))
    {
      CopyTextToClipboard({}, CDImageHasher::HashToString(track.hash));
      ShowToast(OSDMessageType::Info, {}, FSUI_STR("Track hash copied to clipboard."));
    }
  }
}

void FullscreenUI::PopulateImageTrackList()
{
#define DOT_SEP " \u2022 "

  s_settings_locals.image_track_list.clear();
  s_settings_locals.image_track_summary.clear();

  // Don't populate tracks when we're running from disc, because the core might have exclusive access.
  if (!s_settings_locals.game_settings_entry ||
      (s_settings_locals.game_settings_entry->is_runtime_populated &&
       CDImage::IsDeviceName(s_settings_locals.game_settings_entry->path.c_str())))
  {
    return;
  }

  std::unique_ptr<CDImage> image = CDImage::Open(s_settings_locals.game_settings_entry->path.c_str(), false, nullptr);
  if (!image)
    return;

  const u32 num_tracks = image->GetTrackCount();
  s_settings_locals.image_track_summary = image->GetSummary();
  s_settings_locals.image_track_list.reserve(num_tracks);

  for (u32 track = 1; track <= num_tracks; track++)
  {
    const CDImage::TrackMode mode = image->GetTrackMode(static_cast<u8>(track));
    SmallString summary;
    summary.assign(CDImage::GetTrackModeDisplayName(mode));
    summary.append(DOT_SEP);
    summary.append_format(FSUI_FSTR("Start: {}"), image->GetTrackStartMSFPosition(static_cast<u8>(track)).ToString());
    summary.append(DOT_SEP);
    summary.append_format(FSUI_FSTR("Length: {}"), image->GetTrackMSFLength(static_cast<u8>(track)).ToString());
    s_settings_locals.image_track_list.push_back(
      {std::string(summary), {}, nullptr, {}, mode == CDImage::TrackMode::Audio});
  }

#undef DOT_SEP
}

void FullscreenUI::StartImageVerification()
{
  const std::string path = s_settings_locals.game_settings_entry->path;
  const std::string serial = s_settings_locals.game_settings_entry->serial;
  auto progress = OpenModalProgressDialog(FSUI_ICONSTR(ICON_FA_COMPACT_DISC, "Verifying Image"), 800.0f);
  Host::QueueAsyncTask([path, serial, progress = progress.release()]() {
    Error error;
    GameDatabase::TrackVerificationResult verification;
    std::unique_ptr<CDImage> image = CDImage::Open(path.c_str(), false, &error);
    const bool result = image && GameDatabase::VerifyImage(image.get(), serial, &verification, progress, &error);
    const bool cancelled = (!result && progress->IsCancelled());

    Host::RunOnCoreThread([path, progress, verification = std::move(verification), result, cancelled,
                           error = std::move(error)]() mutable {
      VideoThread::RunOnThread([path = std::move(path), progress, verification = std::move(verification), result,
                                cancelled, error = std::move(error)]() mutable {
        delete progress;
        ProcessImageVerificationResults(std::move(path), std::move(verification), result, cancelled, std::move(error));
      });
    });
  });
}

void FullscreenUI::ProcessImageVerificationResults(std::string path, GameDatabase::TrackVerificationResult verification,
                                                   bool result, bool cancelled, Error error)
{
  if (!s_settings_locals.game_settings_entry || s_settings_locals.game_settings_entry->path != path)
    return;

  if (!result)
  {
    if (!cancelled)
      OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("Hash Calculation Failed"), error.TakeDescription());

    return;
  }

  if (!verification.summary.empty())
    s_settings_locals.image_track_summary = std::move(verification.summary);

  // Audio tracks are only compared when the first track matches a known dump.
  const bool audio_compared = !verification.serial.empty();
  const size_t count = std::min(s_settings_locals.image_track_list.size(), verification.track_hashes.size());
  for (size_t i = 0; i < count; i++)
  {
    ImageTrackInfo& track = s_settings_locals.image_track_list[i];
    track.hash = verification.track_hashes[i];
    track.verified = verification.track_matches[i];
    if (verification.track_matches[i])
      track.status_icon = ICON_EMOJI_CHECKMARK_BUTTON;
    else if (!audio_compared && i > 0)
      track.status_icon = ICON_FA_CIRCLE_QUESTION;
    else if (verification.track_size_matches[i] && track.is_audio)
      track.status_icon = ICON_EMOJI_WARNING;
    else
      track.status_icon = ICON_EMOJI_CROSS_MARK_BUTTON;
  }
}

void FullscreenUI::DrawInterfaceSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  BeginMenuButtons();
  ResetFocusHere();

  MenuHeading(FSUI_VSTR("Appearance"));

  {
    // Have to do this the annoying way, because it's host-derived.
    const auto language_list = Host::GetAvailableLanguageList();
    TinyString current_language = bsi->GetTinyStringValue(Settings::INTERFACE_SECTION_NAME, "Language", "");
    if (MenuActionButton(FSUI_ICONVSTR(ICON_FA_LANGUAGE, "Language"),
                         FSUI_VSTR("Chooses the language used for UI elements."),
                         Host::GetLanguageName(current_language)))
    {
      ChoiceDialogOptions options;
      for (const auto& [language, code] : language_list)
        options.emplace_back(Host::GetLanguageName(code), (current_language == code));
      OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_LANGUAGE, "Language"), false, std::move(options),
                       [language_list](s32 index, const std::string& title, bool checked) {
                         if (static_cast<u32>(index) >= language_list.size())
                           return;

                         Host::RunOnCoreThread(
                           [language = language_list[index].second]() { Host::ChangeLanguage(language); });
                       });
    }
  }

  DrawStringListSetting(bsi, FSUI_ICONVSTR(ICON_FA_PALETTE, "Theme"),
                        FSUI_VSTR("Selects the color style to be used for Big Picture UI."), Settings::UI_SECTION_NAME,
                        "FullscreenUITheme", "", FullscreenUI::GetThemeDisplayNames(), FullscreenUI::GetThemeNames(),
                        true, false,
                        [](std::string_view) { BeginTransition(LONG_TRANSITION_TIME, &FullscreenUI::UpdateTheme); });

  DrawStringListSetting(bsi, FSUI_ICONVSTR(ICON_FA_FONT, "Font"), FSUI_VSTR("Selects the font used for UI text."),
                        Settings::INTERFACE_SECTION_NAME, "ImGuiTextFont", ImGuiManager::GetDefaultTextFontName(),
                        ImGuiManager::GetTextFontDisplayNames(), ImGuiManager::GetTextFontNames(), true, false,
                        [](std::string_view) {
                          // defer it, since we can't change the fonts while rendering
                          BeginTransition(LONG_TRANSITION_TIME, []() {
                            Host::RunOnCoreThread([]() { VideoThread::RunOnThread(&ImGuiManager::UpdateTextFont); });
                          });
                        });

  if (const TinyString current_value =
        bsi->GetTinyStringValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIBackground", DEFAULT_BACKGROUND_NAME);
      MenuActionButton(FSUI_ICONVSTR(ICON_FA_IMAGE, "Menu Background"),
                       FSUI_VSTR("Shows a background image or shader when a game isn't running. Backgrounds are "
                                 "located in resources/fullscreenui/backgrounds in the data directory."),
                       (current_value == NONE_BACKGROUND_NAME) ? FSUI_VSTR("None") : current_value.view()))
  {
    ChoiceDialogOptions options = GetBackgroundOptions(current_value);
    OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_IMAGE, "Menu Background"), false, std::move(options),
                     [](s32 index, const std::string& title, bool checked) {
                       if (index < 0)
                         return;

                       SettingsInterface* bsi = GetEditingSettingsInterface();
                       bsi->SetStringValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIBackground",
                                           (index == 0) ? NONE_BACKGROUND_NAME : title.c_str());
                       SetSettingsChanged(bsi);

                       // Have to defer the reload, because we've already drawn the bg for this frame.
                       BeginTransition(LONG_TRANSITION_TIME, {});
                       Host::RunOnCoreThread([]() { VideoThread::RunOnThread(&FullscreenUI::UpdateBackground); });
                     });
  }

  static constexpr std::array gamepad_button_type_names = {"Automatic", "Xbox", "PlayStation"};
  static constexpr std::array gamepad_button_type_display_names = {FSUI_NSTR("Automatic"), FSUI_NSTR("Xbox"),
                                                                   FSUI_NSTR("PlayStation")};
  static_assert(gamepad_button_type_names.size() == gamepad_button_type_display_names.size());

  DrawStringListSetting(bsi, FSUI_ICONVSTR(ICON_FA_GAMEPAD, "Gamepad Button Type"),
                        FSUI_VSTR("Selects between Xbox/PlayStation button icons in the footer and input binding."),
                        Settings::INTERFACE_SECTION_NAME, "FullscreenUIGamepadButtonType", "Automatic",
                        gamepad_button_type_display_names, gamepad_button_type_names, true, true, [](std::string_view) {
                          // have to use transition because of the settings lock
                          BeginTransition(&FullscreenUI::UpdateWidgetsSettings);
                        });

  bool widgets_settings_changed = false;
  if (DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_SHUFFLE, "Swap Gamepad Confirm/Cancel Buttons"),
        SmallString::from_format(
          FSUI_FSTR(
            "Swaps the confirm/cancel buttons on the gamepad, using {0} for confirming and {1} for cancelling."),
          UIStyle.UsingPSIcons ? ICON_PF_BUTTON_CIRCLE : ICON_PF_BUTTON_B,
          UIStyle.UsingPSIcons ? ICON_PF_BUTTON_CROSS : ICON_PF_BUTTON_A),
        Settings::INTERFACE_SECTION_NAME, "FullscreenUISwapGamepadFaceButtons", false))
  {
    if (IsGamepadInputSource())
    {
      // deactivate the current button so the input state doesn't get stuck
      ImGui::GetIO().AddKeyAnalogEvent(ImGuiKey_GamepadFaceDown, false, 0.0f);
      ImGui::GetIO().AddKeyAnalogEvent(ImGuiKey_GamepadFaceRight, false, 0.0f);
    }

    widgets_settings_changed = true;
  }

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_LIST, "Open To Game List"),
    FSUI_VSTR("When Big Picture mode is started, the game list will be displayed instead of the main menu."),
    Settings::INTERFACE_SECTION_NAME, "FullscreenUIOpenToGameList", false);

  widgets_settings_changed |=
    DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_WINDOW_RESTORE, "Window Animations"),
                      FSUI_VSTR("Animates windows opening/closing and changes between views in the Big Picture UI."),
                      Settings::INTERFACE_SECTION_NAME, "FullscreenUIAnimations", true);

  widgets_settings_changed |= DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_UP_DOWN, "Smooth Scrolling"),
                                                FSUI_VSTR("Enables smooth scrolling of menus in the Big Picture UI."),
                                                Settings::INTERFACE_SECTION_NAME, "FullscreenUISmoothScrolling", true);
  widgets_settings_changed |=
    DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BORDER_NONE, "Menu Borders"),
                      FSUI_VSTR("Draws a border around the currently-selected item for readability."),
                      Settings::INTERFACE_SECTION_NAME, "FullscreenUIMenuBorders", false);

  widgets_settings_changed |= DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_VOLUME_HIGH, "Sound Effects"),
                                                FSUI_VSTR("Plays sound effects when navigating and activating menus."),
                                                Settings::INTERFACE_SECTION_NAME, "FullscreenUISoundEffects", true);

  if (DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_GLASS_WATER, "Blur Backgrounds"),
        FSUI_VSTR("Applies a blur effect to the background when a menu is open to improve readability."),
        Settings::INTERFACE_SECTION_NAME, "FullscreenUIBlurMenuBackground", true))
  {
    widgets_settings_changed = true;
    BeginTransition({});
  }

  // have to queue because we're holding the settings lock, and UpdateWidgetsSettings() reads it
  if (widgets_settings_changed)
  {
    Host::RunOnCoreThread([]() { VideoThread::RunOnThread(&FullscreenUI::UpdateWidgetsSettings); });
  }

  MenuHeading(FSUI_VSTR("Behavior"));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_POWER_OFF, "Confirm Game Close"),
                    FSUI_VSTR("Determines whether a prompt will be displayed to confirm closing the game."),
                    Settings::INTERFACE_SECTION_NAME, "ConfirmPowerOff", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FLOPPY_DISK, "Save State On Game Close"),
                    FSUI_VSTR("Automatically saves the system state when closing the game or exiting. You can then "
                              "resume directly from where you left off next time."),
                    Settings::INTERFACE_SECTION_NAME, "SaveStateOnExit", true);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_WAND_MAGIC_SPARKLES, "Inhibit Screensaver"),
    FSUI_VSTR("Prevents the screen saver from activating and the host from sleeping while emulation is running."),
    Settings::INTERFACE_SECTION_NAME, "InhibitScreensaver", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_EYE_LOW_VISION, "Disable Background Input"),
                    FSUI_VSTR("Prevents inputs from being processed when another application is active."),
                    Settings::INTERFACE_SECTION_NAME, "DisableBackgroundInput", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_PAUSE, "Pause On Focus Loss"),
                    FSUI_VSTR("Pauses the emulator when you minimize the window or switch to another "
                              "application, and unpauses when you switch back."),
                    Settings::INTERFACE_SECTION_NAME, "PauseOnFocusLoss", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_VOLUME_XMARK, "Mute On Focus Loss"),
                    FSUI_VSTR("Mutes the audio when you minimize the window or switch to another application, and "
                              "unmutes when you switch back."),
                    Settings::INTERFACE_SECTION_NAME, "MuteOnFocusLoss", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GAMEPAD, "Pause On Controller Disconnection"),
                    FSUI_VSTR("Pauses the emulator when a controller with bindings is disconnected."),
                    Settings::INTERFACE_SECTION_NAME, "PauseOnControllerDisconnection", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_TV, "Start In Big Picture Mode"),
                    FSUI_VSTR("Starts the application in Big Picture Mode instead of the desktop interface."),
                    Settings::INTERFACE_SECTION_NAME, "StartFullscreenUI", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_BATTERY_HALF, "Reduce Idle Frame Rate"),
    FSUI_VSTR("Reduces the frame rate of the interface when you switch to another application, to save power."),
    Settings::INTERFACE_SECTION_NAME, "ReduceIdleFrameRate", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_CIRCLE_USER, "Enable Discord Presence"),
                    FSUI_VSTR("Shows the game you are currently playing as part of your profile in Discord."),
                    Settings::INTERFACE_SECTION_NAME, "EnableDiscordPresence", false);

  MenuHeading(FSUI_VSTR("Game Display"));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_PF_FULLSCREEN, "Start Fullscreen"),
                    FSUI_VSTR("Automatically switches to fullscreen mode when the program is started."),
                    Settings::INTERFACE_SECTION_NAME, "StartFullscreen", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_WINDOW_MAXIMIZE, "Double-Click Toggles Fullscreen"),
                    FSUI_VSTR("Switches between full screen and windowed when the window is double-clicked."),
                    Settings::INTERFACE_SECTION_NAME, "DoubleClickTogglesFullscreen", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_ARROW_POINTER, "Hide Cursor In Fullscreen"),
                    FSUI_VSTR("Hides the mouse pointer/cursor when the emulator is in fullscreen mode."),
                    Settings::INTERFACE_SECTION_NAME, "HideCursorInFullscreen", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_MINIMIZE, "Disable Window Resizing"),
                    FSUI_VSTR("Prevents resizing of the window while a game is running."),
                    Settings::INTERFACE_SECTION_NAME, "DisableWindowResize", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_MAXIMIZE, "Automatically Resize Window"),
                    FSUI_VSTR("Automatically resizes the window to match the internal resolution."),
                    Settings::DISPLAY_SECTION_NAME, "AutoResizeWindow", false);

  MenuHeading(FSUI_VSTR("On-Screen Display"));
  DrawIntSpinBoxSetting(bsi, FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "OSD Scale"),
                        FSUI_VSTR("Determines how large the on-screen messages and monitor are."),
                        Settings::DISPLAY_SECTION_NAME, "OSDScale", 100, 25, 500, 1, "%d%%");
  DrawFloatSpinBoxSetting(bsi, FSUI_ICONVSTR(ICON_FA_RULER, "Screen Margins"),
                          FSUI_VSTR("Determines the margin between the edge of the screen and on-screen messages."),
                          Settings::DISPLAY_SECTION_NAME, "OSDMargin", ImGuiManager::DEFAULT_SCREEN_MARGIN, 0.0f,
                          100.0f, 1.0f, 1.0f, "%.0fpx");
  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_LOCATION_DOT, "Message Location"),
                  FSUI_VSTR("Selects which location on the screen messages are displayed."),
                  Settings::DISPLAY_SECTION_NAME, "OSDMessageLocation", Settings::DEFAULT_OSD_MESSAGE_LOCATION,
                  &Settings::ParseNotificationLocation, &Settings::GetNotificationLocationName,
                  &Settings::GetNotificationLocationDisplayName, NotificationLocation::MaxCount);
  DrawStringListSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_FONT, "Overlay Font"), FSUI_VSTR("Selects the font used for the performance overlay."),
    Settings::INTERFACE_SECTION_NAME, "ImGuiFixedFont", ImGuiManager::GetDefaultFixedFontName(),
    ImGuiManager::GetFixedFontDisplayNames(), ImGuiManager::GetFixedFontNames(), true, true, [](std::string_view) {
      // defer it, since we can't change the fonts while rendering
      BeginTransition(LONG_TRANSITION_TIME, []() {
        Host::RunOnCoreThread([]() { VideoThread::RunOnThread(&ImGuiManager::UpdateFixedFont); });
      });
    });

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_CIRCLE_EXCLAMATION, "Show Messages"),
                    FSUI_VSTR("Shows on-screen-display messages when events occur. Errors and warnings are still "
                              "displayed regardless of this setting."),
                    Settings::DISPLAY_SECTION_NAME, "ShowOSDMessages", true);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GLASS_WATER, "Blur Message Backgrounds"),
    FSUI_VSTR("Applies a blur effect to the background behind on-screen messages to improve readability."),
    Settings::DISPLAY_SECTION_NAME, "BlurOSDMessageBackgrounds", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_WINDOW_MAXIMIZE, "Animate Messages"),
                    FSUI_VSTR("Enables animation for on-screen messages when they appear and disappear."),
                    Settings::DISPLAY_SECTION_NAME, "AnimateOSDMessages", true);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_PLAY, "Show Status Indicators"),
                    FSUI_VSTR("Shows persistent icons when turbo is active or when paused."),
                    Settings::DISPLAY_SECTION_NAME, "ShowStatusIndicators", true);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GAUGE, "Show Speed"),
    FSUI_VSTR(
      "Shows the current emulation speed of the system in the top-right corner of the display as a percentage."),
    Settings::DISPLAY_SECTION_NAME, "ShowSpeed", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_STOPWATCH, "Show FPS"),
    FSUI_VSTR("Shows the number of frames (or v-syncs) displayed per second by the system in the top-right "
              "corner of the display."),
    Settings::DISPLAY_SECTION_NAME, "ShowFPS", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_CHART_BAR, "Show GPU Statistics"),
                    FSUI_VSTR("Shows information about the emulated GPU in the top-right corner of the display."),
                    Settings::DISPLAY_SECTION_NAME, "ShowGPUStatistics", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_USER_CLOCK, "Show Latency Statistics"),
    FSUI_VSTR("Shows information about input and audio latency in the top-right corner of the display."),
    Settings::DISPLAY_SECTION_NAME, "ShowLatencyStatistics", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_LINK, "Show SIO Statistics"),
                    FSUI_VSTR("Shows serial port transfer rates in the top-right corner of the display. Link cable "
                              "connections also show the emulated latency and time spent waiting for the other "
                              "system."),
                    Settings::DISPLAY_SECTION_NAME, "ShowSIOStatistics", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_PF_CPU_PROCESSOR, "Show CPU Usage"),
    FSUI_VSTR("Shows the host's CPU usage of each system thread in the top-right corner of the display."),
    Settings::DISPLAY_SECTION_NAME, "ShowCPU", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_PF_GPU_GRAPHICS_CARD, "Show GPU Usage"),
                    FSUI_VSTR("Shows the host's GPU usage in the top-right corner of the display."),
                    Settings::DISPLAY_SECTION_NAME, "ShowGPU", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_WAVE_SQUARE, "Show Frame Times"),
    FSUI_VSTR("Shows the history of frame rendering times as a graph in the top-right corner of the display."),
    Settings::DISPLAY_SECTION_NAME, "ShowFrameTimes", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILM, "Show Frame Number"),
                    FSUI_VSTR("Shows the number of the current frame in the top-right corner of the display."),
                    Settings::DISPLAY_SECTION_NAME, "ShowFrameNumber", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_EXPAND, "Show Resolution"),
    FSUI_VSTR("Shows the current rendering resolution of the system in the top-right corner of the display."),
    Settings::DISPLAY_SECTION_NAME, "ShowResolution", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GAMEPAD, "Show Controller Input"),
    FSUI_VSTR("Shows the current controller state of the system in the bottom-left corner of the display."),
    Settings::DISPLAY_SECTION_NAME, "ShowInputs", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_CHART_LINE, "Show Enhancement Settings"),
                    FSUI_VSTR("Shows enhancement settings in the bottom-right corner of the screen."),
                    Settings::DISPLAY_SECTION_NAME, "ShowEnhancements", false);

  MenuHeading(FSUI_VSTR("On-Screen Display Message Durations"));

  static constexpr float MIN_OSD_MESSAGE_DURATION = 0.5f;
  static constexpr float MAX_OSD_MESSAGE_DURATION = 60.0f;
  static constexpr float OSD_MESSAGE_DURATION_STEP = 0.5f;
  DrawFloatSpinBoxSetting(
    bsi, FSUI_ICONSTR(ICON_FA_TRIANGLE_EXCLAMATION, "Error Message Duration"),
    FSUI_VSTR("Determines how long error messages are displayed on screen."), Settings::DISPLAY_SECTION_NAME,
    "OSDErrorDuration", Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Error)],
    MIN_OSD_MESSAGE_DURATION, MAX_OSD_MESSAGE_DURATION, OSD_MESSAGE_DURATION_STEP, 1.0f, FSUI_CSTR("%g seconds"));
  DrawFloatSpinBoxSetting(
    bsi, FSUI_ICONSTR(ICON_FA_CIRCLE_EXCLAMATION, "Warning Message Duration"),
    FSUI_VSTR("Determines how long warning messages are displayed on screen."), Settings::DISPLAY_SECTION_NAME,
    "OSDWarningDuration", Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Warning)],
    MIN_OSD_MESSAGE_DURATION, MAX_OSD_MESSAGE_DURATION, OSD_MESSAGE_DURATION_STEP, 1.0f, FSUI_CSTR("%g seconds"));
  DrawFloatSpinBoxSetting(
    bsi, FSUI_ICONSTR(ICON_FA_CIRCLE_INFO, "Informational Message Duration"),
    FSUI_VSTR("Determines how long informational messages are displayed on screen."), Settings::DISPLAY_SECTION_NAME,
    "OSDInfoDuration", Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Info)],
    MIN_OSD_MESSAGE_DURATION, MAX_OSD_MESSAGE_DURATION, OSD_MESSAGE_DURATION_STEP, 1.0f, FSUI_CSTR("%g seconds"));
  DrawFloatSpinBoxSetting(bsi, FSUI_ICONSTR(ICON_FA_CIRCLE_CHECK, "Quick Message Duration"),
                          FSUI_VSTR("Determines how long action confirmation messages are displayed on screen."),
                          Settings::DISPLAY_SECTION_NAME, "OSDQuickDuration",
                          Settings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[static_cast<size_t>(OSDMessageType::Quick)],
                          MIN_OSD_MESSAGE_DURATION, MAX_OSD_MESSAGE_DURATION, OSD_MESSAGE_DURATION_STEP, 1.0f,
                          FSUI_CSTR("%g seconds"));

  MenuHeading(FSUI_VSTR("Operations"));
  {
    if (MenuButton(FSUI_ICONVSTR(ICON_FA_DUMPSTER_FIRE, "Restore Defaults"),
                   FSUI_VSTR("Resets all settings to the defaults.")))
    {
      BeginResetSettings();
    }
  }

  EndMenuButtons();
}

void FullscreenUI::DrawGameListSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface(false);

  BeginMenuButtons();

  MenuHeading(FSUI_VSTR("List Settings"));
  {
    ResetFocusHere();

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_TABLE_CELLS_LARGE, "View"),
                    FSUI_VSTR("Determines how the game list is displayed."), GameList::UI_SECTION_NAME,
                    GameList::SETTING_KEY_FULLSCREENUI_VIEW, DEFAULT_GAME_LIST_VIEW, &ParseGameListViewName,
                    &GetGameListViewName, &GetGameListViewDisplayName, GameListView::MaxCount, true, false,
                    &FullscreenUI::ReloadGameListSettings);
    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_IMAGE, "List Icons"),
                    FSUI_VSTR("Determines the image shown next to each game in the list view."),
                    GameList::UI_SECTION_NAME, GameList::SETTING_KEY_ICON_SOURCE, GameList::DEFAULT_ICON_SOURCE,
                    &GameList::ParseIconSourceName, &GameList::GetIconSourceName, &GameList::GetIconSourceDisplayName,
                    GameList::IconSource::MaxCount, true, false, &FullscreenUI::ReloadGameListSettings);
    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_SORT, "Sort By"),
                    FSUI_VSTR("Determines that field that the game list will be sorted by."), GameList::UI_SECTION_NAME,
                    GameList::SETTING_KEY_SORT_COLUMN, GameList::DEFAULT_SORT_COLUMN, &GameList::ParseColumnName,
                    &GameList::GetColumnName, &GameList::GetColumnDisplayName, GameList::Column::MaxCount, true, false,
                    &FullscreenUI::ReloadGameListSettings);
    bool settings_changed = DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_ARROW_DOWN_Z_A, "Sort Reversed"),
      FSUI_VSTR("Reverses the game list sort order from the default (usually ascending to descending)."),
      GameList::UI_SECTION_NAME, GameList::SETTING_KEY_SORT_REVERSED, GameList::DEFAULT_SORT_REVERSED);
    settings_changed |=
      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_RECTANGLE_LIST, "Merge Multi-Disc Games"),
                        FSUI_VSTR("Merges multi-disc games into one item in the game list."), GameList::UI_SECTION_NAME,
                        GameList::SETTING_KEY_MERGE_DISC_SETS, GameList::DEFAULT_MERGE_DISC_SETS);
    settings_changed |= DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_STAR, "Favorites First"),
      FSUI_VSTR("Keeps favorite games at the top of the game list, regardless of the sort order."),
      GameList::UI_SECTION_NAME, GameList::SETTING_KEY_FAVORITES_FIRST, GameList::DEFAULT_FAVORITES_FIRST);
    settings_changed |= DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_LANGUAGE, "Show Localized Titles"),
                                          FSUI_VSTR("Uses localized (native language) titles in the game list."),
                                          GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES,
                                          GameList::DEFAULT_LOCALIZED_TITLES);
    settings_changed |= DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_TROPHY, "Show Achievement Trophy Icons"),
      FSUI_VSTR("Shows trophy icons in game grid when games have achievements or have been mastered."),
      GameList::UI_SECTION_NAME, "GameListGridTrophyIcons", true);
    settings_changed |=
      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_TAGS, "Show Grid View Titles"),
                        FSUI_VSTR("Shows titles underneath the images in the game grid view."),
                        GameList::UI_SECTION_NAME, GameList::SETTING_KEY_COVER_TITLES, GameList::DEFAULT_COVER_TITLES);
    settings_changed |= DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_TEXT_SLASH, "List Compact Mode"),
      FSUI_VSTR("Displays only the game title in the list, instead of the title and game information."),
      GameList::UI_SECTION_NAME, "GameListCompactMode", true);

    // Need to queue because we have the settings lock...
    if (settings_changed)
      Host::RunOnCoreThread([]() { VideoThread::RunOnThread(&FullscreenUI::ReloadGameListSettings); });
  }

  MenuHeading(FSUI_VSTR("Search Directories"));
  if (MenuButton(FSUI_ICONVSTR(ICON_FA_FOLDER_PLUS, "Add Search Directory"),
                 FSUI_VSTR("Adds a new directory to the game search list.")))
  {
    OpenDirectorySelector(FSUI_ICONVSTR(ICON_FA_FOLDER_PLUS, "Add Search Directory"), {}, {},
                          [](const std::string& dir) {
                            if (!dir.empty())
                            {
                              const auto lock = Core::GetSettingsLock();
                              SettingsInterface* bsi = Core::GetBaseSettingsLayer();

                              bsi->AddToStringList(GameList::CONFIG_SECTION_NAME, "RecursivePaths", dir.c_str());
                              bsi->RemoveFromStringList(GameList::CONFIG_SECTION_NAME, "Paths", dir.c_str());
                              SetSettingsChanged(bsi);
                              PopulateGameListDirectoryCache(*bsi);
                              Host::RefreshGameListAsync(false);
                            }
                          });
  }

  for (const auto& it : s_settings_locals.game_list_directories_cache)
  {
    if (MenuButton(SmallString::from_format(ICON_FA_FOLDER " {}", it.first),
                   it.second ? FSUI_VSTR("Scanning Subdirectories") : FSUI_VSTR("Not Scanning Subdirectories")))
    {
      ChoiceDialogOptions options = {
        {FSUI_ICONSTR(ICON_FA_FOLDER_OPEN, "Open in File Browser"), false},
        {it.second ? (FSUI_ICONSTR(ICON_FA_FOLDER_MINUS, "Disable Subdirectory Scanning")) :
                     (FSUI_ICONSTR(ICON_FA_FOLDER_PLUS, "Enable Subdirectory Scanning")),
         false},
        {FSUI_ICONSTR(ICON_FA_DELETE_LEFT, "Remove From List"), false},
        {FSUI_ICONSTR(ICON_FA_SQUARE_XMARK, "Close Menu"), false},
      };

      OpenChoiceDialog(it.first.c_str(), false, std::move(options),
                       [dir = it.first, recursive = it.second](s32 index, const std::string& title, bool checked) {
                         if (index == 0)
                         {
                           // Open in file browser
                           ExitFullscreenAndOpenURL(Path::CreateFileURL(dir));
                         }
                         else if (index == 1)
                         {
                           // toggle subdirectory scanning
                           {
                             const auto lock = Core::GetSettingsLock();
                             SettingsInterface* bsi = Core::GetBaseSettingsLayer();
                             if (!recursive)
                             {
                               bsi->RemoveFromStringList(GameList::CONFIG_SECTION_NAME, "Paths", dir.c_str());
                               bsi->AddToStringList(GameList::CONFIG_SECTION_NAME, "RecursivePaths", dir.c_str());
                             }
                             else
                             {
                               bsi->RemoveFromStringList(GameList::CONFIG_SECTION_NAME, "RecursivePaths", dir.c_str());
                               bsi->AddToStringList(GameList::CONFIG_SECTION_NAME, "Paths", dir.c_str());
                             }

                             SetSettingsChanged(bsi);
                             PopulateGameListDirectoryCache(*bsi);
                           }

                           Host::RefreshGameListAsync(false);
                         }
                         else if (index == 2)
                         {
                           // remove from list
                           const auto lock = Core::GetSettingsLock();
                           SettingsInterface* bsi = Core::GetBaseSettingsLayer();
                           bsi->RemoveFromStringList(GameList::CONFIG_SECTION_NAME, "Paths", dir.c_str());
                           bsi->RemoveFromStringList(GameList::CONFIG_SECTION_NAME, "RecursivePaths", dir.c_str());
                           SetSettingsChanged(bsi);
                           PopulateGameListDirectoryCache(*bsi);
                           Host::RefreshGameListAsync(false);
                         }
                       });
    }
  }

  MenuHeading(FSUI_VSTR("Cover Settings"));
  {
    DrawFolderSetting(bsi, FSUI_ICONVSTR(ICON_FA_FOLDER, "Covers Directory"), EmuFolders::CONFIG_SECTION_NAME, "Covers",
                      EmuFolders::Covers);
    if (MenuButton(FSUI_ICONVSTR(ICON_FA_DOWNLOAD, "Download Covers"),
                   FSUI_VSTR("Downloads covers from a user-specified URL template.")))
    {
      OpenCustomDialog("##cover_downloader", LAYOUT_LARGE_POPUP_PADDING, LAYOUT_LARGE_POPUP_ROUNDING,
                       ImVec2(1000.0f, 0.0f), ImVec2(0.0f, 400.0f), &DrawCoverDownloaderWindow);
    }
  }

  MenuHeading(FSUI_VSTR("Operations"));
  {
    if (MenuButton(FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "Scan For New Games"),
                   FSUI_VSTR("Identifies any new files added to the game directories.")))
    {
      Host::RefreshGameListAsync(false);
    }
    if (MenuButton(FSUI_ICONVSTR(ICON_FA_ARROWS_ROTATE, "Rescan All Games"),
                   FSUI_VSTR("Forces a full rescan of all games previously identified.")))
    {
      Host::RefreshGameListAsync(true);
    }
  }

  EndMenuButtons();
}

void FullscreenUI::DrawCoverDownloaderWindow()
{
  if (!s_settings_locals.cover_downloader_urls_loaded)
  {
    s_settings_locals.cover_downloader_urls_loaded = true;

    const std::vector<std::string> urls =
      Core::GetBaseStringListSetting(Settings::UI_SECTION_NAME, "CoverDownloaderURL");
    if (!urls.empty())
    {
      StringUtil::Strlcpy(s_settings_locals.cover_downloader_template_urls, StringUtil::JoinString(urls, '\n'),
                          sizeof(s_settings_locals.cover_downloader_template_urls));
    }

    s_settings_locals.cover_downloader_use_serial_names =
      Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "CoverDownloaderUseSerialFileNames", false);
  }

  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, LayoutScale(10.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, LayoutScale(20.0f, 20.0f));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);

  ImGui::TextWrapped(
    "%s",
    FSUI_CSTR("DuckStation can automatically download covers for games which do not currently have a cover set. We "
              "do not host any cover images, the user must provide their own source for images."));
  ImGui::NewLine();
  ImGui::TextWrapped("%s", FSUI_CSTR("Depending on your jurisdiction, game covers may be copyrighted. You are only "
                                     "authorized to use this tool with your own servers and images."));
  ImGui::NewLine();
  ImGui::TextWrapped("%s",
                     FSUI_CSTR("In the form below, specify the URLs to download covers from, with one template URL "
                               "per line. The following variables are available:"));
  ImGui::NewLine();
  ImGui::TextWrapped("%s", FSUI_CSTR("${title}: Title of the game."));
  ImGui::TextWrapped("%s", FSUI_CSTR("${savetitle}: Save title for the game, including the region suffix."));
  ImGui::TextWrapped("%s", FSUI_CSTR("${localizedtitle}: Localized title for the game in its native language."));
  ImGui::TextWrapped("%s", FSUI_CSTR("${filetitle}: Name component of the game's filename."));
  ImGui::TextWrapped("%s", FSUI_CSTR("${serial}: Serial of the game."));
  ImGui::NewLine();
  ImGui::TextWrapped("%s", FSUI_CSTR("Example: https://www.example-not-a-real-domain.com/covers/${serial}.jpg"));
  ImGui::NewLine();

  ImGui::InputTextMultiline("##templates", s_settings_locals.cover_downloader_template_urls,
                            sizeof(s_settings_locals.cover_downloader_template_urls),
                            ImVec2(ImGui::GetCurrentWindow()->WorkRect.GetWidth(), LayoutScale(175.0f)));
  HandleOnScreenKeyboard(OnScreenKeyboardMode::Alphanumeric, true);

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(5.0f));

  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, LayoutScale(2.0f, 2.0f));
  ImGui::Checkbox(FSUI_CSTR("Save as Serial File Names"), &s_settings_locals.cover_downloader_use_serial_names);
  ImGui::PopStyleVar(1);

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  const bool download_enabled = (std::strlen(s_settings_locals.cover_downloader_template_urls) > 0);

  BeginHorizontalMenuButtons(2, 200.0f);
  ResetFocusHere();

  if (HorizontalMenuButton(FSUI_ICONSTR(ICON_FA_DOWNLOAD, "Start Download"), download_enabled))
  {
    SaveCoverDownloaderURLs();

    // TODO: Remove release once using move_only_function
    std::unique_ptr<ProgressCallback> progress = OpenModalProgressDialog(FSUI_STR("Cover Downloader"), 1000.0f);
    Host::QueueAsyncTask([progress = progress.release(), dialog_serial = GetCurrentDialogSerial(),
                          urls = StringUtil::SplitNewString(s_settings_locals.cover_downloader_template_urls, '\n'),
                          use_serial_names = s_settings_locals.cover_downloader_use_serial_names]() {
      Error error;
      const bool result = GameList::DownloadCovers(
        urls, use_serial_names, progress, &error, [](const GameList::Entry* entry, std::string save_path) {
          // cache the cover path on our side once it's saved
          Host::RunOnCoreThread([path = entry->path, save_path = std::move(save_path)]() mutable {
            VideoThread::RunOnThread([path = std::move(path), save_path = std::move(save_path)]() mutable {
              FullscreenUI::SetCoverCacheEntry(std::move(path), std::move(save_path));
            });
          });
        });
      const bool cancelled = progress->IsCancelled();
      delete progress;

      // Queued after the progress dialog's close. The parent window is closed before the error is opened, so that the
      // error isn't stacked on a closing dialog, and dialogs can only be opened on the video thread.
      Host::RunOnCoreThread([dialog_serial, result, cancelled, error = std::move(error)]() mutable {
        VideoThread::RunOnThread([dialog_serial, result, cancelled, error = std::move(error)]() mutable {
          // close the parent window if we weren't cancelled
          if (!cancelled)
            CloseDialog(dialog_serial);

          if (!result)
            OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("Cover Download Error"), error.TakeDescription());
        });
      });
    });
  }

  if (HorizontalMenuButton(FSUI_ICONSTR(ICON_FA_XMARK, "Close")))
  {
    SaveCoverDownloaderURLs();
    CloseCurrentDialog();
  }

  EndHorizontalMenuButtons();

  ImGui::PopFont();
  ImGui::PopStyleVar(2);
}

void FullscreenUI::SaveCoverDownloaderURLs()
{
  const std::vector<std::string> urls =
    StringUtil::SplitNewString(s_settings_locals.cover_downloader_template_urls, '\n');
  bool changed = (urls != Core::GetBaseStringListSetting(Settings::UI_SECTION_NAME, "CoverDownloaderURL"));
  if (changed)
    Core::SetBaseStringListSettingValue(Settings::UI_SECTION_NAME, "CoverDownloaderURL", urls);
  if (s_settings_locals.cover_downloader_use_serial_names !=
      Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "CoverDownloaderUseSerialFileNames", false))
  {
    Core::SetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "CoverDownloaderUseSerialFileNames",
                                  s_settings_locals.cover_downloader_use_serial_names);
    changed = true;
  }
  if (changed)
    Host::CommitBaseSettingChanges();
}

void FullscreenUI::DrawBIOSSettingsPage()
{
  static constexpr const std::array config_keys = {"", "PathNTSCJ", "PathNTSCU", "PathPAL"};

  SettingsInterface* bsi = GetEditingSettingsInterface();
  const bool game_settings = IsEditingGameSettings(bsi);

  BeginMenuButtons();
  ResetFocusHere();

  MenuHeading(FSUI_VSTR("BIOS Selection"));

  for (u32 i = 0; i < static_cast<u32>(ConsoleRegion::Count); i++)
  {
    const ConsoleRegion region = static_cast<ConsoleRegion>(i);
    if (region == ConsoleRegion::Auto)
      continue;

    TinyString title;
    title.assign(ICON_FA_MICROCHIP " ");
    title.append_format(FSUI_FSTR("BIOS for {}"), Settings::GetConsoleRegionDisplayName(region));

    const std::optional<SmallString> filename(bsi->GetOptionalSmallStringValue(
      Settings::BIOS_SECTION_NAME, config_keys[i], game_settings ? std::nullopt : std::optional<const char*>("")));

    if (MenuActionButton(title,
                         TinyString::from_format(FSUI_FSTR("BIOS to use when emulating {} consoles."),
                                                 Settings::GetConsoleRegionDisplayName(region)),
                         filename.has_value() ? (filename->empty() ? FSUI_VSTR("Auto-Detect") : filename->view()) :
                                                FSUI_VSTR("Use Global Setting")))
    {
      ChoiceDialogOptions options;
      auto images = BIOS::FindBIOSImagesInDirectory(EmuFolders::Bios.c_str());
      options.reserve(images.size() + 2);
      if (IsEditingGameSettings(bsi))
        options.emplace_back(FSUI_STR("Use Global Setting"), !filename.has_value());
      options.emplace_back(FSUI_STR("Auto-Detect"), filename.has_value() && filename->empty());
      for (auto& [path, info] : images)
      {
        const bool selected = (filename.has_value() && filename.value() == path);
        options.emplace_back(std::move(path), selected);
      }

      OpenChoiceDialog(
        title, false, std::move(options), [game_settings, i](s32 index, const std::string& path, bool checked) {
          if (index < 0)
            return;

          const auto lock = Core::GetSettingsLock();
          SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
          if (game_settings && index == 0)
          {
            bsi->DeleteValue(Settings::BIOS_SECTION_NAME, config_keys[i]);
          }
          else
          {
            bsi->SetStringValue(Settings::BIOS_SECTION_NAME, config_keys[i],
                                (index == static_cast<s32>(BoolToUInt32(game_settings))) ? "" : path.c_str());
          }
          SetSettingsChanged(bsi);
        });
    }
  }

  MenuHeading(FSUI_VSTR("BIOS Images"));

  if (MenuButton(FSUI_ICONVSTR(ICON_FA_FILE_IMPORT, "Install BIOS"),
                 FSUI_VSTR("Copies a BIOS image to the configured global BIOS directory.")))
  {
    StartInstallBIOS();
  }

  DrawFolderSetting(bsi, FSUI_ICONVSTR(ICON_FA_FOLDER, "BIOS Directory"), Settings::BIOS_SECTION_NAME,
                    "SearchDirectory", EmuFolders::Bios);

  MenuHeading(FSUI_VSTR("Options"));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_SCROLL, "Enable TTY Logging"),
                    FSUI_VSTR("Logs BIOS calls to printf(). Not all games contain debugging messages."),
                    Settings::BIOS_SECTION_NAME, "TTYLogging", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_VOLUME_XMARK, "Reset SPU On Game Start"),
                    FSUI_VSTR("Resets the SPU when the game starts, removing leftover BIOS reverb echoes in games that "
                              "do not initialize it. Has no effect when fast booting."),
                    Settings::BIOS_SECTION_NAME, "ResetSPUOnGameStart", false);

  EndMenuButtons();
}

void FullscreenUI::StartInstallBIOS()
{
  OpenFileSelector(FSUI_ICONVSTR(ICON_FA_FILE_IMPORT, "Select BIOS Image"), {}, {}, [](std::string path) {
    if (!path.empty())
      InstallBIOS(std::move(path), false);
  });
}

void FullscreenUI::InstallBIOS(std::string source_path, bool replace)
{
  Error error;
  const std::optional<BIOS::Image> image = BIOS::LoadImageFromFile(source_path.c_str(), &error);
  if (!image.has_value())
  {
    OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("BIOS Install Error"), error.TakeDescription());
    return;
  }

  const std::string_view source_filename = Path::GetFileName(source_path);
  const std::string_view destination_filename =
    (image->info && image->info->expected_filename) ? image->info->expected_filename : source_filename;
  const std::string destination_path = Path::Combine(EmuFolders::Bios, destination_filename);

  if (!replace && FileSystem::FileExists(destination_path.c_str()))
  {
    OpenConfirmMessageDialog(
      ICON_EMOJI_WARNING, FSUI_STR("BIOS Already Installed"),
      fmt::format(FSUI_FSTR("The BIOS file '{}' is already installed. Do you want to overwrite it?"),
                  destination_filename),
      [source_path = std::move(source_path)](bool result) mutable {
        if (result)
          InstallBIOS(std::move(source_path), true);
      });
    return;
  }

  // Copy the whole thing (PS2 BIOS only loads the first 512KB)
  if (!FileSystem::CopyFilePath(source_path.c_str(), destination_path.c_str(), replace, &error))
  {
    OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("BIOS Install Error"), error.TakeDescription());
    return;
  }

  OpenInfoMessageDialog(ICON_EMOJI_CHECKMARK_BUTTON, FSUI_STR("BIOS Installed"),
                        fmt::format(FSUI_FSTR("BIOS '{}' installed as '{}'."),
                                    image->info ? image->info->description : FSUI_VSTR("Unknown"),
                                    destination_filename));
}

void FullscreenUI::DrawConsoleSettingsPage()
{
  SettingsInterface* const bsi = GetEditingSettingsInterface();
  const bool game_settings = IsEditingGameSettings(bsi);

  BeginMenuButtons();
  ResetFocusHere();

  MenuHeading(FSUI_VSTR("Console Settings"));

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_GLOBE, "Region"), FSUI_VSTR("Determines the emulated hardware type."),
                  Settings::CONSOLE_SECTION_NAME, "Region", Settings::DEFAULT_CONSOLE_REGION,
                  &Settings::ParseConsoleRegionName, &Settings::GetConsoleRegionName,
                  &Settings::GetConsoleRegionDisplayName, ConsoleRegion::Count);
  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_STOPWATCH, "Frame Rate"),
                  FSUI_VSTR("Utilizes the chosen frame rate regardless of the game's setting."),
                  Settings::GPU_SECTION_NAME, "ForceVideoTiming", Settings::DEFAULT_FORCE_VIDEO_TIMING_MODE,
                  &Settings::ParseForceVideoTimingName, &Settings::GetForceVideoTimingName,
                  &Settings::GetForceVideoTimingDisplayName, ForceVideoTimingMode::Count);
  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_MEMORY, "Installed RAM"),
    FSUI_VSTR("Changes the amount of RAM installed in the emulated console. Retail games do not use extra RAM."),
    Settings::CPU_SECTION_NAME, "RAMSize", Settings::DEFAULT_CPU_RAM_SIZE, &Settings::ParseCPURAMSize,
    &Settings::GetCPURAMSizeName, &Settings::GetCPURAMSizeDisplayName, CPURAMSize::Count);
  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_IMAGE, "Installed VRAM"),
    FSUI_VSTR("Changes the amount of video RAM installed in the emulated console. Retail games do not use extra VRAM."),
    Settings::CONSOLE_SECTION_NAME, "VRAMSize", Settings::DEFAULT_GPU_VRAM_SIZE, &Settings::ParseGPUVRAMSize,
    &Settings::GetGPUVRAMSizeName, &Settings::GetGPUVRAMSizeDisplayName, GPUVRAMSize::Count);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_SHIELD_HALVED, "Safe Mode"),
                    FSUI_VSTR("Temporarily disables all enhancements, useful when testing."),
                    Settings::INTERFACE_SECTION_NAME, "DisableAllEnhancements", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BOLT, "Enable Fast Boot"),
                    FSUI_VSTR("Patches the BIOS to skip the boot animation. Safe to enable."),
                    Settings::BIOS_SECTION_NAME, "PatchFastBoot", Settings::DEFAULT_FAST_BOOT_VALUE);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_FORWARD, "Fast Forward Boot"),
    FSUI_VSTR("Fast forwards through the early loading process when fast booting, saving time. Results "
              "may vary between games."),
    Settings::BIOS_SECTION_NAME, "FastForwardBoot", false,
    GetEffectiveBoolSetting(bsi, Settings::BIOS_SECTION_NAME, "PatchFastBoot", Settings::DEFAULT_FAST_BOOT_VALUE));
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_PF_MEMORY_CARD, "Fast Forward Memory Card Access"),
                    FSUI_VSTR("Fast forwards through memory card access, both loading and saving. Can reduce waiting "
                              "times in games that frequently access memory cards."),
                    Settings::MEMORY_CARDS_SECTION_NAME, "FastForwardAccess", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BARS_PROGRESS, "Fast Forward While Loading"),
                    FSUI_VSTR("Fast forwards when the game stops updating the screen while reading from the disc. "
                              "Does not apply to animated loading screens."),
                    Settings::INTERFACE_SECTION_NAME, "FastForwardLoading", false);

  MenuHeading(FSUI_VSTR("CPU Emulation"));

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_BOLT, "Execution Mode"),
                  FSUI_VSTR("Determines how the emulated CPU executes instructions."), Settings::CPU_SECTION_NAME,
                  "ExecutionMode", Settings::DEFAULT_CPU_EXECUTION_MODE, &Settings::ParseCPUExecutionMode,
                  &Settings::GetCPUExecutionModeName, &Settings::GetCPUExecutionModeDisplayName,
                  CPUExecutionMode::Count);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GAUGE_SIMPLE_HIGH, "Enable Overclocking"),
                    FSUI_VSTR("When this option is chosen, the clock speed set below will be used."),
                    Settings::CPU_SECTION_NAME, "OverclockEnable", false);

  DrawCPUOverclockSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GAUGE_SIMPLE_HIGH, "Overclocking Percentage"),
    FSUI_VSTR("Selects the percentage of the normal clock speed the emulated hardware will run at."),
    GetEffectiveBoolSetting(bsi, Settings::CPU_SECTION_NAME, "OverclockEnable", false));

  const bool is_interpreter =
    (Settings::ParseCPUExecutionMode(GetEffectiveTinyStringSetting(bsi, Settings::CPU_SECTION_NAME, "ExecutionMode"))
       .value_or(Settings::DEFAULT_CPU_EXECUTION_MODE) == CPUExecutionMode::Interpreter);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_MICROCHIP, "Enable Recompiler ICache"),
                    FSUI_VSTR("Makes games run closer to their console framerate, at a small cost to performance."),
                    Settings::CPU_SECTION_NAME, "RecompilerICache", false, !is_interpreter);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GAUGE_SIMPLE_HIGH, "Scale Idle Timeout"),
                    FSUI_VSTR("Stops games from timing out while waiting for vertical blank when overclocking."),
                    Settings::CPU_SECTION_NAME, "IdleTimeoutScale", true, !is_interpreter);

  MenuHeading(FSUI_VSTR("CD-ROM Emulation"));

  DrawIntListSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Read Speedup"),
    FSUI_VSTR(
      "Speeds up CD-ROM reads by the specified factor. May improve loading speeds in some games, and break others."),
    Settings::CDROM_SECTION_NAME, "ReadSpeedup", 1, Settings::GetCDROMSpeedupValues(),
    &Settings::GetCDROMReadSpeedupDisplayName);
  DrawIntListSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "Seek Speedup"),
    FSUI_VSTR(
      "Speeds up CD-ROM seeks by the specified factor. May improve loading speeds in some games, and break others."),
    Settings::CDROM_SECTION_NAME, "SeekSpeedup", 1, Settings::GetCDROMSpeedupValues(),
    &Settings::GetCDROMSeekSpeedupDisplayName);

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_DOWNLOAD, "Preload Images to RAM"),
    FSUI_VSTR("Loads the game image into RAM. Useful for network paths that may become unreliable during gameplay."),
    Settings::CDROM_SECTION_NAME, "LoadImageToRAM", false);
  if (!game_settings)
  {
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_VEST_PATCHES, "Apply Image Patches"),
      FSUI_VSTR("Automatically applies patches to disc images when they are present, currently only PPF is supported."),
      Settings::CDROM_SECTION_NAME, "LoadImagePatches", false);
    DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BAN, "Ignore Drive Subcode"),
                      FSUI_VSTR("Ignores the subchannel provided by the drive when using physical discs, instead "
                                "always generating subchannel data. Can improve read reliability on some drives."),
                      Settings::CDROM_SECTION_NAME, "IgnoreHostSubcode", false);
  }
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_LIST_OL, "Switch to Next Disc on Stop"),
                    FSUI_VSTR("Automatically switches to the next disc in the game when the game stops the CD-ROM "
                              "motor. Does not work for all games."),
                    Settings::CDROM_SECTION_NAME, "AutoDiscChange", false);

  EndMenuButtons();
}

void FullscreenUI::DrawSpeedSelectorSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                            const char* section, const char* key, float default_value,
                                            bool enabled /* = true */)
{
  const bool game_settings = IsEditingGameSettings(bsi);
  const std::optional<float> value =
    bsi->GetOptionalFloatValue(section, key, game_settings ? std::nullopt : std::optional<float>(default_value));
  const float effective_value = GetEffectiveFloatSetting(bsi, section, key, default_value);

  SmallString value_text;
  if (!value.has_value())
    value_text = FSUI_VSTR("Use Global Setting");
  else if (value.value() == 0.0f)
    value_text = FSUI_VSTR("Unlimited");
  else
    value_text.format("{:.0f}%", value.value() * 100.0f);

  static bool manual_input = false;
  static bool activate_manual_input = false;

  const bool pressed = MenuActionButton(title, summary, value_text, false, enabled);

  // use setting key to avoid id conflicts
  value_text.format("{}##{}-speed-selector", title, key);
  if (pressed)
  {
    OpenFixedPopupDialog(value_text);
    manual_input = false;
    activate_manual_input = false;
  }

  if (!IsFixedPopupDialogOpen(value_text) ||
      !BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                             LayoutScale(650.0f, 0.0f), LayoutScale(0.0, 250.0f)))
  {
    return;
  }

  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);
  TextAlignedMultiLine(0.0f, IMSTR_START_END(summary));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Default Value"));
  ImGui::PopFont();
  ImGui::SameLine();
  if (default_value == 0.0f)
    ImGui::TextUnformatted(FSUI_CSTR("Unlimited"));
  else
    ImGui::Text("%.0f%%", default_value * 100.0f);
  ImGui::PopFont();
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  ResetFocusHere();

  static constexpr int MIN_VALUE = 1;
  bool unlimited = (effective_value == 0.0f);
  int dlg_value = static_cast<int>(std::round((unlimited ? 1.0f : effective_value) * 100.0f));
  bool dlg_value_changed = false;

  char str_value[32];
  if (!value.has_value())
    StringUtil::Strlcpy(str_value, FSUI_VSTR("Global"), std::size(str_value));
  else if (unlimited)
    StringUtil::Strlcpy(str_value, FSUI_VSTR("N/A"), std::size(str_value));
  else
    fmt::format_to_n(str_value, std::size(str_value), "{}{}", dlg_value, manual_input ? "" : "%");

  if (manual_input)
  {
    ImGui::SetNextItemWidth(ImGui::GetCurrentWindow()->WorkRect.GetWidth());

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputText, false);
    if (InputTextWithSuffix("##value", "%", str_value, std::size(str_value),
                            ImGuiInputTextFlags_CharsDecimal |
                              (std::exchange(activate_manual_input, false) ? ImGuiInputTextFlags_AlwaysActivate :
                                                                             ImGuiInputTextFlags_None)))
    {
      dlg_value = std::max(MIN_VALUE, StringUtil::FromChars<int>(str_value).value_or(dlg_value));
      dlg_value_changed = true;
    }
    ImGui::PopItemFlag();
    HandleOnScreenKeyboard(OnScreenKeyboardMode::Numeric, false, false);
    ImGui::PopStyleVar(2);

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  }
  else if (!unlimited)
  {
    BeginHorizontalMenuButtons(4);
    HorizontalMenuButton(str_value, false);

    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
    if (HorizontalMenuButton(ICON_FA_CHEVRON_UP, !unlimited))
    {
      dlg_value++;
      dlg_value_changed = true;
    }
    if (HorizontalMenuButton(ICON_FA_CHEVRON_DOWN, !unlimited))
    {
      dlg_value = std::max(MIN_VALUE, dlg_value - 1);
      dlg_value_changed = true;
    }
    ImGui::PopItemFlag();
    if (HorizontalMenuButton(ICON_FA_KEYBOARD, !unlimited))
    {
      manual_input = true;
      activate_manual_input = true;
      QueueResetFocus(FocusResetType::Other);
    }

    EndHorizontalMenuButtons(10.0f);
  }

  BeginMenuButtons();
  if (ToggleButton(FSUI_VSTR("Unlimited"), {}, &unlimited))
  {
    dlg_value = unlimited ? 0 : 100;
    dlg_value_changed = true;
  }
  EndMenuButtons();
  ImGui::Dummy(ImVec2(0.0f, LayoutScale(10.0f)));

  if (dlg_value_changed)
  {
    bsi->SetFloatValue(section, key, static_cast<float>(dlg_value) / 100.0f);
    SetSettingsChanged(bsi);
  }

  BeginHorizontalMenuButtons(2);

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_ARROW_ROTATE_LEFT, "Reset")))
  {
    bsi->DeleteValue(section, key);
    SetSettingsChanged(bsi);
  }

  if (HorizontalMenuButton(FSUI_VSTR("OK")))
    CloseFixedPopupDialog();
  EndHorizontalMenuButtons();

  EndFixedPopupDialog();
}

void FullscreenUI::DrawCPUOverclockSetting(SettingsInterface* bsi, std::string_view title, std::string_view summary,
                                           bool enabled /* = true */)
{
  // I hate having a function for this, but thankfully it'll disappear with the FullscreenUI rewrite.
  static constexpr int STEP_VALUE = 10;
  static constexpr int DEFAULT_VALUE = 100;

  const bool game_settings = IsEditingGameSettings(bsi);
  const bool has_value = !game_settings || bsi->ContainsValue(Settings::CPU_SECTION_NAME, "OverclockNumerator") ||
                         bsi->ContainsValue(Settings::CPU_SECTION_NAME, "OverclockDenominator");
  const u32 effective_value = Settings::CPUOverclockFractionToPercent(
    GetEffectiveUIntSetting(bsi, Settings::CPU_SECTION_NAME, "OverclockNumerator", 1),
    GetEffectiveUIntSetting(bsi, Settings::CPU_SECTION_NAME, "OverclockDenominator", 1));

  TinyString sstr;
  if (has_value)
    sstr.format("{}%", effective_value);
  else
    sstr = FSUI_VSTR("Use Global Setting");

  static bool manual_input = false;
  static bool activate_manual_input = false;

  const bool pressed = MenuActionButton(title, summary, sstr, false, enabled);

  sstr.format("{}##cpu-overclock", title);
  if (pressed)
  {
    OpenFixedPopupDialog(sstr);
    manual_input = false;
    activate_manual_input = false;
  }

  if (!IsFixedPopupDialogOpen(sstr) ||
      !BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                             LayoutScale(650.0f, 0.0f), LayoutScale(0.0, 250.0f)))
  {
    return;
  }

  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);
  TextAlignedMultiLine(0.0f, IMSTR_START_END(summary));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Value Range"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::Text("%u%% - %u%%", Settings::MIN_CPU_OVERCLOCK_PERCENT, Settings::MAX_CPU_OVERCLOCK_PERCENT);
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
  ImGui::Text("%s: ", FSUI_CSTR("Default Value"));
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::Text("%d%%", DEFAULT_VALUE);
  ImGui::PopFont();
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  ResetFocusHere();

  u32 dlg_value = effective_value;
  bool dlg_value_changed = false;

  char str_value[32];
  *fmt::format_to_n(str_value, std::size(str_value) - 1, "{}{}", dlg_value, manual_input ? "" : "%").out = '\0';

  if (manual_input)
  {
    BeginMenuButtons();

    ImGui::SetNextItemWidth(ImGui::GetCurrentWindow()->WorkRect.GetWidth());

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputText, false);
    if (InputTextWithSuffix("##value", "%", str_value, std::size(str_value),
                            ImGuiInputTextFlags_CharsDecimal |
                              (std::exchange(activate_manual_input, false) ? ImGuiInputTextFlags_AlwaysActivate :
                                                                             ImGuiInputTextFlags_None)))
    {
      dlg_value = StringUtil::FromChars<u32>(str_value).value_or(dlg_value);
      dlg_value_changed = true;
    }
    ImGui::PopItemFlag();
    HandleOnScreenKeyboard(OnScreenKeyboardMode::Numeric, false, false);
    ImGui::PopStyleVar(2);

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  }
  else
  {
    BeginHorizontalMenuButtons(5);
    HorizontalMenuButton(str_value, false);

    int step = 0;
    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
    if (HorizontalMenuButton(ICON_FA_CHEVRON_UP))
      step = STEP_VALUE;
    if (HorizontalMenuButton(ICON_FA_CHEVRON_DOWN))
      step = -STEP_VALUE;
    ImGui::PopItemFlag();
    if (HorizontalMenuButton(ICON_FA_KEYBOARD))
    {
      manual_input = true;
      activate_manual_input = true;
      QueueResetFocus(FocusResetType::Other);
    }
    if (HorizontalMenuButton(ICON_FA_ARROW_ROTATE_LEFT))
    {
      bsi->DeleteValue(Settings::CPU_SECTION_NAME, "OverclockNumerator");
      bsi->DeleteValue(Settings::CPU_SECTION_NAME, "OverclockDenominator");
      SetSettingsChanged(bsi);
    }

    EndHorizontalMenuButtons(10.0f);

    if (step != 0)
    {
      dlg_value += step;
      dlg_value_changed = true;
    }

    BeginMenuButtons();
  }

  if (dlg_value_changed)
  {
    dlg_value = std::clamp(dlg_value, Settings::MIN_CPU_OVERCLOCK_PERCENT, Settings::MAX_CPU_OVERCLOCK_PERCENT);
    u32 new_numerator, new_denominator;
    Settings::CPUOverclockPercentToFraction(dlg_value, &new_numerator, &new_denominator);
    bsi->SetUIntValue(Settings::CPU_SECTION_NAME, "OverclockNumerator", new_numerator);
    bsi->SetUIntValue(Settings::CPU_SECTION_NAME, "OverclockDenominator", new_denominator);
    SetSettingsChanged(bsi);
  }

  if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
    CloseFixedPopupDialog();
  EndMenuButtons();

  EndFixedPopupDialog();
}

void FullscreenUI::DrawEmulationSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  BeginMenuButtons();
  ResetFocusHere();

  MenuHeading(FSUI_VSTR("Speed Control"));
  DrawSpeedSelectorSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GAUGE, "Emulation Speed"),
    FSUI_VSTR("Sets the target emulation speed. It is not guaranteed that this speed will be reached on all systems."),
    Settings::INTERFACE_SECTION_NAME, "EmulationSpeed", 1.0f);
  DrawSpeedSelectorSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_FORWARD, "Fast Forward Speed"),
    FSUI_VSTR("Sets the fast forward speed. It is not guaranteed that this speed will be reached on all systems."),
    Settings::INTERFACE_SECTION_NAME, "FastForwardSpeed", 0.0f);
  DrawSpeedSelectorSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_BOLT, "Turbo Speed"),
    FSUI_VSTR("Sets the turbo speed. It is not guaranteed that this speed will be reached on all systems."),
    Settings::INTERFACE_SECTION_NAME, "TurboSpeed", 0.0f);

  MenuHeading(FSUI_VSTR("Latency Control"));
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_TV, "Vertical Sync (VSync)"),
                    FSUI_VSTR("Waits for your display to refresh before showing each frame, which stops tearing. "
                              "Leave this on with GSync/FreeSync displays too."),
                    Settings::DISPLAY_SECTION_NAME, "VSync", false);

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_LIGHTBULB, "Sync To Host Refresh Rate"),
    FSUI_VSTR("Runs the game very slightly faster or slower to match your display's refresh rate when VSync is on. "
              "Turn this off with GSync/FreeSync displays."),
    Settings::INTERFACE_SECTION_NAME, "SyncToHostRefreshRate", false);

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GAUGE_SIMPLE_HIGH, "Optimal Frame Pacing"),
    FSUI_VSTR("Shows every frame the game draws, evenly spaced. Only turn this off if your computer can't keep the "
              "game at full speed, and you're getting stuttering or crackling sound."),
    Settings::DISPLAY_SECTION_NAME, "OptimalFramePacing", Settings::DEFAULT_OPTIMAL_FRAME_PACING);

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_CHARGING_STATION, "Skip Duplicate Frame Display"),
    FSUI_VSTR("Skips the presentation/display of frames that are not unique. Can result in worse frame pacing."),
    Settings::DISPLAY_SECTION_NAME, "SkipPresentingDuplicateFrames", false);

  const bool optimal_frame_pacing_active = GetEffectiveBoolSetting(
    bsi, Settings::DISPLAY_SECTION_NAME, "OptimalFramePacing", Settings::DEFAULT_OPTIMAL_FRAME_PACING);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_STOPWATCH_20, "Reduce Input Latency"),
    FSUI_VSTR("Reduces input latency by delaying the start of frame until closer to the presentation time."),
    Settings::DISPLAY_SECTION_NAME, "PreFrameSleep", false, optimal_frame_pacing_active);

  const bool pre_frame_sleep_active =
    (optimal_frame_pacing_active &&
     GetEffectiveBoolSetting(bsi, Settings::DISPLAY_SECTION_NAME, "PreFrameSleep", false));
  if (pre_frame_sleep_active)
  {
    DrawFloatSpinBoxSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_HOURGLASS, "Frame Time Buffer"),
      FSUI_VSTR("Specifies the amount of buffer time added, which reduces the additional sleep time introduced."),
      Settings::DISPLAY_SECTION_NAME, "PreFrameSleepBuffer", Settings::DEFAULT_DISPLAY_PRE_FRAME_SLEEP_BUFFER, 0.0f,
      20.0f, 0.1f, 1.0f, FSUI_CSTR("%.1f ms"), pre_frame_sleep_active);
  }

  MenuHeading(FSUI_VSTR("Rewind"));

  const s32 runahead_frames = GetEffectiveIntSetting(bsi, Settings::INTERFACE_SECTION_NAME, "RunaheadFrameCount", 0);
  const bool runahead_enabled = (runahead_frames > 0);
  const bool rewind_enabled = GetEffectiveBoolSetting(bsi, Settings::INTERFACE_SECTION_NAME, "RewindEnable", false);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BACKWARD, "Enable Rewinding"),
                    FSUI_VSTR("Saves state periodically so you can rewind any mistakes while playing."),
                    Settings::INTERFACE_SECTION_NAME, "RewindEnable", false);

  DrawFloatSpinBoxSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_FLOPPY_DISK, "Rewind Save Frequency"),
    FSUI_VSTR("How often a rewind state will be created. Higher frequencies have greater system requirements."),
    Settings::INTERFACE_SECTION_NAME, "RewindFrequency", 10.0f, 0.0f, 3600.0f, 0.1f, 1.0f, FSUI_CSTR("%.2f Seconds"),
    rewind_enabled);
  DrawIntSpinBoxSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_WHISKEY_GLASS, "Rewind Buffer Size"),
    FSUI_VSTR("How much memory will be reserved for rewind states. Determines how far back you can rewind."),
    Settings::INTERFACE_SECTION_NAME, "RewindBufferSizeMB", Settings::DEFAULT_REWIND_BUFFER_SIZE_MB, 16, 16384, 16,
    FSUI_CSTR("%d MB"), rewind_enabled);

  TinyString rewind_summary;
  if (rewind_enabled)
  {
    const float rewind_frequency = GetEffectiveFloatSetting(bsi, Settings::INTERFACE_SECTION_NAME, "RewindFrequency",
                                                            Settings::DEFAULT_REWIND_SAVE_FREQUENCY);
    const u32 rewind_buffer_size_mb = GetEffectiveUIntSetting(
      bsi, Settings::INTERFACE_SECTION_NAME, "RewindBufferSizeMB", Settings::DEFAULT_REWIND_BUFFER_SIZE_MB);
    const u32 rewind_slots =
      System::GetRewindSlotCountForBufferSize(rewind_buffer_size_mb, s_settings_locals.rewind_slot_size);
    const float duration =
      ((rewind_frequency <= std::numeric_limits<float>::epsilon()) ? (1.0f / 60.0f) : rewind_frequency) *
      static_cast<float>(rewind_slots);

    if (rewind_slots > 0)
    {
      rewind_summary.format(
        FSUI_FSTR("A {0} MB rewind buffer holds {1} states, allowing you to rewind up to {2:.2f} seconds."),
        rewind_buffer_size_mb, rewind_slots, duration);
    }
    else if (s_settings_locals.rewind_slot_size > 0)
    {
      rewind_summary = FSUI_VSTR("The rewind buffer is too small to hold a single state.");
    }
  }
  else
  {
    rewind_summary = FSUI_VSTR("Rewind is not enabled. Please note that enabling rewind may significantly increase "
                               "system requirements.");
  }

  MenuButtonWithoutSummary(rewind_summary, false);

  MenuHeading(FSUI_VSTR("Runahead"));

  DrawIntSpinBoxSetting(bsi, FSUI_ICONVSTR(ICON_FA_PERSON_RUNNING, "Runahead"),
                        FSUI_VSTR("Simulates the system ahead of time and rolls back/replays to reduce input lag. Very "
                                  "high system requirements."),
                        Settings::INTERFACE_SECTION_NAME, "RunaheadFrameCount", 0, 0, Settings::MAX_RUNAHEAD_FRAMES, 1,
                        [](const void*, int value) {
                          return (value == 0) ?
                                   SmallString(FSUI_VSTR("Disabled")) :
                                   TRANSLATE_PLURAL_SSTR("FullscreenUI", "%n Frames", "Runahead frame count", value);
                        });

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_PF_ANALOG_ANY, "Runahead for Analog Input"),
    FSUI_VSTR("Activates runahead when analog input changes, which significantly increases system requirements."),
    Settings::INTERFACE_SECTION_NAME, "RunaheadForAnalogInput", false, runahead_enabled);

  EndMenuButtons();
}

void FullscreenUI::CopyGlobalControllerSettingsToGame()
{
  SettingsInterface* dsi = GetEditingSettingsInterface(true);
  SettingsInterface* ssi = GetEditingSettingsInterface(false);

  InputManager::CopyConfiguration(dsi, *ssi, true, false, true, false);
  SetSettingsChanged(dsi);

  ShowToast(OSDMessageType::Quick, {}, FSUI_STR("Per-game controller configuration initialized with global settings."));
}

void FullscreenUI::DoLoadInputProfile()
{
  std::vector<std::string> profiles = InputManager::GetInputProfileNames();
  if (profiles.empty())
  {
    ShowToast(OSDMessageType::Quick, {}, FSUI_STR("No controller presets available."));
    return;
  }

  ChoiceDialogOptions coptions;
  coptions.reserve(profiles.size());
  for (std::string& name : profiles)
    coptions.emplace_back(std::move(name), false);
  OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Load Preset"), false, std::move(coptions),
                   [](s32 index, const std::string& title, bool checked) {
                     if (index < 0)
                       return;

                     INISettingsInterface ssi(System::GetInputProfilePath(title));
                     if (!ssi.Load())
                     {
                       ShowToast(OSDMessageType::Info, {}, fmt::format(FSUI_FSTR("Failed to load '{}'."), title));
                       return;
                     }

                     const auto lock = Core::GetSettingsLock();
                     SettingsInterface* dsi = GetEditingSettingsInterface();
                     const bool copy_hotkey_bindings =
                       ssi.GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileHotkeyBindings", false);
                     const bool copy_sources =
                       ssi.GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileInputSources", false);
                     InputManager::CopyConfiguration(dsi, ssi, true, copy_sources, true, copy_hotkey_bindings);
                     SetSettingsChanged(dsi);
                     ShowToast(OSDMessageType::Quick, {},
                               fmt::format(FSUI_FSTR("Controller preset '{}' loaded."), title));
                   });
}

void FullscreenUI::DoSaveInputProfile(const std::string& name)
{
  INISettingsInterface dsi(System::GetInputProfilePath(name));

  const auto lock = Core::GetSettingsLock();
  SettingsInterface* ssi = GetEditingSettingsInterface();
  InputManager::CopyConfiguration(&dsi, *ssi, true, false, true, false);
  if (dsi.Save(nullptr, Settings::GetSectionSaveOrder()))
    ShowToast(OSDMessageType::Quick, {}, fmt::format(FSUI_FSTR("Controller preset '{}' saved."), name));
  else
    ShowToast(OSDMessageType::Info, {}, fmt::format(FSUI_FSTR("Failed to save controller preset '{}'."), name));
}

void FullscreenUI::DoSaveNewInputProfile()
{
  OpenInputStringDialog(FSUI_ICONSTR(ICON_FA_FLOPPY_DISK, "Save Controller Preset"),
                        FSUI_STR("Enter the name of the controller preset you wish to create."), std::string(),
                        FSUI_ICONSTR(ICON_FA_FOLDER_PLUS, "Create"), std::string(), [](std::string title) {
                          if (!title.empty())
                            DoSaveInputProfile(title);
                        });
}

void FullscreenUI::DoSaveInputProfile()
{
  std::vector<std::string> profiles = InputManager::GetInputProfileNames();
  if (profiles.empty())
  {
    DoSaveNewInputProfile();
    return;
  }

  ChoiceDialogOptions coptions;
  coptions.reserve(profiles.size() + 1);
  coptions.emplace_back(FSUI_STR("Create New..."), false);
  for (std::string& name : profiles)
    coptions.emplace_back(std::move(name), false);
  OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_FLOPPY_DISK, "Save Preset"), false, std::move(coptions),
                   [](s32 index, const std::string& title, bool checked) {
                     if (index < 0)
                       return;

                     if (index > 0)
                       DoSaveInputProfile(title);
                     else
                       DoSaveNewInputProfile();
                   });
}

void FullscreenUI::BeginResetControllerSettings()
{
  OpenConfirmMessageDialog(ICON_EMOJI_WARNING, FSUI_STR("Reset Controller Settings"),
                           FSUI_STR("Are you sure you want to restore the default controller configuration?\n\nAll "
                                    "bindings and configuration will be lost. You cannot undo this action."),
                           [](bool result) {
                             if (!result)
                               return;

                             Core::SetDefaultSettings(false, false, true, true);
                             ShowToast(OSDMessageType::Quick, {}, FSUI_STR("Controller settings reset to default."));
                           });
}

MultitapMode FullscreenUI::GetEffectiveMultitapMode(SettingsInterface* bsi)
{
  return Settings::ParseMultitapModeName(
           bsi->GetTinyStringValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode").c_str())
    .value_or(Settings::DEFAULT_MULTITAP_MODE);
}

void FullscreenUI::DrawControllerSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface();
  const bool game_settings = IsEditingGameSettings(bsi);
  const bool empty_game_settings = (game_settings && !bsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME,
                                                                        "UseGameSettingsForController", false));
  const bool show_input_sources =
    (!game_settings || (!empty_game_settings &&
                        bsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileInputSources", false)));
  const bool show_hotkeys =
    (!game_settings || (!empty_game_settings &&
                        bsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileHotkeyBindings", false)));

  BeginInnerSplitWindow();

  BeginSplitWindowSidebar(0.25f);

  if (SplitWindowSidebarItem(FSUI_ICONVSTR(ICON_FA_GEARS, "Global Settings"),
                             (s_settings_locals.selected_controller_port == -1)))
  {
    BeginTransition(DEFAULT_TRANSITION_TIME, []() {
      s_settings_locals.selected_controller_port = -1;
      FullscreenUI::FocusSplitWindowContent();
    });
  }

  // load mtap settings
  const MultitapMode mtap_mode = GetEffectiveMultitapMode(bsi);
  const std::array<bool, 2> mtap_enabled = Controller::GetMultitapEnabledPorts(mtap_mode);

  if (!empty_game_settings)
  {
    // create the ports
    for (const u32 global_slot : Controller::PortDisplayOrder)
    {
      const auto [mtap_port, mtap_slot] = Controller::ConvertPadToPortAndSlot(global_slot);
      const bool is_mtap_port = Controller::PortAndSlotIsMultitap(mtap_port, mtap_slot);
      if (is_mtap_port && !mtap_enabled[mtap_port])
        continue;

      const TinyString type =
        bsi->GetTinyStringValue(Controller::GetSettingsSection(global_slot).c_str(), "Type",
                                Controller::GetControllerInfo(Settings::GetDefaultControllerType(global_slot)).name);
      const ControllerInfo* ci = Controller::GetControllerInfo(type);

      if (SplitWindowSidebarItem(TinyString::from_format(
                                   fmt::runtime(FSUI_ICONVSTR(ci ? ci->icon_name : ICON_FA_PLUG, "Controller Port {}")),
                                   Controller::GetPortDisplayName(mtap_port, mtap_slot, mtap_enabled[mtap_port])),
                                 ci->GetDisplayName(),
                                 (s_settings_locals.selected_controller_port == static_cast<s8>(global_slot))))
      {
        BeginTransition(DEFAULT_TRANSITION_TIME, [global_slot]() {
          s_settings_locals.selected_controller_port = static_cast<s8>(global_slot);
          FullscreenUI::FocusSplitWindowContent();
        });
      }
    }
  }

  if (show_hotkeys && SplitWindowSidebarItem(FSUI_ICONVSTR(ICON_PF_KEYBOARD_ALT, "Hotkeys"),
                                             (s_settings_locals.selected_controller_port == -2)))
  {
    BeginTransition(DEFAULT_TRANSITION_TIME, []() {
      s_settings_locals.selected_controller_port = -2;
      FullscreenUI::FocusSplitWindowContent();
    });
  }

  EndSplitWindowSidebar();

  BeginSplitWindowContent(false);

  BeginMenuButtons();

  static constexpr auto content_done = []() {
    EndMenuButtons();
    EndSplitWindowContent();
    EndInnerSplitWindow();
  };

  if (s_settings_locals.selected_controller_port == -1)
  {
    MenuHeading(FSUI_VSTR("Configuration"));
    ResetSplitWindowContentFocusHere();

    if (game_settings)
    {
      if (DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GEARS, "Per-Game Configuration"),
                            FSUI_VSTR("Uses game-specific settings for controllers for this game."),
                            Settings::CONTROLLER_PORTS_SECTION_NAME, "UseGameSettingsForController", false, true,
                            false))
      {
        // did we just enable per-game for the first time?
        if (bsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseGameSettingsForController", false) &&
            !bsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "GameSettingsInitialized", false))
        {
          bsi->SetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "GameSettingsInitialized", true);
          CopyGlobalControllerSettingsToGame();
        }
      }

      if (empty_game_settings)
      {
        // nothing to edit..
        content_done();
        return;
      }

      DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_KEY, "Use Per-Game Input Sources"),
        FSUI_VSTR(
          "Uses game-specific configuration for input sources. If disabled, the global configuration will be used."),
        Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileInputSources", false, true, false);
      DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_KEY, "Use Per-Game Hotkeys"),
        FSUI_VSTR("Uses game-specific configuration for hotkeys. If disabled, global hotkeys will be used."),
        Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileHotkeyBindings", false, true, false);

      if (MenuButton(FSUI_ICONVSTR(ICON_FA_COPY, "Copy Global Settings"),
                     FSUI_VSTR("Copies the global controller configuration to this game.")))
      {
        CopyGlobalControllerSettingsToGame();
      }
    }
    else
    {
      if (MenuButton(FSUI_ICONVSTR(ICON_FA_DUMPSTER_FIRE, "Reset Settings"),
                     FSUI_VSTR("Resets all configuration to defaults (including bindings).")))
      {
        BeginResetControllerSettings();
      }
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Load Preset"),
                   FSUI_VSTR("Replaces these settings with a previously saved controller preset.")))
    {
      DoLoadInputProfile();
    }
    if (MenuButton(FSUI_ICONVSTR(ICON_FA_FLOPPY_DISK, "Save Preset"),
                   FSUI_VSTR("Stores the current settings to a controller preset.")))
    {
      DoSaveInputProfile();
    }

    if (show_input_sources)
    {
      MenuHeading(FSUI_VSTR("Input Sources"));

      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GEAR, "Enable SDL Input Source"),
                        FSUI_VSTR("The SDL input source supports most controllers."),
                        InputManager::SOURCES_CONFIG_SECTION, "SDL", true, true, false);

      const bool sdl_enabled = bsi->GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDL", true);
      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_WIFI, "SDL DualShock 4 / DualSense Enhanced Mode"),
                        FSUI_VSTR("Provides vibration and LED control support over Bluetooth."),
                        InputManager::SOURCES_CONFIG_SECTION, "SDLControllerEnhancedMode", false, sdl_enabled, false);
      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_LIGHTBULB, "SDL DualSense Player LED"),
                        FSUI_VSTR("Enable/Disable the Player LED on DualSense controllers."),
                        InputManager::SOURCES_CONFIG_SECTION, "SDLPS5PlayerLED", false, sdl_enabled, false);
      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_PLUG, "SDL Persistent Device Identifiers"),
                        FSUI_VSTR("Saves supported controllers by serial or device identity so bindings survive port "
                                  "and connection-order changes when possible."),
                        InputManager::SOURCES_CONFIG_SECTION, "SDLUsePersistentDeviceIdentifiers", true, sdl_enabled,
                        false);
#ifdef _WIN32
      DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_GEAR, "Enable XInput Input Source"),
        FSUI_VSTR("Support for controllers that use the XInput protocol. XInput should only be used if you "
                  "are using a XInput wrapper library."),
        InputManager::SOURCES_CONFIG_SECTION, "XInput", false);
#endif
    }

    MenuHeading(FSUI_VSTR("Multitap"));
    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_SITEMAP, "Multitap Mode"),
                    FSUI_VSTR("Enables an additional three controller slots on each port. Not supported in all games."),
                    Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode", Settings::DEFAULT_MULTITAP_MODE,
                    &Settings::ParseMultitapModeName, &Settings::GetMultitapModeName,
                    &Settings::GetMultitapModeDisplayName, MultitapMode::Count);
  }
  else if (s_settings_locals.selected_controller_port == -2)
  {
    ResetSplitWindowContentFocusHere();

    const HotkeyInfo* last_category = nullptr;
    for (const HotkeyInfo* hotkey : s_settings_locals.hotkey_list_cache)
    {
      if (!last_category || std::strcmp(hotkey->category, last_category->category) != 0)
      {
        MenuHeading(Host::TranslateToStringView("Hotkeys", hotkey->category));
        last_category = hotkey;
      }

      DrawInputBindingButton(bsi, InputBindingType::Button, Settings::HOTKEYS_SECTION_NAME, hotkey->name,
                             Host::TranslateToStringView("Hotkeys", hotkey->display_name), std::string_view(), false);
    }
  }
  else
  {
    // create the ports
    const u32 global_slot = static_cast<u32>(s_settings_locals.selected_controller_port);
    const auto [mtap_port, mtap_slot] = Controller::ConvertPadToPortAndSlot(global_slot);
    const bool is_mtap_port = Controller::PortAndSlotIsMultitap(mtap_port, mtap_slot);
    if (is_mtap_port && !mtap_enabled[mtap_port])
    {
      content_done();
      return;
    }

    ImGui::PushID(TinyString::from_format("port_{}", global_slot));

    MenuHeading(FSUI_VSTR("Controller Type"));

    ResetSplitWindowContentFocusHere();

    const TinyString section(Controller::GetSettingsSection(global_slot));
    const TinyString type = bsi->GetTinyStringValue(
      section.c_str(), "Type", Controller::GetControllerInfo(Settings::GetDefaultControllerType(global_slot)).name);
    const ControllerInfo* ci = Controller::GetControllerInfo(type);
    TinyString value;
    if (ci && ci->icon_name)
      value.format("{} {}", ci->icon_name, ci->GetDisplayName());
    else if (ci)
      value = ci->GetDisplayName();
    else
      value = FSUI_VSTR("Unknown");

    if (MenuActionButton(
          TinyString::from_format("{}##type{}", FSUI_ICONVSTR(ICON_FA_GAMEPAD, "Controller Type"), global_slot),
          FSUI_VSTR("Selects the type of emulated controller for this port."), value))
    {
      const auto& infos = Controller::GetControllerInfoList();
      ChoiceDialogOptions options;
      options.reserve(infos.size());
      for (const ControllerInfo* it : infos)
      {
        if (it->icon_name)
          options.emplace_back(fmt::format("{} {}", it->icon_name, it->GetDisplayName()), type == it->name);
        else
          options.emplace_back(it->GetDisplayName(), type == it->name);
      }

      OpenChoiceDialog(TinyString::from_format(FSUI_FSTR("Port {} Controller Type"), global_slot + 1), false,
                       std::move(options),
                       [game_settings, section, infos](s32 index, const std::string& title, bool checked) {
                         if (index < 0)
                           return;

                         const auto lock = Core::GetSettingsLock();
                         SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                         bsi->SetStringValue(section.c_str(), "Type", infos[index]->name);
                         SetSettingsChanged(bsi);
                       });
    }

    if (!ci || ci->bindings.empty())
    {
      ImGui::PopID();
      content_done();
      return;
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_WAND_MAGIC_SPARKLES, "Automatic Mapping"),
                   FSUI_VSTR("Attempts to map the selected port to a chosen controller.")))
    {
      StartAutomaticBindingForPort(global_slot);
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_LIST_OL, "Bind All Buttons"),
                   FSUI_VSTR("Asks for each button and axis of this controller in turn.")))
    {
      PushDialog<InputBindingDialog>()->StartBindAll(bsi, section, ci);
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_TRASH, "Clear Mappings"),
                   FSUI_VSTR("Removes all bindings for this controller port.")))
    {
      StartClearBindingsForPort(global_slot);
    }

    if (ci->image_name)
    {
      const ImVec2 image_size =
        GSVectorToImVec2(GSVector2(static_cast<float>(MenuButtonBounds::CalcAvailWidth()), LayoutScale(200.0f)));
      ImGui::Image(GetCachedTexture(ci->image_name, image_size), image_size);
    }

    MenuHeading(FSUI_ICONVSTR(ICON_FA_MICROCHIP, "Bindings"));

    for (const ControllerBindingInfo& bi : ci->bindings)
    {
      DrawInputBindingButton(bsi, bi.type, section.c_str(), bi.name, ci->GetBindingDisplayName(bi),
                             bi.icon_name ? std::string_view(bi.icon_name) : std::string_view(), true);
    }

    if (!ci->settings.empty())
    {
      MenuHeading(FSUI_ICONVSTR(ICON_FA_SLIDERS, "Settings"));

      for (const InputSettingInfo& si : ci->settings)
      {
        TinyString title;
        title.format(ICON_FA_GEAR "  {}", Host::TranslateToStringView(ci->name, si.display_name));
        std::string_view description = Host::TranslateToStringView(ci->name, si.description);
        switch (si.type)
        {
          case InputSettingInfo::Type::Boolean:
          {
            DrawToggleSetting(bsi, title, description, section.c_str(), si.name, si.BooleanDefaultValue(), true, false);
          }
          break;

          case InputSettingInfo::Type::Integer:
          {
            DrawIntSpinBoxSetting(bsi, title, description, section.c_str(), si.name, si.IntegerDefaultValue(),
                                  si.IntegerMinValue(), si.IntegerMaxValue(), si.IntegerStepValue(), si.format, true);
          }
          break;

          case InputSettingInfo::Type::IntegerList:
          {
            size_t option_count = 0;
            if (si.options)
            {
              while (si.options[option_count])
                option_count++;
            }

            DrawIntListSetting(bsi, title, description, section.c_str(), si.name, si.IntegerDefaultValue(),
                               std::span<const char* const>(si.options, option_count), true, si.IntegerMinValue(), true,
                               ci->name);
          }
          break;

          case InputSettingInfo::Type::Float:
          {
            DrawFloatSpinBoxSetting(bsi, title, description, section.c_str(), si.name, si.FloatDefaultValue(),
                                    si.FloatMinValue(), si.FloatMaxValue(), si.FloatStepValue(), si.multiplier,
                                    si.format, true);
          }
          break;

          default:
            break;
        }
      }
    }

    for (u32 macro_index = 0; macro_index < InputManager::NUM_MACRO_BUTTONS_PER_CONTROLLER; macro_index++)
    {
      ImGui::PushID(TinyString::from_format("macro_{}", macro_index));

      MenuHeading(
        SmallString::from_format(fmt::runtime(FSUI_ICONVSTR(ICON_PF_EMPTY_KEYCAP, "Macro {}")), macro_index + 1));

      DrawInputBindingButton(bsi, InputBindingType::Macro, section.c_str(),
                             TinyString::from_format("Macro{}", macro_index + 1), FSUI_CSTR("Trigger"),
                             std::string_view(), true);

      // Summarized without parsing the sequence, since this is drawn every frame. Macros from before sequences were
      // added are shown converted, and loop.
      std::string_view sequence =
        bsi->GetStringViewValue(section.c_str(), TinyString::from_format("Macro{}Sequence", macro_index + 1));
      const bool legacy = sequence.empty();
      if (legacy)
        sequence = bsi->GetStringViewValue(section.c_str(), TinyString::from_format("Macro{}Binds", macro_index + 1));

      const u32 num_binds = static_cast<u32>(std::ranges::count_if(ci->bindings, [sequence, legacy](const auto& bi) {
        return MacroSequenceContainsBind(sequence, legacy ? '&' : ' ', bi.name);
      }));
      bool loop = (legacy && num_binds > 0) ||
                  bsi->GetBoolValue(section.c_str(), TinyString::from_format("Macro{}Loop", macro_index + 1), false);

      if (MenuButtonWithValue(FSUI_ICONVSTR(ICON_FA_LIST_OL, "Sequence"),
                              FSUI_VSTR("The inputs this macro plays, recorded or set up from a single button."),
                              (num_binds > 0) ?
                                TRANSLATE_PLURAL_SSTR("FullscreenUI", "%n button(s)", "", num_binds).view() :
                                FSUI_VSTR("Not Configured")))
      {
        PushDialog<MacroDialog>()->Open(bsi, section, macro_index, ci);
      }

      if (ToggleButton(FSUI_ICONVSTR(ICON_FA_REPEAT, "Loop While Active"),
                       FSUI_VSTR("Repeats the sequence while the macro is active, instead of playing it once for each "
                                 "press. The current repeat is always finished."),
                       &loop, num_binds > 0))
      {
        bool old_loop;
        const std::vector<InputManager::MacroSequenceAction> actions =
          LoadMacroSequence(bsi, section.c_str(), macro_index, ci, &old_loop);
        SaveMacroSequence(bsi, section.c_str(), macro_index, ci, actions, loop);
      }

      DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GAMEPAD, "Press To Toggle"),
                        FSUI_VSTR("Toggles the macro when the button is pressed, instead of held."), section.c_str(),
                        TinyString::from_format("Macro{}Toggle", macro_index + 1), false, loop, false);

      DrawFloatSpinBoxSetting(bsi, FSUI_ICONVSTR(ICON_FA_SKULL, "Deadzone"),
                              FSUI_VSTR("Determines how much button pressure is ignored before activating the macro."),
                              section, TinyString::from_format("Macro{}Deadzone", macro_index + 1).c_str(), 0.0f, 0.00f,
                              1.0f, 0.01f, 100.0f, "%.0f%%");

      ImGui::PopID();
    }

    ImGui::PopID();
  }

  content_done();
}

void FullscreenUI::DrawMemoryCardSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  BeginMenuButtons();
  ResetFocusHere();

  const MultitapMode mtap_mode = GetEffectiveMultitapMode(bsi);
  const auto mtap_enabled = Controller::GetMultitapEnabledPorts(mtap_mode);
  TinyString skey;
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    if (Controller::PadIsMultitapSlot(i))
    {
      const auto [port, slot] = Controller::ConvertPadToPortAndSlot(i);
      if (!mtap_enabled[port])
        continue;
    }

    MenuHeading(
      TinyString::from_format(FSUI_FSTR("Memory Card Port {}"), Controller::GetPortDisplayName(i, mtap_mode)));

    const MemoryCardType default_type =
      (i == 0) ? Settings::DEFAULT_MEMORY_CARD_1_TYPE : Settings::DEFAULT_MEMORY_CARD_2_TYPE;
    skey.format("Card{}Type", i + 1);
    DrawEnumSetting(
      bsi, TinyString::from_format(fmt::runtime(FSUI_ICONVSTR(ICON_PF_MEMORY_CARD, "Memory Card {} Type")), i + 1),
      SmallString::from_format(FSUI_FSTR("Sets which sort of memory card image will be used for slot {}."), i + 1),
      Settings::MEMORY_CARDS_SECTION_NAME, skey, default_type, &Settings::ParseMemoryCardTypeName,
      &Settings::GetMemoryCardTypeName, &Settings::GetMemoryCardTypeDisplayName, MemoryCardType::Count);

    const MemoryCardType effective_type =
      Settings::ParseMemoryCardTypeName(GetEffectiveTinyStringSetting(bsi, Settings::MEMORY_CARDS_SECTION_NAME, skey,
                                                                      Settings::GetMemoryCardTypeName(default_type))
                                          .c_str())
        .value_or(default_type);
    const bool is_shared = (effective_type == MemoryCardType::Shared);
    skey.format("Card{}Path", i + 1);
    std::optional<SmallString> path_value = bsi->GetOptionalSmallStringValue(
      Settings::MEMORY_CARDS_SECTION_NAME, skey,
      IsEditingGameSettings(bsi) ? std::nullopt : std::make_optional(Settings::GetDefaultSharedMemoryCardName(i)));

    TinyString title;
    title.format("{}##card_name_{}", FSUI_ICONVSTR(ICON_FA_FILE, "Shared Card Name"), i);
    if (MenuActionButton(title, FSUI_VSTR("The selected memory card image will be used in shared mode for this slot."),
                         path_value.has_value() ? path_value->view() : FSUI_VSTR("Use Global Setting"), false,
                         is_shared))
    {
      ChoiceDialogOptions options;
      std::vector<std::string> names;
      bool current_value_added = false;
      if (IsEditingGameSettings(bsi))
      {
        current_value_added |= !path_value.has_value();
        options.emplace_back(FSUI_STR("Use Global Setting"), !path_value.has_value());
      }

      FileSystem::FindResultsArray results;
      FileSystem::FindFiles(EmuFolders::MemoryCards.c_str(), "*.mcd",
                            FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_HIDDEN_FILES | FILESYSTEM_FIND_RELATIVE_PATHS,
                            &results);
      for (FILESYSTEM_FIND_DATA& ffd : results)
      {
        const bool selected = (path_value.has_value() && path_value.value() == ffd.FileName);
        current_value_added |= selected;
        options.emplace_back(ffd.FileName, selected);
        names.push_back(std::move(ffd.FileName));
      }

      // add current entry if it's missing, e.g. the file was removed
      if (!current_value_added && path_value.has_value() && !path_value->empty())
      {
        options.emplace_back(fmt::format(FSUI_FSTR("{0} (Missing)"), Path::GetFileName(path_value.value())), true);
        names.emplace_back(path_value.value().view());
      }

      OpenChoiceDialog(title, false, std::move(options),
                       [names = std::move(names), i,
                        game_settings = IsEditingGameSettings(bsi)](s32 index, const std::string& title, bool checked) {
                         if (index < 0)
                           return;

                         const auto lock = Core::GetSettingsLock();
                         SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                         const TinyString key = TinyString::from_format("Card{}Path", i + 1);
                         if (game_settings && index == 0)
                         {
                           bsi->DeleteValue(Settings::MEMORY_CARDS_SECTION_NAME, key);
                         }
                         else
                         {
                           if (game_settings)
                             index--;
                           bsi->SetStringValue(Settings::MEMORY_CARDS_SECTION_NAME, key,
                                               Path::MakeRelative(names[index], EmuFolders::MemoryCards).c_str());
                         }
                         SetSettingsChanged(bsi);
                       });
    }
  }

  MenuHeading(FSUI_VSTR("Save Locations"));

  DrawFolderSetting(bsi, FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Memory Card Directory"),
                    Settings::MEMORY_CARDS_SECTION_NAME, "Directory", EmuFolders::MemoryCards);

  DrawFolderSetting(bsi, FSUI_ICONVSTR(ICON_FA_FOLDER_OPEN, "Save State Directory"), EmuFolders::CONFIG_SECTION_NAME,
                    "SaveStates", EmuFolders::SaveStates);

  MenuHeading(FSUI_VSTR("Settings"));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILE_EXPORT, "Create Save State Backups"),
                    FSUI_VSTR("Renames existing save states when saving to a backup file."),
                    Settings::INTERFACE_SECTION_NAME, "CreateSaveStateBackups", Settings::DEFAULT_SAVE_STATE_BACKUPS);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GLOBE, "Enable Global Save States"),
                    FSUI_VSTR("When enabled, the legacy global save state slots will be available. These slots are "
                              "independent of the current game."),
                    Settings::INTERFACE_SECTION_NAME, "EnableGlobalStates", false);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_SHARE_NODES, "Use Single Card For Multi-Disc Games"),
                    FSUI_VSTR("When playing a multi-disc game and using per-game (title) memory cards, "
                              "use a single memory card for all discs."),
                    Settings::MEMORY_CARDS_SECTION_NAME, "UsePlaylistTitle", true);

  EndMenuButtons();
}

void FullscreenUI::DrawGraphicsSettingsPage()
{
  static constexpr const std::array resolution_scales = {
    FSUI_NSTR("Automatic based on window size"),
    FSUI_NSTR("1x"),
    FSUI_NSTR("2x"),
    FSUI_NSTR("3x (for 720p)"),
    FSUI_NSTR("4x"),
    FSUI_NSTR("5x (for 1080p)"),
    FSUI_NSTR("6x (for 1440p)"),
    FSUI_NSTR("7x"),
    FSUI_NSTR("8x"),
    FSUI_NSTR("9x (for 4K)"),
    FSUI_NSTR("10x"),
    FSUI_NSTR("11x"),
    FSUI_NSTR("12x"),
    FSUI_NSTR("13x"),
    FSUI_NSTR("14x"),
    FSUI_NSTR("15x"),
    FSUI_NSTR("16x"),
  };

  SettingsInterface* bsi = GetEditingSettingsInterface();
  const bool game_settings = IsEditingGameSettings(bsi);
  const u32 resolution_scale = GetEffectiveUIntSetting(bsi, Settings::GPU_SECTION_NAME, "ResolutionScale", 1);

  BeginMenuButtons();

  MenuHeading(FSUI_VSTR("Device Settings"));

  ResetFocusHere();
  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_PF_PICTURE, "GPU Renderer"),
                  FSUI_VSTR("Selects the backend to use for rendering the console/game visuals."),
                  Settings::GPU_SECTION_NAME, "Renderer", Settings::DEFAULT_GPU_RENDERER, &Settings::ParseRendererName,
                  &Settings::GetRendererName, &Settings::GetRendererDisplayName, GPURenderer::VisibleCount);

  const GPURenderer renderer =
    Settings::ParseRendererName(GetEffectiveTinyStringSetting(bsi, Settings::GPU_SECTION_NAME, "Renderer",
                                                              Settings::GetRendererName(Settings::DEFAULT_GPU_RENDERER))
                                  .c_str())
      .value_or(Settings::DEFAULT_GPU_RENDERER);
  const bool is_hardware = (renderer != GPURenderer::Software);
  if (s_settings_locals.graphics_adapter_list_cache_renderer != renderer)
  {
    s_settings_locals.graphics_adapter_list_cache_renderer = renderer;
    PopulateGraphicsAdapterList();
  }

  std::optional<SmallString> current_adapter = bsi->GetOptionalSmallStringValue(
    Settings::GPU_SECTION_NAME, "Adapter", game_settings ? std::nullopt : std::optional<const char*>(""));

  if (MenuActionButton(
        FSUI_ICONVSTR(ICON_PF_GPU_GRAPHICS_CARD, "GPU Adapter"), FSUI_VSTR("Selects the GPU to use for rendering."),
        current_adapter.has_value() ?
          ((current_adapter->empty() || std::ranges::none_of(s_settings_locals.graphics_adapter_list_cache,
                                                             [&current_adapter](const GPUDevice::AdapterInfo& ai) {
                                                               return (current_adapter.value() == ai.name);
                                                             })) ?
             FSUI_VSTR("Default") :
             current_adapter->view()) :
          FSUI_VSTR("Use Global Setting"),
        true, !s_settings_locals.graphics_adapter_list_cache.empty()))
  {
    DropdownDialogOptions options;
    options.reserve(s_settings_locals.graphics_adapter_list_cache.size() + 2);
    if (game_settings)
      options.emplace_back(FSUI_STR("Use Global Setting"), !current_adapter.has_value());
    options.emplace_back(FSUI_STR("Default"), current_adapter.has_value() && current_adapter->empty());
    for (const GPUDevice::AdapterInfo& adapter : s_settings_locals.graphics_adapter_list_cache)
    {
      if (adapter.name.empty())
        continue;

      const bool checked = (current_adapter.has_value() && current_adapter.value() == adapter.name);
      options.emplace_back(adapter.name, checked);
    }

    OpenDropdownDialog(FSUI_ICONVSTR(ICON_PF_GPU_GRAPHICS_CARD, "GPU Adapter"), std::move(options),
                       [game_settings](s32 index, const std::string& title) {
                         if (index < 0)
                           return;

                         const char* value;
                         if (game_settings && index == 0)
                           value = nullptr;
                         else if ((!game_settings && index == 0) || (game_settings && index == 1))
                           value = "";
                         else
                           value = title.c_str();

                         SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                         if (!value)
                           bsi->DeleteValue(Settings::GPU_SECTION_NAME, "Adapter");
                         else
                           bsi->SetStringValue(Settings::GPU_SECTION_NAME, "Adapter", value);
                         SetSettingsChanged(bsi);
                       });
  }

  const bool pgxp_enabled =
    (is_hardware && GetEffectiveBoolSetting(bsi, Settings::GPU_SECTION_NAME, "PGXPEnable", false));
  const bool texture_correction_enabled =
    (pgxp_enabled && GetEffectiveBoolSetting(bsi, Settings::GPU_SECTION_NAME, "PGXPTextureCorrection", true));

  MenuHeading(FSUI_VSTR("Rendering"));

  if (is_hardware)
  {
    DrawIntListSetting(bsi, FSUI_ICONVSTR(ICON_FA_EXPAND, "Internal Resolution"),
                       FSUI_VSTR("Upscales the game's rendering by the specified multiplier."),
                       Settings::GPU_SECTION_NAME, "ResolutionScale", 1, resolution_scales);

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_COMPRESS, "Downsampling"),
                    FSUI_VSTR("Downsamples the rendered image prior to displaying it. Can improve "
                              "overall image quality in mixed 2D/3D games."),
                    Settings::GPU_SECTION_NAME, "DownsampleMode", Settings::DEFAULT_GPU_DOWNSAMPLE_MODE,
                    &Settings::ParseDownsampleModeName, &Settings::GetDownsampleModeName,
                    &Settings::GetDownsampleModeDisplayName, GPUDownsampleMode::Count,
                    (renderer != GPURenderer::Software));
    if (Settings::ParseDownsampleModeName(
          GetEffectiveTinyStringSetting(bsi, Settings::GPU_SECTION_NAME, "DownsampleMode",
                                        Settings::GetDownsampleModeName(Settings::DEFAULT_GPU_DOWNSAMPLE_MODE))
            .c_str())
          .value_or(Settings::DEFAULT_GPU_DOWNSAMPLE_MODE) == GPUDownsampleMode::Box)
    {
      DrawIntRangeSetting(bsi, FSUI_ICONVSTR(ICON_FA_COMPRESS, "Downsampling Display Scale"),
                          FSUI_VSTR("Selects the resolution scale that will be applied to the final image. 1x will "
                                    "downsample to the original console resolution."),
                          Settings::GPU_SECTION_NAME, "DownsampleScale", 1, 1, GPU::MAX_RESOLUTION_SCALE, "%dx");
    }

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_TABLE_CELLS, "Texture Filtering"),
                    FSUI_VSTR("Smooths out the blockiness of magnified textures on 3D objects."),
                    Settings::GPU_SECTION_NAME, "TextureFilter", Settings::DEFAULT_GPU_TEXTURE_FILTER,
                    &Settings::ParseTextureFilterName, &Settings::GetTextureFilterName,
                    &Settings::GetTextureFilterDisplayName, GPUTextureFilter::Count, true, false);

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_SQUARE_ARROW_UP_RIGHT, "Sprite Texture Filtering"),
                    FSUI_VSTR("Smooths out the blockiness of magnified textures on 2D objects."),
                    Settings::GPU_SECTION_NAME, "SpriteTextureFilter", Settings::DEFAULT_GPU_TEXTURE_FILTER,
                    &Settings::ParseTextureFilterName, &Settings::GetTextureFilterName,
                    &Settings::GetTextureFilterDisplayName, GPUTextureFilter::Count, true, false);

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_DROPLET_SLASH, "Dithering"),
                    FSUI_VSTR("Controls how dithering is applied in the emulated GPU. True Color disables dithering "
                              "and produces the nicest looking gradients."),
                    Settings::GPU_SECTION_NAME, "DitheringMode", Settings::DEFAULT_GPU_DITHERING_MODE,
                    &Settings::ParseGPUDitheringModeName, &Settings::GetGPUDitheringModeName,
                    &Settings::GetGPUDitheringModeDisplayName, GPUDitheringMode::MaxCount);
  }

  static constexpr const char* ASPECT_RATIO_KEY = "AspectRatio";
  if (MenuActionButton(FSUI_ICONVSTR(ICON_FA_SHAPES, "Aspect Ratio"),
                       FSUI_VSTR("Changes the aspect ratio used to display the console's output to the screen."),
                       (game_settings && !bsi->ContainsValue(Settings::DISPLAY_SECTION_NAME, ASPECT_RATIO_KEY)) ?
                         TinyString(FSUI_VSTR("Use Global Setting")) :
                         Settings::GetDisplayAspectRatioDisplayName(
                           Settings::ParseDisplayAspectRatio(
                             GetEffectiveTinyStringSetting(bsi, Settings::DISPLAY_SECTION_NAME, ASPECT_RATIO_KEY))
                             .value_or(Settings::DEFAULT_DISPLAY_ASPECT_RATIO))))
  {
    static constexpr const DisplayAspectRatio INHERIT_ASPECT_RATIO = {0, -1};
    ChoiceDialogOptions options;
    const DisplayAspectRatio current_ar =
      (bsi && !bsi->ContainsValue(Settings::DISPLAY_SECTION_NAME, ASPECT_RATIO_KEY)) ?
        INHERIT_ASPECT_RATIO :
        Settings::ParseDisplayAspectRatio(
          GetEffectiveTinyStringSetting(bsi, Settings::DISPLAY_SECTION_NAME, ASPECT_RATIO_KEY, "").c_str())
          .value_or(Settings::DEFAULT_DISPLAY_ASPECT_RATIO);
    if (game_settings)
    {
      options.emplace_back(FSUI_STR("Use Global Setting"), current_ar == INHERIT_ASPECT_RATIO);
    }
    for (const DisplayAspectRatio& ratio : Settings::GetPredefinedDisplayAspectRatios())
      options.emplace_back(Settings::GetDisplayAspectRatioDisplayName(ratio), current_ar == ratio);
    OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_SHAPES, "Aspect Ratio"), false, std::move(options),
                     [game_settings](s32 index, const std::string& title, bool checked) {
                       if (index < 0)
                         return;

                       const auto lock = Core::GetSettingsLock();
                       SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
                       if (game_settings && index == 0)
                       {
                         bsi->DeleteValue(Settings::DISPLAY_SECTION_NAME, ASPECT_RATIO_KEY);
                       }
                       else
                       {
                         bsi->SetStringValue(
                           Settings::DISPLAY_SECTION_NAME, ASPECT_RATIO_KEY,
                           Settings::GetDisplayAspectRatioName(
                             Settings::GetPredefinedDisplayAspectRatios()[game_settings ? (index - 1) : index]));
                       }

                       SetSettingsChanged(bsi);
                     });
  }

  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_GRIP_LINES, "Deinterlacing Mode"),
    FSUI_VSTR(
      "Determines which algorithm is used to convert interlaced frames to progressive for display on your system."),
    Settings::GPU_SECTION_NAME, "DeinterlacingMode", Settings::DEFAULT_DISPLAY_DEINTERLACING_MODE,
    &Settings::ParseDisplayDeinterlacingMode, &Settings::GetDisplayDeinterlacingModeName,
    &Settings::GetDisplayDeinterlacingModeDisplayName, DisplayDeinterlacingMode::Count);

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_CROP, "Crop Mode"),
                  FSUI_VSTR("Determines how much of the area typically not visible on a consumer TV set to crop/hide."),
                  Settings::DISPLAY_SECTION_NAME, "CropMode", Settings::DEFAULT_DISPLAY_CROP_MODE,
                  &Settings::ParseDisplayCropMode, &Settings::GetDisplayCropModeName,
                  &Settings::GetDisplayCropModeDisplayName, DisplayCropMode::MaxCount);

  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_EXPAND, "Scaling"),
    FSUI_VSTR("Determines how the emulated console's output is upscaled or downscaled to your monitor's resolution."),
    Settings::DISPLAY_SECTION_NAME, "Scaling", Settings::DEFAULT_DISPLAY_SCALING, &Settings::ParseDisplayScaling,
    &Settings::GetDisplayScalingName, &Settings::GetDisplayScalingDisplayName, DisplayScalingMode::Count);

  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_VIDEO, "FMV Scaling"),
    FSUI_VSTR(
      "Scales 24-bit content, usually FMVs. Edge-Directed smooths diagonal lines. Lanczos preserves fine detail."),
    Settings::DISPLAY_SECTION_NAME, "Scaling24Bit", Settings::DEFAULT_DISPLAY_SCALING, &Settings::ParseDisplayScaling,
    &Settings::GetDisplayScalingName, &Settings::GetDisplayScalingDisplayName, DisplayScalingMode::Count);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_ARROWS_LEFT_RIGHT_TO_LINE, "Widescreen Rendering"),
                    FSUI_VSTR("Increases the field of view from 4:3 to the chosen display aspect ratio in 3D games."),
                    Settings::GPU_SECTION_NAME, "WidescreenHack", false);

  if (is_hardware)
  {
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_BEZIER_CURVE, "PGXP Geometry Correction"),
      FSUI_VSTR("Reduces \"wobbly\" polygons by attempting to preserve the fractional component through memory "
                "transfers."),
      Settings::GPU_SECTION_NAME, "PGXPEnable", false);

    DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_SITEMAP, "PGXP Depth Buffer"),
                      FSUI_VSTR("Reduces polygon Z-fighting through depth testing. Low compatibility with games."),
                      Settings::GPU_SECTION_NAME, "PGXPDepthBuffer", false, pgxp_enabled && texture_correction_enabled);

    const GPUTextureFilter texture_filtering =
      Settings::ParseTextureFilterName(GetEffectiveTinyStringSetting(bsi, Settings::GPU_SECTION_NAME, "TextureFilter"))
        .value_or(Settings::DEFAULT_GPU_TEXTURE_FILTER);

    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_EYE_DROPPER, "Round Upscaled Texture Coordinates"),
      FSUI_VSTR("Rounds texture coordinates instead of flooring when upscaling. Can fix misaligned "
                "textures in some games, but break others, and is incompatible with texture filtering."),
      Settings::GPU_SECTION_NAME, "ForceRoundTextureCoordinates", false,
      resolution_scale != 1 && texture_filtering == GPUTextureFilter::Nearest);
  }

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_COMPRESS, "Force 4:3 For FMVs"),
    FSUI_VSTR("Switches back to 4:3 display aspect ratio when displaying 24-bit content, usually FMVs."),
    Settings::DISPLAY_SECTION_NAME, "Force4_3For24Bit", false);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_PAINT_ROLLER, "FMV Chroma Smoothing"),
                    FSUI_VSTR("Smooths blocky colour transitions in 24-bit content while preserving sharp outlines."),
                    Settings::GPU_SECTION_NAME, "ChromaSmoothing24Bit", false);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_PAINT_ROLLER, "FMV Deblocking"),
                    FSUI_VSTR("Reduces block edges and noise around outlines in supported 24-bit FMVs."),
                    Settings::GPU_SECTION_NAME, "Deblocking24Bit", false);

  MenuHeading(FSUI_VSTR("Advanced Display Options"));

  std::optional<SmallString> strvalue = bsi->GetOptionalSmallStringValue(
    Settings::GPU_SECTION_NAME, "FullscreenMode", game_settings ? std::nullopt : std::optional<const char*>(""));

  const GPUDevice::AdapterInfo* selected_adapter = nullptr;
  if (current_adapter.has_value() && !current_adapter->empty())
  {
    for (const GPUDevice::AdapterInfo& ai : s_settings_locals.graphics_adapter_list_cache)
    {
      if (ai.name == current_adapter->view())
      {
        selected_adapter = &ai;
        break;
      }
    }
  }
  else
  {
    if (!s_settings_locals.graphics_adapter_list_cache.empty())
      selected_adapter = &s_settings_locals.graphics_adapter_list_cache.front();
  }

  if (selected_adapter && !selected_adapter->fullscreen_modes.empty() &&
      MenuActionButton(FSUI_ICONVSTR(ICON_FA_TV, "Fullscreen Resolution"),
                       FSUI_VSTR("Selects the resolution to use in fullscreen modes."),
                       strvalue.has_value() ?
                         (strvalue->empty() ? FSUI_VSTR("Borderless Fullscreen") : strvalue->view()) :
                         FSUI_VSTR("Use Global Setting")))
  {

    ChoiceDialogOptions options;
    options.reserve((selected_adapter ? selected_adapter->fullscreen_modes.size() : 0) + 2);
    if (game_settings)
      options.emplace_back(FSUI_STR("Use Global Setting"), !strvalue.has_value());
    options.emplace_back(FSUI_STR("Borderless Fullscreen"), strvalue.has_value() && strvalue->empty());
    if (selected_adapter)
    {
      for (const GPUDevice::ExclusiveFullscreenMode& mode : selected_adapter->fullscreen_modes)
      {
        const TinyString mode_str = mode.ToString();
        const bool checked = (strvalue.has_value() && strvalue.value() == mode_str);
        options.emplace_back(std::string(mode_str.view()), checked);
      }
    }

    auto callback = [game_settings](s32 index, const std::string& title, bool checked) {
      if (index < 0)
        return;

      const char* value;
      if (game_settings && index == 0)
        value = nullptr;
      else if ((!game_settings && index == 0) || (game_settings && index == 1))
        value = "";
      else
        value = title.c_str();

      SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
      if (!value)
        bsi->DeleteValue(Settings::GPU_SECTION_NAME, "FullscreenMode");
      else
        bsi->SetStringValue(Settings::GPU_SECTION_NAME, "FullscreenMode", value);
      SetSettingsChanged(bsi);
      if (VideoThread::IsFullscreen())
        VideoThread::RecreateRenderWindow();
    };
    OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_TV, "Fullscreen Resolution"), false, std::move(options),
                     std::move(callback));
  }

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_ARROWS_UP_DOWN_LEFT_RIGHT, "Screen Position"),
                  FSUI_VSTR("Determines the position on the screen when black borders must be added."),
                  Settings::DISPLAY_SECTION_NAME, "Alignment", Settings::DEFAULT_DISPLAY_ALIGNMENT,
                  &Settings::ParseDisplayAlignment, &Settings::GetDisplayAlignmentName,
                  &Settings::GetDisplayAlignmentDisplayName, DisplayAlignment::Count);

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_ARROWS_SPIN, "Screen Rotation"),
                  FSUI_VSTR("Determines the rotation of the simulated TV screen."), Settings::DISPLAY_SECTION_NAME,
                  "Rotation", Settings::DEFAULT_DISPLAY_ROTATION, &Settings::ParseDisplayRotation,
                  &Settings::GetDisplayRotationName, &Settings::GetDisplayRotationDisplayName, DisplayRotation::Count);

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_CROP_SIMPLE, "Fine Crop Mode"),
                  FSUI_VSTR("Enables manual fine cropping of the display area, while preserving the aspect ratio of "
                            "the image. Useful for removing black borders in certain games."),
                  Settings::DISPLAY_SECTION_NAME, "FineCropMode", Settings::DEFAULT_DISPLAY_FINE_CROP_MODE,
                  &Settings::ParseDisplayFineCropMode, &Settings::GetDisplayFineCropModeName,
                  &Settings::GetDisplayFineCropModeDisplayName, DisplayFineCropMode::MaxCount);
  if (Settings::ParseDisplayFineCropMode(
        GetEffectiveTinyStringSetting(bsi, Settings::DISPLAY_SECTION_NAME, "FineCropMode", "").c_str())
        .value_or(Settings::DEFAULT_DISPLAY_FINE_CROP_MODE) != DisplayFineCropMode::None)
  {
    DrawIntRectSetting(bsi, FSUI_ICONVSTR(ICON_FA_CROP_SIMPLE, "Fine Crop Amount"),
                       FSUI_VSTR("Determines how much to crop the display area."), Settings::DISPLAY_SECTION_NAME,
                       "FineCropLeft", 0, "FineCropTop", 0, "FineCropRight", 0, "FineCropBottom", 0,
                       std::numeric_limits<s16>::min(), std::numeric_limits<s16>::max(), "%dpx");
  }

  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_ENVELOPE, "Mailbox Presentation"),
    FSUI_VSTR("Controls whether Mailbox (triple-buffered) or FIFO (double-buffered) presentation is used when VSync "
              "is enabled. Automatic uses FIFO when syncing to the host refresh rate, and Mailbox otherwise."),
    Settings::DISPLAY_SECTION_NAME, "MailboxPresentation", SettingOverrideMode::Automatic,
    &Settings::ParseSettingOverrideModeName, &Settings::GetSettingOverrideModeName,
    &Settings::GetSettingOverrideModeDisplayName, SettingOverrideMode::Count);

#ifdef _WIN32
  if (renderer == GPURenderer::HardwareD3D11 || renderer == GPURenderer::Software)
  {
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_PAINTBRUSH, "Use Blit Swap Chain"),
      FSUI_VSTR("Uses a blit presentation model instead of flipping. This may be needed on some systems."),
      Settings::DISPLAY_SECTION_NAME, "UseBlitSwapChain", false);
  }
#endif

  MenuHeading(FSUI_VSTR("Advanced Rendering Options"));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BOLT, "Threaded Rendering"),
                    FSUI_VSTR("Uses a second thread for drawing graphics. Provides a significant speed improvement "
                              "particularly with the software renderer, and is safe to use."),
                    Settings::GPU_SECTION_NAME, "UseThread", true);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_GRIP_LINES, "Mid-Frame Scanout"),
                    FSUI_VSTR("Applies changes to the displayed framebuffer partway through a frame. Needed for "
                              "split-screen effects in some games, but causes tearing in others."),
                    Settings::GPU_SECTION_NAME, "MidFrameScanout", false);

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_MEMORY, "Software Renderer Texture Cache"),
                    FSUI_VSTR("Emulates the console GPU's texture cache in the software renderer. Fixes games which "
                              "sample the framebuffer while drawing to it, but reduces performance."),
                    Settings::GPU_SECTION_NAME, "EnableSoftwareTextureCache", false);

  if (is_hardware)
  {
    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_GRIP_LINES_VERTICAL, "Line Detection"),
                    FSUI_VSTR("Attempts to detect one pixel high/wide lines that rely on non-upscaled rasterization "
                              "behavior, filling in gaps introduced by upscaling."),
                    Settings::GPU_SECTION_NAME, "LineDetectMode", Settings::DEFAULT_GPU_LINE_DETECT_MODE,
                    &Settings::ParseLineDetectModeName, &Settings::GetLineDetectModeName,
                    &Settings::GetLineDetectModeDisplayName, GPULineDetectMode::Count, resolution_scale > 1);

    DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_DROPLET_SLASH, "Scaled Interlacing"),
                      FSUI_VSTR("Scales line skipping in interlaced rendering to the internal resolution, making it "
                                "less noticeable. Usually safe to enable."),
                      Settings::GPU_SECTION_NAME, "ScaledInterlacing", true, resolution_scale > 1);

    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_IMAGE, "Disable Upscaled Direct Textures"),
      FSUI_VSTR("Samples 16-bit direct-color textures at native resolution when upscaling. This can fix filtering of "
                "FMVs/backgrounds in some games, but may reduce the quality of render-to-texture effects."),
      Settings::GPU_SECTION_NAME, "DisableUpscaledDirectTextures", false, resolution_scale > 1);

    const GPUTextureFilter sprite_texture_filtering =
      Settings::ParseTextureFilterName(
        GetEffectiveTinyStringSetting(bsi, Settings::GPU_SECTION_NAME, "SpriteTextureFilter"))
        .value_or(Settings::DEFAULT_GPU_TEXTURE_FILTER);
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_FILTER, "Filter Framebuffer Uploads"),
      FSUI_VSTR("Applies the selected sprite texture filter to framebuffer uploads. This can smooth backgrounds in "
                "some games while preserving texture data and 24-bit video."),
      Settings::GPU_SECTION_NAME, "FilterFramebufferUploads", false,
      resolution_scale > 1 && sprite_texture_filtering != GPUTextureFilter::Nearest);
    const bool filter_framebuffer_uploads =
      GetEffectiveBoolSetting(bsi, Settings::GPU_SECTION_NAME, "FilterFramebufferUploads", false);
    if (filter_framebuffer_uploads)
    {
      const bool filter_framebuffer_upload_sizes_enabled =
        (resolution_scale > 1 && sprite_texture_filtering != GPUTextureFilter::Nearest && filter_framebuffer_uploads);
      DrawIntSpinBoxSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_RULER_HORIZONTAL, "Minimum Framebuffer Upload Width"),
        FSUI_VSTR("Only filters framebuffer uploads at least this wide. Increase this value to avoid filtering texture "
                  "data."),
        Settings::GPU_SECTION_NAME, "FilterFramebufferUploadsMinimumWidth", 1, 1, VRAM_WIDTH, 1, "%dpx",
        filter_framebuffer_upload_sizes_enabled);
      DrawIntSpinBoxSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_RULER_VERTICAL, "Minimum Framebuffer Upload Height"),
        FSUI_VSTR("Only filters framebuffer uploads at least this tall. Increase this value to avoid filtering texture "
                  "data."),
        Settings::GPU_SECTION_NAME, "FilterFramebufferUploadsMinimumHeight", 1, 1, VRAM_1MB_HEIGHT, 1, "%dpx",
        filter_framebuffer_upload_sizes_enabled);
    }

    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_DOWNLOAD, "Use Software Renderer For Readbacks"),
      FSUI_VSTR("Runs the software renderer in parallel for VRAM readbacks. On some systems, this may result in "
                "greater performance when using graphical enhancements with the hardware renderer."),
      Settings::GPU_SECTION_NAME, "UseSoftwareRendererForReadbacks", false);
  }

  if (is_hardware && pgxp_enabled)
  {
    MenuHeading(FSUI_VSTR("PGXP (Precision Geometry Transform Pipeline)"));

    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_IMAGES, "Perspective Correct Textures"),
      FSUI_VSTR("Uses perspective-correct interpolation for texture coordinates, straightening out warped textures."),
      Settings::GPU_SECTION_NAME, "PGXPTextureCorrection", true, pgxp_enabled);
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_BRUSH, "Perspective Correct Colors"),
      FSUI_VSTR("Uses perspective-correct interpolation for colors, which can improve visuals in some games."),
      Settings::GPU_SECTION_NAME, "PGXPColorCorrection", false, pgxp_enabled);
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_TEXT_SLASH, "Culling Correction"),
      FSUI_VSTR("Increases the precision of polygon culling, reducing the number of holes in geometry."),
      Settings::GPU_SECTION_NAME, "PGXPCulling", true, pgxp_enabled);
    DrawToggleSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_SQUARE_MINUS, "Disable on 2D Polygons"),
      FSUI_VSTR("Uses native resolution coordinates for 2D polygons, instead of precise coordinates. Can "
                "fix misaligned UI in some games, but otherwise should be left disabled."),
      Settings::GPU_SECTION_NAME, "PGXPDisableOn2DPolygons", false, pgxp_enabled);
    DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_RULER, "Depth Test Transparent Polygons"),
                      FSUI_VSTR("Enables depth testing for semi-transparent polygons. Usually these include shadows, "
                                "and tend to clip through the ground when depth testing is enabled."),
                      Settings::GPU_SECTION_NAME, "PGXPTransparentDepthTest", false, pgxp_enabled);

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_MICROCHIP, "CPU Mode"),
                    FSUI_VSTR("Uses PGXP for all instructions, not just memory operations. Automatic uses the game "
                              "database setting."),
                    Settings::GPU_SECTION_NAME, "PGXPCPU", SettingOverrideMode::Automatic,
                    &Settings::ParseSettingOverrideModeName, &Settings::GetSettingOverrideModeName,
                    &Settings::GetSettingOverrideModeDisplayName, SettingOverrideMode::Count, pgxp_enabled);

    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_CIRCLE_NODES, "Vertex Cache"),
                    FSUI_VSTR("Uses screen positions to resolve PGXP data. May improve visuals in some games. "
                              "Automatic uses the game database setting."),
                    Settings::GPU_SECTION_NAME, "PGXPVertexCache", SettingOverrideMode::Automatic,
                    &Settings::ParseSettingOverrideModeName, &Settings::GetSettingOverrideModeName,
                    &Settings::GetSettingOverrideModeDisplayName, SettingOverrideMode::Count, pgxp_enabled);
    DrawEnumSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_DRAW_POLYGON, "Preserve Projection Precision"),
      FSUI_VSTR("Adds additional precision to PGXP data post-projection. May improve visuals in some games. Automatic "
                "uses the game database setting."),
      Settings::GPU_SECTION_NAME, "PGXPPreserveProjFP", SettingOverrideMode::Automatic,
      &Settings::ParseSettingOverrideModeName, &Settings::GetSettingOverrideModeName,
      &Settings::GetSettingOverrideModeDisplayName, SettingOverrideMode::Count, pgxp_enabled);
    DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_RULER_VERTICAL, "Normalize Depth Scale"),
                    FSUI_VSTR("Removes the scale of each object's transform from depth values. Fixes missing "
                              "geometry in some games, but breaks others. Automatic uses the game database setting."),
                    Settings::GPU_SECTION_NAME, "PGXPNormalizeDepth", GPUPGXPDepthNormalizationMode::Automatic,
                    &Settings::ParsePGXPDepthNormalizationModeName, &Settings::GetPGXPDepthNormalizationModeName,
                    &Settings::GetPGXPDepthNormalizationModeDisplayName, GPUPGXPDepthNormalizationMode::Count,
                    pgxp_enabled);

    DrawFloatSpinBoxSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_PENTAGON, "Geometry Tolerance"),
      FSUI_VSTR("Sets a threshold for discarding precise values when exceeded. May help with glitches in some games."),
      Settings::GPU_SECTION_NAME, "PGXPTolerance", -1.0f, -1.0f, 10.0f, 0.1f, 1.0f, "%.1f", pgxp_enabled);

    DrawFloatSpinBoxSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_CIRCLE_MINUS, "Depth Clear Threshold"),
      FSUI_VSTR("Sets a threshold for discarding the emulated depth buffer. May help in some games."),
      Settings::GPU_SECTION_NAME, "PGXPDepthThreshold", Settings::DEFAULT_GPU_PGXP_DEPTH_THRESHOLD, 0.0f,
      static_cast<float>(GTE::MAX_Z), 128.0f, 1.0f, "%.1f", pgxp_enabled);

    DrawFloatSpinBoxSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_LAYER_GROUP, "Depth Bias"),
      FSUI_VSTR("Brings later polygons closer to the camera, in millionths of depth. Reduces flickering of decals."),
      Settings::GPU_SECTION_NAME, "PGXPDepthBias", Settings::DEFAULT_GPU_PGXP_DEPTH_BIAS, 0.0f, 1000.0f, 0.25f, 1.0f,
      "%.2f", pgxp_enabled);
  }

  MenuHeading(FSUI_VSTR("Capture"));

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_CAMERA, "Screenshot Size"),
                  FSUI_VSTR("Determines the size of screenshots created by DuckStation."),
                  Settings::DISPLAY_SECTION_NAME, "ScreenshotMode", Settings::DEFAULT_DISPLAY_SCREENSHOT_MODE,
                  &Settings::ParseDisplayScreenshotMode, &Settings::GetDisplayScreenshotModeName,
                  &Settings::GetDisplayScreenshotModeDisplayName, DisplayScreenshotMode::Count);
  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILE_IMAGE, "Screenshot Format"),
                  FSUI_VSTR("Determines the format that screenshots will be saved/compressed with."),
                  Settings::DISPLAY_SECTION_NAME, "ScreenshotFormat", Settings::DEFAULT_DISPLAY_SCREENSHOT_FORMAT,
                  &Settings::ParseDisplayScreenshotFormat, &Settings::GetDisplayScreenshotFormatName,
                  &Settings::GetDisplayScreenshotFormatDisplayName, DisplayScreenshotFormat::Count);
  DrawIntRangeSetting(bsi, FSUI_ICONVSTR(ICON_FA_CAMERA_RETRO, "Screenshot Quality"),
                      FSUI_VSTR("Selects the quality at which screenshots will be compressed."),
                      Settings::DISPLAY_SECTION_NAME, "ScreenshotQuality", Settings::DEFAULT_DISPLAY_SCREENSHOT_QUALITY,
                      1, 100, "%d%%");
  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILE, "Screenshot File Name Format"),
                  FSUI_VSTR("Determines the format of the screenshot file names."), Settings::DISPLAY_SECTION_NAME,
                  "ScreenshotFileNameFormat", Settings::DEFAULT_DISPLAY_SCREENSHOT_FILENAME_FORMAT,
                  &Settings::ParseCaptureFileNameFormat, &Settings::GetCaptureFileNameFormatName,
                  &Settings::GetCaptureFileNameFormatDisplayName, CaptureFileNameFormat::Count);
  DrawFolderSetting(bsi, FSUI_ICONVSTR(ICON_FA_FOLDER, "Screenshot Directory"), EmuFolders::CONFIG_SECTION_NAME,
                    "Screenshots", EmuFolders::Screenshots);

  MenuHeading(FSUI_VSTR("Texture Replacements"));

  const bool texture_cache_enabled =
    GetEffectiveBoolSetting(bsi, Settings::GPU_SECTION_NAME, "EnableTextureCache", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_ID_BADGE, "Enable Texture Cache"),
                    FSUI_VSTR("Enables caching of guest textures, required for texture replacement."),
                    Settings::GPU_SECTION_NAME, "EnableTextureCache", false);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_DATABASE, "Preload Replacement Textures"),
    FSUI_VSTR("Loads all replacement texture to RAM, reducing stuttering at runtime."),
    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "PreloadTextures", false,
    ((texture_cache_enabled &&
      GetEffectiveBoolSetting(bsi, Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "EnableTextureReplacements", false)) ||
     GetEffectiveBoolSetting(bsi, Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "EnableVRAMWriteReplacements", false)));
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_SPINNER, "Load Replacements Asynchronously"),
                    FSUI_VSTR("Loads replacement textures in the background, reducing stuttering at runtime."),
                    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "AsyncTextureLoading", true,
                    texture_cache_enabled && GetEffectiveBoolSetting(bsi, Settings::TEXTURE_REPLACEMENTS_SECTION_NAME,
                                                                     "EnableTextureReplacements", false));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILE_IMPORT, "Enable Texture Replacements"),
                    FSUI_VSTR("Enables loading of replacement textures. Not compatible with all games."),
                    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "EnableTextureReplacements", false,
                    texture_cache_enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_LIST_CHECK, "Always Track Uploads"),
                    FSUI_VSTR("Forces texture upload tracking to be enabled regardless of whether it is needed."),
                    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "AlwaysTrackUploads", false, texture_cache_enabled);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_FILE_EXPORT, "Enable Texture Dumping"),
    FSUI_VSTR("Enables dumping of textures to image files, which can be replaced. Not compatible with all games."),
    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpTextures", false, texture_cache_enabled);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_FILE, "Dump Replaced Textures"),
    FSUI_VSTR("Dumps textures that have replacements already loaded."), Settings::TEXTURE_REPLACEMENTS_SECTION_NAME,
    "DumpReplacedTextures", true,
    (texture_cache_enabled &&
     GetEffectiveBoolSetting(bsi, Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpTextures", false)) ||
      GetEffectiveBoolSetting(bsi, Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpVRAMWrites", false));

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILE_PEN, "Enable VRAM Write Replacement"),
                    FSUI_VSTR("Enables the replacement of background textures in supported games."),
                    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "EnableVRAMWriteReplacements", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILE_INVOICE, "Enable VRAM Write Dumping"),
                    FSUI_VSTR("Writes backgrounds that can be replaced to the dump directory."),
                    Settings::TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpVRAMWrites", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_VIDEO, "Use Old MDEC Routines"),
                    FSUI_VSTR("Enables the older, less accurate MDEC decoding routines. May be required for old "
                              "replacement backgrounds to match/load."),
                    Settings::HACKS_SECTION_NAME, "UseOldMDECRoutines", false);

  DrawFolderSetting(bsi, FSUI_ICONVSTR(ICON_FA_FOLDER, "Textures Directory"), EmuFolders::CONFIG_SECTION_NAME,
                    "Textures", EmuFolders::Textures);

  EndMenuButtons();
}

void FullscreenUI::PopulatePostProcessingChain(const SettingsInterface& si, const char* section)
{
  const u32 stages = PostProcessing::Config::GetStageCount(si, section);
  s_settings_locals.postprocessing_stages.clear();
  s_settings_locals.postprocessing_stages.reserve(stages);
  for (u32 i = 0; i < stages; i++)
  {
    PostProcessingStageInfo psi;
    psi.name = PostProcessing::Config::GetStageShaderName(si, section, i);
    psi.options = PostProcessing::Config::GetStageOptions(si, section, i);
    psi.enabled = PostProcessing::Config::IsStageEnabled(si, section, i);
    s_settings_locals.postprocessing_stages.push_back(std::move(psi));
  }
}

enum
{
  POSTPROCESSING_ACTION_NONE = 0,
  POSTPROCESSING_ACTION_REMOVE,
  POSTPROCESSING_ACTION_MOVE_UP,
  POSTPROCESSING_ACTION_MOVE_DOWN,
};

void FullscreenUI::DrawPostProcessingSettingsPage()
{
  static const char* const section = PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME;

  SettingsInterface* bsi = GetEditingSettingsInterface();
  bool reload_pending = false;

  BeginMenuButtons();

  MenuHeading(FSUI_VSTR("Controls"));
  ResetFocusHere();

  reload_pending |= DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_WAND_MAGIC_SPARKLES, "Enable Post Processing"),
                                      FSUI_VSTR("If not enabled, the current post processing chain will be ignored."),
                                      PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME, "Enabled", false);

  // The chain reads the subframe count, so it has to be reloaded when it changes.
  DrawIntRangeSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_LAYER_GROUP, "Subframes"),
    FSUI_VSTR("Presents extra frames for effects such as black frame insertion."), section, "SubframeCount",
    PostProcessing::Config::DEFAULT_SUBFRAME_COUNT, -1, PostProcessing::Config::MAX_SUBFRAME_COUNT,
    [](const void*, int value) {
      SmallString ret;
      return (value < 0) ? SmallString(FSUI_VSTR("Automatic")) :
                           ((value == 0) ? SmallString(FSUI_VSTR("Disabled")) :
                                           TRANSLATE_PLURAL_SSTR("FullscreenUI", "%n Frames", "Subframe count", value));
    },
    nullptr, true, []() { SetPostProcessingSettingsChanged(GetEditingSettingsInterface()); });

  if (MenuButton(FSUI_ICONVSTR(ICON_FA_ARROWS_ROTATE, "Reload Shaders"),
                 FSUI_VSTR("Reloads the shaders from disk, applying any changes."),
                 bsi->GetBoolValue(PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME, "Enabled", false)))
  {
    // Have to defer because of the settings lock.
    if (VideoThread::HasGPUBackend())
    {
      Host::RunOnCoreThread([]() { VideoPresenter::ReloadPostProcessingSettings(true, true, true); });
      ShowToast(OSDMessageType::Quick, {}, FSUI_STR("Post-processing shaders reloaded."));
    }
  }

  MenuHeading(FSUI_VSTR("Operations"));

  if (MenuButton(FSUI_ICONVSTR(ICON_PF_ADD, "Add Shader"), FSUI_VSTR("Adds a new shader to the chain.")))
  {
    std::vector<std::pair<std::string, PostProcessing::ShaderType>> shaders = PostProcessing::GetAvailableShaderNames();
    ChoiceDialogOptions options;
    options.reserve(shaders.size());
    for (auto& [name, type] : shaders)
    {
      std::string display_name = fmt::format("{} [{}]", name, PostProcessing::GetShaderTypeDisplayName(type));
      options.emplace_back(std::move(display_name), false);
    }

    OpenChoiceDialog(FSUI_ICONVSTR(ICON_PF_ADD, "Add Shader"), false, std::move(options),
                     [shaders = std::move(shaders)](s32 index, const std::string& title, bool checked) {
                       if (index < 0 || static_cast<u32>(index) >= shaders.size())
                         return;

                       const std::string& shader_name = shaders[index].first;
                       SettingsInterface* bsi = GetEditingSettingsInterface();
                       Error error;
                       if (PostProcessing::Config::AddStage(*bsi, section, shader_name, &error))
                       {
                         ShowToast(OSDMessageType::Quick, {},
                                   fmt::format(FSUI_FSTR("Shader {} added as stage {}."), title,
                                               PostProcessing::Config::GetStageCount(*bsi, section)));
                         PopulatePostProcessingChain(*bsi, section);
                         SetPostProcessingSettingsChanged(bsi);
                       }
                       else
                       {
                         ShowToast(OSDMessageType::Quick, {},
                                   fmt::format(FSUI_FSTR("Failed to load shader {}. It may be invalid.\nError was:"),
                                               title, error.GetDescription()));
                       }
                     });
  }

  if (MenuButton(FSUI_ICONVSTR(ICON_PF_TRASH, "Clear Shaders"), FSUI_VSTR("Clears a shader from the chain.")))
  {
    OpenConfirmMessageDialog(
      ICON_EMOJI_WARNING, FSUI_ICONVSTR(ICON_PF_TRASH, "Clear Shaders"),
      FSUI_STR("Are you sure you want to clear the current post-processing chain? All configuration will be lost."),
      [](bool confirmed) {
        if (!confirmed)
          return;

        SettingsInterface* bsi = GetEditingSettingsInterface();
        PostProcessing::Config::RemoveStages(*bsi, section);
        PopulatePostProcessingChain(*bsi, section);
        SetPostProcessingSettingsChanged(bsi);
        ShowToast(OSDMessageType::Quick, {}, FSUI_STR("Post-processing chain cleared."));
      });
  }

  u32 postprocessing_action = POSTPROCESSING_ACTION_NONE;
  u32 postprocessing_action_index = 0;

  SmallString str;
  SmallString tstr;
  for (u32 stage_index = 0; stage_index < static_cast<u32>(s_settings_locals.postprocessing_stages.size());
       stage_index++)
  {
    PostProcessingStageInfo& si = s_settings_locals.postprocessing_stages[stage_index];

    ImGui::PushID(stage_index);
    str.format(FSUI_FSTR("Stage {}: {}"), stage_index + 1, si.name);
    MenuHeading(str);

    tstr.format("PostProcessing/Stage{}", stage_index + 1);

    if (ToggleButton(FSUI_ICONVSTR(ICON_FA_WAND_MAGIC_SPARKLES, "Enable Stage"),
                     FSUI_VSTR("If disabled, the shader in this stage will not be applied."), &si.enabled))
    {
      PostProcessing::Config::SetStageEnabled(*bsi, section, stage_index, si.enabled);
      SetPostProcessingSettingsChanged(bsi);
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_PF_REMOVE, "Remove From Chain"),
                   FSUI_VSTR("Removes this shader from the chain.")))
    {
      postprocessing_action = POSTPROCESSING_ACTION_REMOVE;
      postprocessing_action_index = stage_index;
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_ARROW_UP, "Move Up"),
                   FSUI_VSTR("Moves this shader higher in the chain, applying it earlier."), (stage_index > 0)))
    {
      postprocessing_action = POSTPROCESSING_ACTION_MOVE_UP;
      postprocessing_action_index = stage_index;
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_ARROW_DOWN, "Move Down"),
                   FSUI_VSTR("Moves this shader lower in the chain, applying it later."),
                   (stage_index != (s_settings_locals.postprocessing_stages.size() - 1))))
    {
      postprocessing_action = POSTPROCESSING_ACTION_MOVE_DOWN;
      postprocessing_action_index = stage_index;
    }

    for (PostProcessing::ShaderOption& opt : si.options)
    {
      if (!opt.help_text.empty())
      {
        str.format("##help_{}{}", stage_index, opt.name);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        MenuButton(str, opt.help_text, false);
        ImGui::PopStyleColor();
      }

      if (opt.ShouldHide())
        continue;

#define DOT_SEP " \u2022 "

      switch (opt.type)
      {
        case PostProcessing::ShaderOption::Type::Bool:
        {
          bool value = (opt.value[0].int_value != 0);
          tstr.format(ICON_FA_GEAR " {}", opt.ui_name);
          if (ToggleButton(tstr,
                           (opt.default_value[0].int_value != 0) ? FSUI_VSTR("Default: Enabled") :
                                                                   FSUI_VSTR("Default: Disabled"),
                           &value))
          {
            opt.value[0].int_value = (value != 0);
            PostProcessing::Config::SetStageOption(*bsi, section, stage_index, opt);
            SetPostProcessingSettingsChanged(bsi);
          }
        }
        break;

        case PostProcessing::ShaderOption::Type::Float:
        {
          tstr.format(ICON_FA_RULER_VERTICAL " {}###{}", opt.ui_name, opt.name);
          str.format(FSUI_FSTR("Value: {}"), opt.value[0].float_value);
          str.append(DOT_SEP);
          str.append_format(FSUI_FSTR("Default: {}"), opt.default_value[0].float_value);
          str.append(DOT_SEP);
          str.append_format(FSUI_FSTR("Minimum: {}"), opt.min_value[0].float_value);
          str.append(DOT_SEP);
          str.append_format(FSUI_FSTR("Maximum: {}"), opt.max_value[0].float_value);
          if (MenuButton(tstr, str))
            OpenFixedPopupDialog(tstr);

          if (IsFixedPopupDialogOpen(tstr) &&
              BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                                    LayoutScale(500.0f, 200.0f)))
          {
            BeginMenuButtons();

            const float end = ImGui::GetCurrentWindow()->WorkRect.GetWidth();

            ImGui::SetNextItemWidth(end);

            bool changed = false;
            switch (opt.vector_size)
            {
              case 1:
              {
                changed = ImGui::SliderFloat("##value", &opt.value[0].float_value, opt.min_value[0].float_value,
                                             opt.max_value[0].float_value);
              }
              break;

              case 2:
              {
                changed = ImGui::SliderFloat2("##value", &opt.value[0].float_value, opt.min_value[0].float_value,
                                              opt.max_value[0].float_value);
              }
              break;

              case 3:
              {
                changed = ImGui::SliderFloat3("##value", &opt.value[0].float_value, opt.min_value[0].float_value,
                                              opt.max_value[0].float_value);
              }
              break;

              case 4:
              {
                changed = ImGui::SliderFloat4("##value", &opt.value[0].float_value, opt.min_value[0].float_value,
                                              opt.max_value[0].float_value);
              }
              break;
            }

            if (changed)
            {
              PostProcessing::Config::SetStageOption(*bsi, section, stage_index, opt);
              SetPostProcessingSettingsChanged(bsi);
            }

            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
            if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
              CloseFixedPopupDialog();

            EndMenuButtons();

            EndFixedPopupDialog();
          }
        }
        break;

        case PostProcessing::ShaderOption::Type::Int:
        {
          tstr.format(ICON_FA_RULER_VERTICAL " {}##{}", opt.ui_name, opt.name);
          str.format(FSUI_FSTR("Value: {}"), opt.value[0].int_value);
          str.append(DOT_SEP);
          str.append_format(FSUI_FSTR("Default: {}"), opt.default_value[0].int_value);
          str.append(DOT_SEP);
          str.append_format(FSUI_FSTR("Minimum: {}"), opt.min_value[0].int_value);
          str.append(DOT_SEP);
          str.append_format(FSUI_FSTR("Maximum: {}"), opt.max_value[0].int_value);
          if (MenuButton(tstr, str))
            OpenFixedPopupDialog(tstr);

          if (IsFixedPopupDialogOpen(tstr) &&
              BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                                    LayoutScale(500.0f, 200.0f)))
          {
            BeginMenuButtons();

            const float end = ImGui::GetCurrentWindow()->WorkRect.GetWidth();
            bool changed = false;
            ImGui::SetNextItemWidth(end);
            switch (opt.vector_size)
            {
              case 1:
              {
                changed = ImGui::SliderInt("##value", &opt.value[0].int_value, opt.min_value[0].int_value,
                                           opt.max_value[0].int_value);
              }
              break;

              case 2:
              {
                changed = ImGui::SliderInt2("##value", &opt.value[0].int_value, opt.min_value[0].int_value,
                                            opt.max_value[0].int_value);
              }
              break;

              case 3:
              {
                changed = ImGui::SliderInt3("##value", &opt.value[0].int_value, opt.min_value[0].int_value,
                                            opt.max_value[0].int_value);
              }
              break;

              case 4:
              {
                changed = ImGui::SliderInt4("##value", &opt.value[0].int_value, opt.min_value[0].int_value,
                                            opt.max_value[0].int_value);
              }
              break;
            }

            if (changed)
            {
              PostProcessing::Config::SetStageOption(*bsi, section, stage_index, opt);
              SetPostProcessingSettingsChanged(bsi);
            }

            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
            if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
              CloseFixedPopupDialog();
            EndMenuButtons();

            EndFixedPopupDialog();
          }
        }
        break;

        default:
          break;
      }

#undef DOT_SEP
    }

    ImGui::PopID();
  }

  switch (postprocessing_action)
  {
    case POSTPROCESSING_ACTION_REMOVE:
    {
      const PostProcessingStageInfo& si = s_settings_locals.postprocessing_stages[postprocessing_action_index];
      ShowToast(OSDMessageType::Quick, {},
                fmt::format(FSUI_FSTR("Removed stage {} ({})."), postprocessing_action_index + 1, si.name));
      PostProcessing::Config::RemoveStage(*bsi, section, postprocessing_action_index);
      PopulatePostProcessingChain(*bsi, section);
      SetPostProcessingSettingsChanged(bsi);
    }
    break;
    case POSTPROCESSING_ACTION_MOVE_UP:
    {
      PostProcessing::Config::MoveStageUp(*bsi, section, postprocessing_action_index);
      PopulatePostProcessingChain(*bsi, section);
      SetPostProcessingSettingsChanged(bsi);
    }
    break;
    case POSTPROCESSING_ACTION_MOVE_DOWN:
    {
      PostProcessing::Config::MoveStageDown(*bsi, section, postprocessing_action_index);
      PopulatePostProcessingChain(*bsi, section);
      SetPostProcessingSettingsChanged(bsi);
    }
    break;
    default:
      break;
  }

  MenuHeading(FSUI_VSTR("Border Overlay"));

  {
    const std::optional<TinyString> preset_name =
      bsi->GetOptionalTinyStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName",
                                      IsEditingGameSettings(bsi) ? std::nullopt : std::make_optional(""));
    const bool is_null = !preset_name.has_value();
    const bool is_none = (!is_null && preset_name->empty());
    const bool is_custom = (!is_null && preset_name.value() == "Custom");
    const std::string_view visible_value =
      is_null ? FSUI_VSTR("Use Global Setting") :
                (is_none ? FSUI_VSTR("None") : (is_custom ? FSUI_VSTR("Custom") : preset_name->view()));
    if (MenuActionButton(
          FSUI_ICONVSTR(ICON_FA_BORDER_ALL, "Selected Preset"),
          FSUI_VSTR("Select from the list of preset borders, or manually specify a custom configuration."),
          visible_value))
    {
      std::vector<std::string> preset_names = VideoPresenter::EnumerateBorderOverlayPresets();
      ChoiceDialogOptions options;
      options.reserve(preset_names.size() + 2 + BoolToUInt32(IsEditingGameSettings(bsi)));
      if (IsEditingGameSettings(bsi))
        options.emplace_back(FSUI_STR("Use Global Setting"), is_null);
      options.emplace_back(FSUI_STR("None"), is_none);
      options.emplace_back(FSUI_STR("Custom"), is_custom);
      for (std::string& name : preset_names)
      {
        const bool is_selected = (preset_name.has_value() && preset_name.value() == name);
        options.emplace_back(std::move(name), is_selected);
      }

      OpenChoiceDialog(FSUI_ICONVSTR(ICON_FA_BORDER_ALL, "Border Overlay"), false, std::move(options),
                       [game_settings = IsEditingGameSettings(bsi)](s32 index, const std::string& title, bool) mutable {
                         if (index < 0)
                           return;

                         const auto lock = Core::GetSettingsLock();
                         SettingsInterface* const bsi = GetEditingSettingsInterface(game_settings);
                         const s32 offset = static_cast<s32>(BoolToUInt32(game_settings));
                         if (game_settings && index == 0)
                         {
                           bsi->DeleteValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName");
                         }
                         else
                         {
                           const char* new_value =
                             (index == (offset + 0)) ? "" : ((index == (offset + 1)) ? "Custom" : title.c_str());
                           bsi->SetStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName", new_value);
                         }
                         SetPostProcessingSettingsChanged(bsi);
                       });
    }

    if (is_custom)
    {
      if (MenuButton(FSUI_ICONVSTR(ICON_FA_IMAGE, "Image Path"),
                     GetEffectiveTinyStringSetting(bsi, Settings::BORDER_OVERLAY_SECTION_NAME, "ImagePath", "")))
      {
        OpenFileSelector(FSUI_ICONVSTR(ICON_FA_IMAGE, "Image Path"), GetImageFilters(), {},
                         [game_settings = IsEditingGameSettings(bsi)](const std::string& path) {
                           if (path.empty())
                             return;

                           SettingsInterface* const bsi = GetEditingSettingsInterface(game_settings);
                           bsi->SetStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "ImagePath", path.c_str());
                           SetPostProcessingSettingsChanged(bsi);
                         });
      }

      reload_pending |=
        DrawIntRectSetting(bsi, FSUI_ICONVSTR(ICON_FA_BORDER_ALL, "Display Area"),
                           FSUI_VSTR("Determines the area of the overlay image that the display will be drawn within."),
                           Settings::BORDER_OVERLAY_SECTION_NAME, "DisplayStartX", 0, "DisplayStartY", 0, "DisplayEndX",
                           0, "DisplayEndY", 0, 0, 16384, "%dpx");

      reload_pending |=
        DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BLENDER, "Alpha Blending"),
                          FSUI_VSTR("If enabled, the transparency of the overlay image will be applied."),
                          Settings::BORDER_OVERLAY_SECTION_NAME, "AlphaBlend", false);

      reload_pending |= DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_BLENDER, "Destination Alpha Blending"),
        FSUI_VSTR("If enabled, the display will be blended with the transparency of the overlay image."),
        Settings::BORDER_OVERLAY_SECTION_NAME, "DestinationAlphaBlend", false);
    }
  }

  EndMenuButtons();

  if (reload_pending)
    SetPostProcessingSettingsChanged(bsi);
}

void FullscreenUI::DrawAudioSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  BeginMenuButtons();

  MenuHeading(FSUI_VSTR("Audio Control"));
  ResetFocusHere();

  DrawIntRangeSetting(bsi, FSUI_ICONVSTR(ICON_FA_VOLUME_HIGH, "Output Volume"),
                      FSUI_VSTR("Controls the volume of the audio played on the host."), Settings::AUDIO_SECTION_NAME,
                      "OutputVolume", 100, 0, 200, "%d%%");
  DrawIntRangeSetting(bsi, FSUI_ICONVSTR(ICON_FA_FORWARD, "Fast Forward Volume"),
                      FSUI_VSTR("Controls the volume of the audio played on the host when fast forwarding."),
                      Settings::AUDIO_SECTION_NAME, "FastForwardVolume", 100, 0, 200, "%d%%");
  DrawIntRangeSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_MUSIC, "CD Audio Volume"),
    FSUI_VSTR("Controls the volume of CD-DA and XA audio from the CD-ROM, relative to the rest of the game's audio."),
    Settings::CDROM_SECTION_NAME, "CDAudioVolume", 100, 0, 200, "%d%%");
  DrawIntRangeSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_VOLUME_LOW, "Menu Volume"),
    FSUI_VSTR("Controls the volume of sound effects played by the Big Picture UI and achievement notifications."),
    Settings::AUDIO_SECTION_NAME, "SoundEffectVolume", 100, 0, 200, "%d%%");
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_VOLUME_XMARK, "Mute Game Audio"),
                    FSUI_VSTR("Prevents the game from producing any audible sound."), Settings::AUDIO_SECTION_NAME,
                    "OutputMuted", false);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_COMPACT_DISC, "Mute CD Audio"),
                    FSUI_VSTR("Forcibly mutes both CD-DA and XA audio from the CD-ROM. Can be used to "
                              "disable background music in some games."),
                    Settings::CDROM_SECTION_NAME, "MuteCDAudio", false);

  MenuHeading(FSUI_VSTR("Backend Settings"));

  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_PF_SPEAKER, "Audio Backend"),
    FSUI_VSTR("The audio backend determines how frames produced by the emulator are submitted to the host."),
    Settings::AUDIO_SECTION_NAME, "Backend", AudioStream::DEFAULT_BACKEND, &AudioStream::ParseBackendName,
    &AudioStream::GetBackendName, &AudioStream::GetBackendDisplayName, AudioBackend::Count);
  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_PF_SFX_SOUND_EFFECT_NOISE, "Stretch Mode"),
                  FSUI_CSTR("Determines quality of audio when not running at 100% speed."),
                  Settings::AUDIO_SECTION_NAME, "StretchMode", Settings::DEFAULT_AUDIO_STRETCH_MODE,
                  &Settings::ParseAudioStretchMode, &Settings::GetAudioStretchModeName,
                  &Settings::GetAudioStretchModeDisplayName, AudioStretchMode::Count);

  DrawIntSpinBoxSetting(bsi, FSUI_ICONVSTR(ICON_FA_BUCKET, "Buffer Size"),
                        FSUI_VSTR("Determines the amount of audio buffered before being pulled by the host API."),
                        Settings::AUDIO_SECTION_NAME, "BufferMS", Settings::DEFAULT_AUDIO_BUFFER_MS, 10, 500, 5,
                        FSUI_CSTR("%d ms"));
  if (!GetEffectiveBoolSetting(bsi, Settings::AUDIO_SECTION_NAME, "OutputLatencyMinimal",
                               Settings::DEFAULT_AUDIO_OUTPUT_LATENCY_MINIMAL))
  {
    DrawIntSpinBoxSetting(
      bsi, FSUI_ICONVSTR(ICON_FA_STOPWATCH_20, "Output Latency"),
      FSUI_VSTR("Determines how much latency there is between the audio being picked up by the host API, and "
                "played through speakers."),
      Settings::AUDIO_SECTION_NAME, "OutputLatencyMS", Settings::DEFAULT_AUDIO_OUTPUT_LATENCY_MS, 1, 500, 1,
      FSUI_CSTR("%d ms"));
  }
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_STOPWATCH, "Minimal Output Latency"),
                    FSUI_VSTR("When enabled, the minimum supported output latency will be used for the host API."),
                    Settings::AUDIO_SECTION_NAME, "OutputLatencyMinimal",
                    Settings::DEFAULT_AUDIO_OUTPUT_LATENCY_MINIMAL);

  MenuHeading(FSUI_VSTR("Surround Decoding"));

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_EAR_LISTEN, "Speaker Layout"),
                  FSUI_VSTR("Decodes matrix-encoded surround from the stereo output to quadraphonic or 5.1 speakers."),
                  Settings::AUDIO_SECTION_NAME, "SurroundMode", Settings::DEFAULT_AUDIO_SURROUND_MODE,
                  &AudioMatrixDecoder::ParseMode, &AudioMatrixDecoder::GetModeName,
                  &AudioMatrixDecoder::GetModeDisplayName, AudioSurroundMode::Count);
  const bool surround_enabled =
    (AudioMatrixDecoder::ParseMode(GetEffectiveTinyStringSetting(bsi, Settings::AUDIO_SECTION_NAME, "SurroundMode"))
       .value_or(Settings::DEFAULT_AUDIO_SURROUND_MODE) != AudioSurroundMode::Disabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_DRUM, "Enable LFE Channel"),
                    FSUI_VSTR("Sends low frequencies to the LFE (subwoofer) channel."), Settings::AUDIO_SECTION_NAME,
                    "SurroundLFE", Settings::DEFAULT_AUDIO_SURROUND_LFE, surround_enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_WIND, "Send Ambience to Rear Channels"),
                    FSUI_VSTR("Sends the diffuse stereo component of the audio to the rear speakers."),
                    Settings::AUDIO_SECTION_NAME, "SurroundRearAmbience",
                    Settings::DEFAULT_AUDIO_SURROUND_REAR_AMBIENCE, surround_enabled);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_CHART_SIMPLE, "Multi-Band Steering"),
    FSUI_VSTR("Steers low, mid and high frequencies separately, to better separate simultaneous sounds."),
    Settings::AUDIO_SECTION_NAME, "SurroundMultiBand", Settings::DEFAULT_AUDIO_SURROUND_MULTIBAND, surround_enabled);

  MenuHeading(FSUI_VSTR("Time Stretching"));

  const bool time_stretch_enabled =
    (Settings::ParseAudioStretchMode(GetEffectiveTinyStringSetting(bsi, Settings::AUDIO_SECTION_NAME, "StretchMode"))
       .value_or(Settings::DEFAULT_AUDIO_STRETCH_MODE) == AudioStretchMode::TimeStretch);
  DrawIntRangeSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_RULER, "Sequence Length"),
    FSUI_VSTR(
      "Determines how long individual sequences are. Longer sequences can improve quality but increase latency."),
    Settings::AUDIO_SECTION_NAME, "StretchSequenceLengthMS", Settings::DEFAULT_AUDIO_STRETCH_SEQUENCE_LENGTH, 20, 100,
    FSUI_CSTR("%d ms"), time_stretch_enabled);
  DrawIntRangeSetting(bsi, FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "Seek Window"),
                      FSUI_VSTR("Controls how wide a window is searched for the best position to join sequences."),
                      Settings::AUDIO_SECTION_NAME, "StretchSeekWindowMS", Settings::DEFAULT_AUDIO_STRETCH_SEEKWINDOW,
                      10, 30, FSUI_CSTR("%d ms"), time_stretch_enabled);
  DrawIntRangeSetting(bsi, FSUI_ICONVSTR(ICON_FA_LAYER_GROUP, "Overlap"),
                      FSUI_VSTR("Specifies how long consecutive sequences are overlapped when mixed back together."),
                      Settings::AUDIO_SECTION_NAME, "StretchOverlapMS", Settings::DEFAULT_AUDIO_STRETCH_OVERLAP, 5, 15,
                      FSUI_CSTR("%d ms"), time_stretch_enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_BOLT, "Use Quick Seek"),
                    FSUI_VSTR("Reduces CPU usage of time stretching at a minor cost to audio quality."),
                    Settings::AUDIO_SECTION_NAME, "StretchUseQuickSeek", Settings::DEFAULT_AUDIO_STRETCH_USE_QUICKSEEK,
                    time_stretch_enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FILTER, "Use Anti-Aliasing Filter"),
                    FSUI_VSTR("Enables an anti-aliasing filter used by the pitch transposer."),
                    Settings::AUDIO_SECTION_NAME, "StretchUseAAFilter", Settings::DEFAULT_AUDIO_STRETCH_USE_AA_FILTER,
                    time_stretch_enabled);

  EndMenuButtons();
}

void FullscreenUI::DrawAchievementsSettingsHeader(SettingsInterface* bsi,
                                                  std::unique_lock<Threading::Mutex>& settings_lock)
{
  ImDrawList* const dl = ImGui::GetWindowDrawList();

  const float panel_height = LayoutScale(100.0f);
  const float panel_rounding = LayoutScale(20.0f);
  const float spacing = LayoutScale(10.0f);
  const float line_spacing = LayoutScale(5.0f);
  const float badge_size = LayoutScale(60.0f);
  const ImGuiStyle& style = ImGui::GetStyle();

  const ImVec2 bg_pos = ImGui::GetCursorScreenPos() + ImVec2(0.0f, spacing * 2.0f);
  const ImVec2 bg_size = ImVec2(ImGui::GetContentRegionAvail().x, LayoutScale(100.0f));
  dl->AddRectFilled(bg_pos, bg_pos + bg_size, ImGui::GetColorU32(ModAlpha(DarkerColor(UIStyle.BackgroundColor), 0.5f)),
                    panel_rounding);

  // must be after background rect
  BeginMenuButtons();

  ImVec2 pos = bg_pos + ImVec2(panel_rounding, panel_rounding);
  const float max_content_width = bg_size.x - panel_rounding;

  TinyString tstr;
  SmallString sstr;

  const ImVec2 pos_backup = ImGui::GetCursorPos();
  const SettingsInterface* const base_si = Core::GetBaseSettingsLayer();
  const bool logged_in = (base_si->ContainsValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Token"));
  {
    std::string_view badge_path = base_si->GetStringViewValue(Settings::ACHIEVEMENTS_SECTION_NAME, "AvatarURL");
    if (badge_path.empty())
      badge_path = "images/ra-generic-user.png";

    if (GPUTexture* badge_tex = GetCachedTextureAsync(badge_path))
    {
      const ImRect badge_rect = CenterImage(ImRect(pos, pos + ImVec2(badge_size, badge_size)), badge_tex);
      dl->AddImage(reinterpret_cast<ImTextureID>(GetCachedTextureAsync(badge_path)), badge_rect.Min, badge_rect.Max);
    }

    pos.x += badge_size + LayoutScale(15.0f);

    if (logged_in)
      tstr = base_si->GetStringViewValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Username");
    else
      tstr = FSUI_VSTR("Not Logged In");

    // avoid locking order issues
    settings_lock.unlock();
    {
      const auto lock = Achievements::GetLock();

      if (!Achievements::IsLoggedIn())
      {
        if (Achievements::IsLoggedInOrLoggingIn())
          tstr = FSUI_VSTR("Logging In...");

        if (logged_in)
          sstr = FSUI_VSTR("Enable Achievements to see your user summary.");
        else
          sstr = FSUI_VSTR("To use achievements, please log in with your retroachievements.org account.");
      }
      else
      {
        const auto [points, casual_points] = Achievements::GetLoggedInUserPoints();
        sstr.format(TRANSLATE_FS("Achievements", "Score: {} ({} casual)"), points, casual_points);
      }

      RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, pos,
                                pos + ImVec2(max_content_width - pos.x, UIStyle.LargeFontSize),
                                ImGui::GetColorU32(ImGuiCol_Text), tstr);

      pos.y += UIStyle.LargeFontSize + line_spacing;

      RenderAutoLabelText(dl, UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight,
                          UIStyle.BoldFontWeight, pos, pos + ImVec2(max_content_width - pos.x, UIStyle.LargeFontSize),
                          ImGui::GetColorU32(ImGuiCol_Text), sstr, ':');
    }
    settings_lock.lock();
  }

  if (!IsEditingGameSettings(bsi))
  {
    if (logged_in)
      FormatIconString(tstr, ICON_FA_KEY, FSUI_VSTR("Logout"));
    else
      FormatIconString(tstr, ICON_FA_KEY, FSUI_VSTR("Login"));

    const ImVec2 login_logout_button_size =
      UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f, IMSTR_START_END(tstr)) +
      style.FramePadding * 2.0f;
    const ImVec2 login_logout_button_pos =
      ImVec2(bg_pos.x + bg_size.x - panel_rounding - login_logout_button_size.x - LayoutScale(10.0f),
             bg_pos.y + ((panel_height - UIStyle.LargeFontSize - (style.FramePadding.y * 2.0f)) * 0.5f));

    ImGui::SetCursorPos(login_logout_button_pos);

    bool visible, hovered;
    const bool clicked = MenuButtonFrame(
      "login_logout", true, ImRect(login_logout_button_pos, login_logout_button_pos + login_logout_button_size),
      &visible, &hovered);
    if (visible)
    {
      const ImRect text_bb = ImRect(login_logout_button_pos + style.FramePadding,
                                    login_logout_button_pos + login_logout_button_size - style.FramePadding);
      RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, text_bb.Min,
                                text_bb.Max, ImGui::GetColorU32(ImGuiCol_Text), tstr, nullptr, ImVec2(0.0f, 0.0f), 0.0f,
                                &text_bb);
    }

    if (clicked)
    {
      if (logged_in)
        Host::RunOnCoreThread(&Achievements::Logout);
      else
      {
        OpenCustomDialog("##achievements_login", LAYOUT_LARGE_POPUP_PADDING, LAYOUT_LARGE_POPUP_ROUNDING,
                         ImVec2(600.0f, 0.0f), ImVec2(0.0f, 250.0f), &DrawAchievementsLoginWindow, []() {
                           // NOTE: Deliberately memset()'ed because it's credentials.
                           std::memset(s_settings_locals.achievements_login_username, 0,
                                       sizeof(s_settings_locals.achievements_login_username));
                           std::memset(s_settings_locals.achievements_login_password, 0,
                                       sizeof(s_settings_locals.achievements_login_password));
                           s_settings_locals.achievements_login_error.reset();
                         });
      }
    }
  }

  ImGui::SetCursorPos(ImVec2(pos_backup.x, pos_backup.y + panel_height + (spacing * 3.0f)));
}

void FullscreenUI::DrawAchievementsSettingsPage(std::unique_lock<Threading::Mutex>& settings_lock)
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  DrawAchievementsSettingsHeader(bsi, settings_lock);

  ResetFocusHere();
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_TROPHY, "Enable Achievements"),
                    FSUI_VSTR("When enabled and logged in, DuckStation will scan for achievements on startup."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "Enabled", false);

  const bool enabled = GetEffectiveBoolSetting(bsi, Settings::ACHIEVEMENTS_SECTION_NAME, "Enabled", false);

  if (DrawToggleSetting(
        bsi, FSUI_ICONVSTR(ICON_FA_HAT_COWBOY, "Hardcore Mode"),
        FSUI_VSTR("\"Challenge\" mode for achievements, including leaderboard tracking. Disables save state, "
                  "cheats, and slowdown functions."),
        Settings::ACHIEVEMENTS_SECTION_NAME, "ChallengeMode", false, enabled))
  {
    if (VideoThread::HasGPUBackend() && bsi->GetBoolValue(Settings::ACHIEVEMENTS_SECTION_NAME, "ChallengeMode", false))
    {
      // prevent locking order deadlock
      settings_lock.unlock();
      const auto lock = Achievements::GetLock();
      if (Achievements::HasActiveGame())
      {
        OpenConfirmMessageDialog(
          ICON_EMOJI_INFORMATION, FSUI_ICONVSTR(ICON_FA_HAT_COWBOY, "Hardcore Mode"),
          FSUI_STR(
            "Hardcore mode will not be enabled until the game is restarted. Do you want to restart the game now?"),
          [](bool result) {
            if (result)
              Host::RunOnCoreThread(&System::ResetSystem);
          });
      }
      settings_lock.lock();
    }
  }

  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_USER_LOCK, "Spectator Mode"),
                    FSUI_VSTR("When enabled, DuckStation will assume all achievements are locked and not send any "
                              "unlock notifications to the server."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "SpectatorMode", false, enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_ARROW_ROTATE_RIGHT, "Encore Mode"),
                    FSUI_VSTR("When enabled, each session will behave as if no achievements have been unlocked."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "EncoreMode", false,
                    enabled &&
                      !GetEffectiveBoolSetting(bsi, Settings::ACHIEVEMENTS_SECTION_NAME, "SpectatorMode", false));
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_FLASK_VIAL, "Track Unpromoted Achievements"),
                    FSUI_VSTR("When enabled, DuckStation will track unpromoted achievements. Unlocks will be saved "
                              "locally and not sent to RetroAchievements."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "UnofficialTestMode", false, enabled);

  MenuHeading(FSUI_VSTR("Notifications"));

  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_BELL, "Achievement Notifications"),
    FSUI_VSTR("Displays popup messages on events such as achievement unlocks and leaderboard submissions."),
    Settings::ACHIEVEMENTS_SECTION_NAME, "Notifications", true, enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_LIST_OL, "Leaderboard Notifications"),
                    FSUI_VSTR("Displays popup messages when starting, submitting, or failing a leaderboard challenge."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "LeaderboardNotifications", true, enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_STOPWATCH, "Leaderboard Trackers"),
                    FSUI_VSTR("Shows a timer in the selected location when leaderboard challenges are active."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "LeaderboardTrackers", true, enabled);
  DrawToggleSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_MUSIC, "Sound Effects"),
    FSUI_VSTR("Plays sound effects for events such as achievement unlocks and leaderboard submissions."),
    Settings::ACHIEVEMENTS_SECTION_NAME, "SoundEffects", true, enabled);
  DrawToggleSetting(bsi, FSUI_ICONVSTR(ICON_FA_DOWNLOAD, "Prefetch Badges"),
                    FSUI_VSTR("Downloads all locked achievement badges while starting the game. This will reduce "
                              "delays in the images being shown when unlocking achievements."),
                    Settings::ACHIEVEMENTS_SECTION_NAME, "PrefetchBadges", Settings::DEFAULT_ACHIEVEMENT_BADGE_PREFETCH,
                    enabled);

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_ENVELOPE, "Notification Location"),
                  FSUI_VSTR("Selects the screen location for achievement and leaderboard notifications."),
                  Settings::ACHIEVEMENTS_SECTION_NAME, "NotificationLocation",
                  Settings::DEFAULT_ACHIEVEMENT_NOTIFICATION_LOCATION, &Settings::ParseNotificationLocation,
                  &Settings::GetNotificationLocationName, &Settings::GetNotificationLocationDisplayName,
                  NotificationLocation::MaxCount, enabled);

  const auto draw_scale_setting = [&bsi, &enabled](const char* key, std::string_view title, std::string_view summary,
                                                   std::string_view custom_title, std::string_view custom_summary) {
    const bool game_settings = IsEditingGameSettings(bsi);
    const std::optional<int> value = bsi->GetOptionalIntValue(
      Settings::ACHIEVEMENTS_SECTION_NAME, key,
      game_settings ? std::nullopt : std::optional<int>(Settings::ACHIEVEMENT_NOTIFICATION_SCALE_AUTO));
    const bool is_custom = (value.has_value() && value.value() > 0);

    std::string_view mode_text;
    if (!value.has_value())
      mode_text = FSUI_VSTR("Use Global Setting");
    else if (value.value() < 0)
      mode_text = FSUI_VSTR("Use OSD Scale");
    else if (value.value() == Settings::ACHIEVEMENT_NOTIFICATION_SCALE_AUTO)
      mode_text = FSUI_VSTR("Automatic");
    else
      mode_text = FSUI_VSTR("Custom");

    if (MenuActionButton(title, summary, mode_text, true, enabled))
    {
      DropdownDialogOptions options;
      if (game_settings)
        options.emplace_back(FSUI_STR("Use Global Setting"), !value.has_value());
      options.emplace_back(FSUI_STR("Automatic"),
                           value.has_value() && value.value() == Settings::ACHIEVEMENT_NOTIFICATION_SCALE_AUTO);
      options.emplace_back(FSUI_STR("Use OSD Scale"), value.has_value() && value.value() < 0);
      options.emplace_back(FSUI_STR("Custom"), is_custom);

      OpenDropdownDialog(title, std::move(options), [key, game_settings](s32 index, const std::string& title) {
        if (index < 0)
          return;

        const auto lock = Core::GetSettingsLock();
        SettingsInterface* bsi = GetEditingSettingsInterface(game_settings);
        const s32 offset = static_cast<s32>(BoolToUInt32(game_settings));

        if (game_settings && index == 0)
          bsi->DeleteValue(Settings::ACHIEVEMENTS_SECTION_NAME, key);
        else if (index == offset + 0)
          bsi->SetIntValue(Settings::ACHIEVEMENTS_SECTION_NAME, key, 0);
        else if (index == offset + 1)
          bsi->SetIntValue(Settings::ACHIEVEMENTS_SECTION_NAME, key, -1);
        else if (index == offset + 2)
          bsi->SetIntValue(Settings::ACHIEVEMENTS_SECTION_NAME, key, 100);

        SetSettingsChanged(bsi);
      });
    }

    if (is_custom)
      DrawIntSpinBoxSetting(bsi, custom_title, custom_summary, Settings::ACHIEVEMENTS_SECTION_NAME, key, 100, 1, 500, 1,
                            "%d%%", enabled);
  };
  draw_scale_setting("NotificationScale", FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "Notification Size"),
                     FSUI_VSTR("Determines the size of achievement notification popups."),
                     FSUI_ICONVSTR(ICON_FA_EXPAND, "Custom Notification Scale"),
                     FSUI_VSTR("Sets the custom scale percentage for achievement notifications."));

  MenuHeading(FSUI_VSTR("Progress Tracking"));

  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_TEMPERATURE_ARROW_UP, "Challenge Indicators"),
    FSUI_VSTR("Shows a notification or icons in the selected location when a challenge/primed achievement is active."),
    Settings::ACHIEVEMENTS_SECTION_NAME, "ChallengeIndicatorMode",
    Settings::DEFAULT_ACHIEVEMENT_CHALLENGE_INDICATOR_MODE, &Settings::ParseAchievementChallengeIndicatorMode,
    &Settings::GetAchievementChallengeIndicatorModeName, &Settings::GetAchievementChallengeIndicatorModeDisplayName,
    AchievementChallengeIndicatorMode::MaxCount, enabled);
  DrawEnumSetting(
    bsi, FSUI_ICONVSTR(ICON_FA_BARS_PROGRESS, "Progress Indicators"),
    FSUI_VSTR("Shows a popup in the selected location when progress towards a measured achievement changes."),
    Settings::ACHIEVEMENTS_SECTION_NAME, "ProgressIndicatorMode", Settings::DEFAULT_ACHIEVEMENT_PROGRESS_INDICATOR_MODE,
    &Settings::ParseAchievementProgressIndicatorMode, &Settings::GetAchievementProgressIndicatorModeName,
    &Settings::GetAchievementProgressIndicatorModeDisplayName, AchievementProgressIndicatorMode::MaxCount, enabled);

  DrawEnumSetting(bsi, FSUI_ICONVSTR(ICON_FA_LOCATION_DOT, "Indicator Location"),
                  FSUI_VSTR("Selects the screen location for challenge/progress indicators, and leaderboard trackers."),
                  Settings::ACHIEVEMENTS_SECTION_NAME, "IndicatorLocation",
                  Settings::DEFAULT_ACHIEVEMENT_INDICATOR_LOCATION, &Settings::ParseNotificationLocation,
                  &Settings::GetNotificationLocationName, &Settings::GetNotificationLocationDisplayName,
                  NotificationLocation::MaxCount, enabled);
  draw_scale_setting("IndicatorScale", FSUI_ICONVSTR(ICON_FA_MAGNIFYING_GLASS, "Indicator Scale"),
                     FSUI_VSTR("Determines the size of challenge/progress indicators."),
                     FSUI_ICONVSTR(ICON_FA_EXPAND, "Custom Indicator Scale"),
                     FSUI_VSTR("Sets the custom scale percentage for challenge/progress indicators."));

  if (!IsEditingGameSettings(bsi))
  {
    MenuHeading(FSUI_VSTR("Operations"));

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_ARROWS_ROTATE, "Refresh Achievement Database"),
                   FSUI_VSTR("Updates the database for achievements shown in the game list."), enabled))
    {
      StartAchievementsDatabaseRefresh();
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_RULER_HORIZONTAL, "Refresh Achievement Progress"),
                   FSUI_VSTR("Refreshes the list of unlocked achievements."), enabled))
    {
      StartAchievementsProgressRefresh();
    }

    if (MenuButton(FSUI_ICONVSTR(ICON_FA_TRASH, "Clear Web Cache"),
                   FSUI_VSTR("Clears all cached images in the web cache."), enabled))
    {
      ClearWebCache();
    }

    SmallString str;

    if (bsi->ContainsValue(Settings::ACHIEVEMENTS_SECTION_NAME, "Token"))
    {
      const TinyString ts_string = Host::FormatRelativeDateTime(
        static_cast<std::time_t>(StringUtil::FromCharsExact<s64>(
                                   bsi->GetTinyStringValue(Settings::ACHIEVEMENTS_SECTION_NAME, "LoginTimestamp", "0"))
                                   .value_or(0)),
        false, false);
      str.format(fmt::runtime(FSUI_ICONVSTR(ICON_FA_USER_CLOCK, "Login token generated {}")), ts_string);
      MenuButtonWithoutSummary(str, false);
    }

    if (const ObjectArchive& cache = HTTPCache::GetCacheArchive(); cache.IsOpen())
    {
      const u64 size = cache.GetTotalSize();
      const u64 object_size = cache.GetTotalObjectSize();
      const size_t count = cache.GetSize();

      str.format(fmt::runtime(FSUI_ICONVSTR(ICON_FA_GLOBE, "Web Cache Size: {0} ({1} in {2} objects)")),
                 Host::FormatByteSize(size), Host::FormatByteSize(object_size), count);
      MenuButtonWithoutSummary(str, false);
    }
  }

  EndMenuButtons();
}

void FullscreenUI::DrawAchievementsLoginWindow()
{
  static constexpr const char* LOGIN_PROGRESS_NAME = "AchievementsLogin";

  static constexpr std::string_view ra_title = "RetroAchivements";
  const ImVec2 ra_title_size = UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f,
                                                           IMSTR_START_END(ra_title));
  const float ra_title_spacing = LayoutScale(10.0f);
  const ImVec2 ra_logo_size = ImVec2(UIStyle.LargeFontSize * 2.0f, UIStyle.LargeFontSize);
  const ImRect ra_logo_rect = CenterImage(ra_logo_size, ImVec2(454.0f, 245.0f));
  GPUTexture* const ra_logo = GetCachedTexture(Achievements::RA_LOGO_SVG_ICON_NAME, ra_logo_rect.GetSize());
  const ImRect work_rect = ImGui::GetCurrentWindow()->WorkRect;
  const float indent = (work_rect.GetWidth() - (ra_logo_size.x + ra_title_spacing + ra_title_size.x)) * 0.5f;
  ImDrawList* const dl = ImGui::GetWindowDrawList();
  const ImVec2 ra_logo_pos = work_rect.Min + ImVec2(indent, 0.0f);
  dl->AddImage(ra_logo, ra_logo_pos + ra_logo_rect.Min, ra_logo_pos + ra_logo_rect.Max);
  const ImVec2 title_pos = ra_logo_pos + ImVec2(ra_logo_size.x + ra_title_spacing, 0.0f);
  RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, title_pos,
                            title_pos + ra_title_size, ImGui::GetColorU32(ImGuiCol_Text), ra_title, &ra_title_size);

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ra_logo_size.y + LayoutScale(15.0f));

  ImGui::PushStyleColor(ImGuiCol_Text, DarkerColor(ImGui::GetStyle().Colors[ImGuiCol_Text]));
  ImGui::PushFont(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.NormalFontWeight);

  if (!s_settings_locals.achievements_login_error)
  {
    ImGui::TextWrapped(
      FSUI_CSTR("Please enter your user name and password for retroachievements.org below. Your password will "
                "not be saved in DuckStation, an access token will be generated and used instead."));
  }
  else
  {
    ImGui::TextWrapped("%s", s_settings_locals.achievements_login_error->c_str());
  }

  ImGui::PopFont();
  ImGui::PopStyleColor();

  ImGui::ItemSize(ImVec2(0.0f, LayoutScale(LAYOUT_MENU_BUTTON_SPACING * 2.0f)));

  const bool is_logging_in = IsBackgroundProgressDialogOpen(LOGIN_PROGRESS_NAME);
  BeginMenuButtons();

  const float item_width = LayoutScale(550.0f);
  const ImGuiInputTextFlags extra_username_flags =
    ((ImGui::IsWindowAppearing() && ResetFocusHere()) ? ImGuiInputTextFlags_AlwaysActivate : 0) |
    (is_logging_in ? ImGuiInputTextFlags_ReadOnly : 0);

  ImGui::SetCursorPosX((ImGui::GetWindowWidth() - item_width) * 0.5f);
  InputTextWithIcon("##username", ICON_FA_ID_CARD, FSUI_CSTR("User Name"),
                    s_settings_locals.achievements_login_username,
                    sizeof(s_settings_locals.achievements_login_username), item_width, ImGui::GetFontSize(),
                    UIStyle.NormalFontWeight, extra_username_flags);
  ImGui::NextColumn();

  ImGui::SetCursorPosX((ImGui::GetWindowWidth() - item_width) * 0.5f);
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));
  InputTextWithIcon(
    "##password", ICON_FA_KEY, FSUI_CSTR("Password"), s_settings_locals.achievements_login_password,
    sizeof(s_settings_locals.achievements_login_password), item_width, ImGui::GetFontSize(), UIStyle.NormalFontWeight,
    is_logging_in ? (ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_Password) : ImGuiInputTextFlags_Password);

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(15.0f));

  const bool login_enabled = (std::strlen(s_settings_locals.achievements_login_username) > 0 &&
                              std::strlen(s_settings_locals.achievements_login_password) > 0 && !is_logging_in);

  EndMenuButtons();
  BeginHorizontalMenuButtons(2);

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_KEY, "Login"), login_enabled))
  {
    OpenBackgroundProgressDialog(LOGIN_PROGRESS_NAME, FSUI_STR("Logging in to RetroAchievements..."), 0, 0, 0);

    Achievements::LoginAsync(
      s_settings_locals.achievements_login_username, s_settings_locals.achievements_login_password,
      [dialog_serial = GetCurrentDialogSerial()](bool result, std::string&& error_message,
                                                 Achievements::LoginResult&& data) {
        // callback runs on core thread
        DebugAssert(Host::IsOnCoreThread());
        if (result)
        {
          const auto settings_lock = Core::GetSettingsLock();
          Achievements::SaveLoginSettings(*Core::GetBaseSettingsLayer(), data);
          Host::CommitBaseSettingChanges();
        }

        VideoThread::RunOnThread([dialog_serial, result, error_message = std::move(error_message)]() {
          CloseBackgroundProgressDialog(LOGIN_PROGRESS_NAME);

          if (result)
          {
            CloseDialog(dialog_serial);
            return;
          }

          s_settings_locals.achievements_login_error = std::make_unique<std::string>(
            fmt::format(FSUI_FSTR("Login Failed.\nError: {}\nPlease check your username and password, and try again."),
                        error_message));
        });
      });
  }

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Cancel"), !is_logging_in))
    CloseCurrentDialog();

  EndHorizontalMenuButtons();
}

void FullscreenUI::StartAchievementsDatabaseRefresh()
{
  auto progress = OpenModalProgressDialog(FSUI_STR("Refresh Achievement Database"));

  Host::QueueAsyncTask([progress = progress.release()]() {
    Error error;
    const bool result = Achievements::RefreshGameList(progress, &error);
    Host::RunOnCoreThread([error = std::move(error), progress, result]() mutable {
      VideoThread::RunOnThread([error = std::move(error), progress, result]() mutable {
        delete progress;
        if (result)
        {
          ShowToast(OSDMessageType::Info, {}, FSUI_STR("Database updated."));
        }
        else
        {
          FullscreenUI::OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("Update Database"),
                                              error.TakeDescription());
        }
      });
    });
  });
}

void FullscreenUI::StartAchievementsProgressRefresh()
{
  auto progress = OpenModalProgressDialog(FSUI_STR("Refresh Achievement Progress"));

  Host::QueueAsyncTask([progress = progress.release()]() {
    Error error;
    const bool result = Achievements::RefreshAllProgressDatabase(progress, &error);
    Host::RunOnCoreThread([error = std::move(error), progress, result]() mutable {
      VideoThread::RunOnThread([error = std::move(error), progress, result]() mutable {
        delete progress;
        if (result)
        {
          ShowToast(OSDMessageType::Info, {}, FSUI_STR("Progress database updated."));
        }
        else
        {
          FullscreenUI::OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("Update Progress"),
                                              error.TakeDescription());
        }
      });
    });
  });
}

void FullscreenUI::ClearWebCache()
{
  Error error;
  if (HTTPCache::Clear(&error))
    ShowToast(OSDMessageType::Info, {}, FSUI_STR("Web cache cleared."));
  else
    FullscreenUI::OpenInfoMessageDialog(ICON_EMOJI_NO_ENTRY_SIGN, FSUI_STR("Clear Web Cache"), error.TakeDescription());
}

void FullscreenUI::DrawAdvancedSettingsPage()
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  BeginMenuButtons();

  MenuHeading(FSUI_VSTR("Interface Settings"));
  ResetFocusHere();

  DrawIntSpinBoxSetting(
    bsi, FSUI_VSTR("Texture Cache Size"),
    FSUI_VSTR("Maximum amount of video memory used to cache cover art and other images in the Big Picture UI."),
    Settings::INTERFACE_SECTION_NAME, "FullscreenUITextureCacheSize", DEFAULT_TEXTURE_CACHE_SIZE_MB, 256, 4096, 64,
    FSUI_CSTR("%d MB"), true,
    []() { Host::RunOnCoreThread([]() { VideoThread::RunOnThread(&FullscreenUI::UpdateWidgetsSettings); }); });

  MenuHeading(FSUI_VSTR("Logging Settings"));

  DrawEnumSetting(bsi, FSUI_VSTR("Log Level"),
                  FSUI_VSTR("Sets the verbosity of messages logged. Higher levels will log more messages."),
                  Settings::LOGGING_SECTION_NAME, "LogLevel", Log::DEFAULT_LOG_LEVEL, &Settings::ParseLogLevelName,
                  &Settings::GetLogLevelName, &Settings::GetLogLevelDisplayName, Log::Level::MaxCount);
  DrawToggleSetting(bsi, FSUI_VSTR("Log To System Console"), FSUI_VSTR("Logs messages to the console window."),
                    Settings::LOGGING_SECTION_NAME, "LogToConsole", Log::IsConsoleOutputEnabledByDefault());
  DrawToggleSetting(bsi, FSUI_VSTR("Log To Debug Console"),
                    FSUI_VSTR("Logs messages to the debug console where supported."), Settings::LOGGING_SECTION_NAME,
                    "LogToDebug", false);
  DrawToggleSetting(bsi, FSUI_VSTR("Log To File"), FSUI_VSTR("Logs messages to duckstation.log in the user directory."),
                    Settings::LOGGING_SECTION_NAME, "LogToFile", false);
  DrawToggleSetting(bsi, FSUI_VSTR("Log Timestamps"),
                    FSUI_VSTR("Includes the elapsed time since the application start in window and console logs."),
                    Settings::LOGGING_SECTION_NAME, "LogTimestamps", true);
  DrawToggleSetting(bsi, FSUI_VSTR("Log File Timestamps"),
                    FSUI_VSTR("Includes the elapsed time since the application start in file logs."),
                    Settings::LOGGING_SECTION_NAME, "LogFileTimestamps", false);

  MenuHeading(FSUI_VSTR("Debugging Settings"));

  DrawToggleSetting(bsi, FSUI_VSTR("Use Debug GPU Device"),
                    FSUI_VSTR("Enable debugging when supported by the host's renderer API. Only for developer use."),
                    Settings::GPU_SECTION_NAME, "UseDebugDevice", false);

  DrawToggleSetting(
    bsi, FSUI_VSTR("Enable GPU-Based Validation"),
    FSUI_VSTR("Enable GPU-based validation when supported by the host's renderer API. Only for developer use."),
    Settings::GPU_SECTION_NAME, "UseGPUBasedValidation", false);

  DrawToggleSetting(
    bsi, FSUI_VSTR("Prefer OpenGL ES Context"),
    FSUI_VSTR("Uses OpenGL ES even when desktop OpenGL is supported. May improve performance on some SBC drivers."),
    Settings::GPU_SECTION_NAME, "PreferGLESContext", Settings::DEFAULT_GPU_PREFER_GLES_CONTEXT);

  DrawToggleSetting(bsi, FSUI_VSTR("Pause On Start"), FSUI_VSTR("Pauses the emulator when a game is started."),
                    Settings::INTERFACE_SECTION_NAME, "StartPaused", false);
  DrawToggleSetting(bsi, FSUI_VSTR("Auto-Enable Patches"),
                    FSUI_VSTR("Automatically enables game patches made for enhancements such as PGXP and widescreen "
                              "rendering, when available and the enhancement is in use."),
                    Settings::INTERFACE_SECTION_NAME, "AutoEnablePatches", true);
  DrawToggleSetting(
    bsi, FSUI_VSTR("Apply Patches Without Restart"),
    FSUI_VSTR("Enables and disables patches that require a restart immediately. Intended for testing patches, and may "
              "crash games. Patches that need more memory than the system started with will still wait for a restart."),
    Settings::INTERFACE_SECTION_NAME, "ApplyPatchesWithoutRestart", false);

  DrawToggleSetting(
    bsi, FSUI_VSTR("Load Devices From Save States"),
    FSUI_VSTR("When enabled, memory cards and controllers will be overwritten when save states are loaded."),
    Settings::INTERFACE_SECTION_NAME, "LoadDevicesFromSaveStates", false);
  DrawEnumSetting(bsi, FSUI_VSTR("Save State Compression"),
                  FSUI_VSTR("Reduces the size of save states by compressing the data before saving."),
                  Settings::INTERFACE_SECTION_NAME, "SaveStateCompression",
                  Settings::DEFAULT_SAVE_STATE_COMPRESSION_MODE, &Settings::ParseSaveStateCompressionModeName,
                  &Settings::GetSaveStateCompressionModeName, &Settings::GetSaveStateCompressionModeDisplayName,
                  SaveStateCompressionMode::Count);

  DrawEnumSetting(bsi, FSUI_VSTR("Wireframe Rendering"),
                  FSUI_VSTR("Overlays or replaces normal triangle drawing with a wireframe/line view."),
                  Settings::GPU_SECTION_NAME, "WireframeMode", GPUWireframeMode::Disabled,
                  &Settings::ParseGPUWireframeMode, &Settings::GetGPUWireframeModeName,
                  &Settings::GetGPUWireframeModeDisplayName, GPUWireframeMode::Count);

  DrawToggleSetting(
    bsi, FSUI_VSTR("Disable Textures"),
    FSUI_VSTR("Disables texture emulation in the GPU, forcing all primitives to only show vertex colours."),
    Settings::GPU_SECTION_NAME, "DisableTextures", false);
  DrawToggleSetting(
    bsi, FSUI_VSTR("Disable Vertex Lighting"),
    FSUI_VSTR("Disables vertex lighting in the GPU, forcing all primitives to only show raw texture colours."),
    Settings::GPU_SECTION_NAME, "DisableVertexLighting", false);
  DrawToggleSetting(bsi, FSUI_VSTR("Texture Modulation Cropping (\"Old/v0\" GPU)"),
                    FSUI_VSTR("Crops vertex colours to 5:5:5 before modulating with the texture colour, which "
                              "typically results in more visible banding."),
                    Settings::GPU_SECTION_NAME, "EnableModulationCrop", false);

  MenuHeading(FSUI_VSTR("CPU Emulation"));

  DrawToggleSetting(bsi, FSUI_VSTR("Enable Recompiler Memory Exceptions"),
                    FSUI_VSTR("Enables alignment and bus exceptions. Not needed for any known games."),
                    Settings::CPU_SECTION_NAME, "RecompilerMemoryExceptions", false);
  DrawToggleSetting(
    bsi, FSUI_VSTR("Enable Recompiler Block Linking"),
    FSUI_VSTR("Performance enhancement - jumps directly between blocks instead of returning to the dispatcher."),
    Settings::CPU_SECTION_NAME, "RecompilerBlockLinking", true);
  DrawEnumSetting(bsi, FSUI_VSTR("Recompiler Fast Memory Access"),
                  FSUI_VSTR("Avoids calls to C++ code, significantly speeding up the recompiler."),
                  Settings::CPU_SECTION_NAME, "FastmemMode", Settings::DEFAULT_CPU_FASTMEM_MODE,
                  &Settings::ParseCPUFastmemMode, &Settings::GetCPUFastmemModeName,
                  &Settings::GetCPUFastmemModeDisplayName, CPUFastmemMode::Count);
  DrawToggleSetting(bsi, FSUI_VSTR("Enable Recompiler Idle Loop Fast Forward"),
                    FSUI_VSTR("Skips over the busy loop that games use to wait for vertical blank."),
                    Settings::CPU_SECTION_NAME, "IdleFastForward", true);

  MenuHeading(FSUI_VSTR("CD-ROM Emulation"));

  DrawIntRangeSetting(
    bsi, FSUI_VSTR("Readahead Sectors"),
    FSUI_VSTR("Reduces hitches in emulation by reading/decompressing CD data asynchronously on a worker thread."),
    Settings::CDROM_SECTION_NAME, "ReadaheadSectors", Settings::DEFAULT_CDROM_READAHEAD_SECTORS, 0, 32,
    FSUI_CSTR("%d sectors"));

  DrawIntRangeSetting(bsi, FSUI_VSTR("Physical Disc Readahead"),
                      FSUI_VSTR("Sets how many sectors are read ahead when using physical discs, in place of "
                                "Readahead Sectors. A larger buffer hides pauses in the drive without increasing its "
                                "speed."),
                      Settings::CDROM_SECTION_NAME, "PhysicalReadaheadSectors",
                      Settings::DEFAULT_CDROM_PHYSICAL_READAHEAD_SECTORS, 0, 64, FSUI_CSTR("%d sectors"));

  DrawIntSpinBoxSetting(bsi, FSUI_VSTR("Maximum Seek Speedup Cycles"),
                        FSUI_VSTR("Sets the minimum delay for the 'Maximum' seek speedup level."),
                        Settings::CDROM_SECTION_NAME, "MaxSeekSpeedupCycles",
                        Settings::DEFAULT_CDROM_MAX_SEEK_SPEEDUP_CYCLES, 1, Settings::MAX_CDROM_MAX_SEEK_SPEEDUP_CYCLES,
                        1000, FSUI_CSTR("%d cycles"));

  DrawIntSpinBoxSetting(bsi, FSUI_VSTR("Maximum Read Speedup Cycles"),
                        FSUI_VSTR("Sets the minimum delay for the 'Maximum' read speedup level."),
                        Settings::CDROM_SECTION_NAME, "MaxReadSpeedupCycles",
                        Settings::DEFAULT_CDROM_MAX_READ_SPEEDUP_CYCLES, 1, Settings::MAX_CDROM_MAX_READ_SPEEDUP_CYCLES,
                        1000, FSUI_CSTR("%d cycles"));

  DrawToggleSetting(
    bsi, FSUI_VSTR("Disable Speedup on MDEC"),
    FSUI_VSTR("Tries to detect FMVs and disable read speedup during games that don't use XA streaming audio."),
    Settings::CDROM_SECTION_NAME, "DisableSpeedupOnMDEC", false);

  DrawToggleSetting(bsi, FSUI_VSTR("Enable Region Check"),
                    FSUI_VSTR("Simulates the region check present in original, unmodified consoles."),
                    Settings::CDROM_SECTION_NAME, "RegionCheck", false);

  DrawToggleSetting(
    bsi, FSUI_VSTR("Allow Booting Without Subchannel"),
    FSUI_VSTR(
      "Allows booting libcrypt-protected games without the required subchannel data, such as an SBI file. These "
      "games will not run correctly."),
    Settings::CDROM_SECTION_NAME, "AllowBootingWithoutSBIFile", false);

  EndMenuButtons();
}

void FullscreenUI::DrawPatchesOrCheatsSettingsPage(bool cheats)
{
  SettingsInterface* bsi = GetEditingSettingsInterface();

  const Cheats::CodeInfoList& code_list =
    cheats ? s_settings_locals.game_cheats_list : s_settings_locals.game_patch_list;
  std::vector<std::string>& enable_list =
    cheats ? s_settings_locals.enabled_game_cheat_cache : s_settings_locals.enabled_game_patch_cache;
  const char* section = cheats ? Cheats::CHEATS_CONFIG_SECTION : Cheats::PATCHES_CONFIG_SECTION;

  BeginMenuButtons();
  ResetFocusHere();

  static constexpr auto draw_code = [](SettingsInterface* bsi, const char* section, const Cheats::CodeInfo& ci,
                                       const Cheats::CodeInfoList& code_list, std::vector<std::string>& enable_list,
                                       bool cheats, bool toggle_enabled) {
    const auto enable_it = std::find(enable_list.begin(), enable_list.end(), ci.name);

    SmallString title;
    title.format("{}##{}", ci.GetNamePart(), ci.name);

    SmallString summary(ci.description);
    if (!cheats && ci.requires_restart)
    {
      if (!summary.empty())
        summary.append(' ');
      summary.append(FSUI_VSTR("Takes effect after restarting the game."));
    }

    bool state = (enable_it != enable_list.end());

    if (!state && toggle_enabled && !ci.exclusive_group.empty())
    {
      // check for other enabled patches in the same group
      for (const Cheats::CodeInfo& other : code_list)
      {
        if (&other != &ci && other.exclusive_group == ci.exclusive_group &&
            std::ranges::find(enable_list, other.name) != enable_list.end())
        {
          toggle_enabled = false;
          break;
        }
      }
    }

    if (ci.HasOptionChoices())
    {
      TinyString visible_value(FSUI_VSTR("Disabled"));
      bool has_option = false;
      if (state)
      {
        // Need to map the value to an option.
        visible_value = ci.MapOptionValueToName(bsi->GetTinyStringValue(section, ci.name.c_str()));
        has_option = true;
      }

      if (MenuButtonWithValue(title.c_str(), summary.c_str(), visible_value, toggle_enabled))
      {
        ChoiceDialogOptions options;
        options.reserve(ci.options.size() + 1);
        options.emplace_back(FSUI_STR("Disabled"), !has_option);

        for (const Cheats::CodeOption& opt : ci.options)
          options.emplace_back(opt.first, has_option && (visible_value.view() == opt.first));

        OpenChoiceDialog(
          ci.name, false, std::move(options),
          [cheat_name = ci.name, cheats, section](s32 index, const std::string& title, bool checked) {
            if (index < 0)
              return;

            const Cheats::CodeInfo* ci = Cheats::FindCodeInInfoList(
              cheats ? s_settings_locals.game_cheats_list : s_settings_locals.game_patch_list, cheat_name);
            if (ci)
            {
              SettingsInterface* bsi = GetEditingSettingsInterface();
              std::vector<std::string>& enable_list =
                cheats ? s_settings_locals.enabled_game_cheat_cache : s_settings_locals.enabled_game_patch_cache;
              const auto it = std::find(enable_list.begin(), enable_list.end(), ci->name);
              if (index == 0)
              {
                bsi->RemoveFromStringList(section, Cheats::PATCH_ENABLE_CONFIG_KEY, ci->name.c_str());
                if (it != enable_list.end())
                  enable_list.erase(it);
              }
              else
              {
                bsi->AddToStringList(section, Cheats::PATCH_ENABLE_CONFIG_KEY, ci->name.c_str());
                bsi->SetUIntValue(section, ci->name.c_str(), ci->MapOptionNameToValue(title));
                if (it == enable_list.end())
                  enable_list.push_back(std::move(cheat_name));
              }

              SetSettingsChanged(bsi);
            }
          });
      }
    }
    else if (ci.HasOptionRange())
    {
      TinyString visible_value(FSUI_VSTR("Disabled"));
      s32 range_value = static_cast<s32>(ci.option_range_start) - 1;
      if (state)
      {
        const std::optional<s32> value =
          bsi->GetOptionalIntValue(section, ci.name.c_str(), std::nullopt).value_or(ci.option_range_start);
        if (value.has_value())
        {
          range_value = value.value();
          visible_value.format("{}", value.value());
        }
      }

      constexpr s32 step_value = 1;

      if (MenuButtonWithValue(title.c_str(), summary.c_str(), visible_value.c_str(), toggle_enabled))
        OpenFixedPopupDialog(title);

      if (IsFixedPopupDialogOpen(title) &&
          BeginFixedPopupDialog(LayoutScale(LAYOUT_SMALL_POPUP_PADDING), LayoutScale(LAYOUT_SMALL_POPUP_PADDING),
                                LayoutScale(600.0f, 0.0f), LayoutScale(0.0, 250.0f)))
      {
        bool range_value_changed = false;

        BeginHorizontalMenuButtons(4);
        HorizontalMenuButton(visible_value, false);

        s32 step = 0;
        ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
        if (HorizontalMenuButton(ICON_FA_CHEVRON_UP))
          step = step_value;
        if (HorizontalMenuButton(ICON_FA_CHEVRON_DOWN))
          step = -step_value;
        ImGui::PopItemFlag();
        if (HorizontalMenuButton(ICON_FA_ARROW_ROTATE_LEFT))
        {
          range_value = ci.option_range_start - 1;
          range_value_changed = true;
        }

        EndHorizontalMenuButtons(10.0f);

        if (step != 0)
        {
          range_value += step;
          range_value_changed = true;
        }

        if (range_value_changed)
        {
          const auto it = std::find(enable_list.begin(), enable_list.end(), ci.name);
          range_value =
            std::clamp(range_value, static_cast<s32>(ci.option_range_start) - 1, static_cast<s32>(ci.option_range_end));
          if (range_value < static_cast<s32>(ci.option_range_start))
          {
            bsi->RemoveFromStringList(section, Cheats::PATCH_ENABLE_CONFIG_KEY, ci.name.c_str());
            bsi->DeleteValue(section, ci.name.c_str());
            if (it != enable_list.end())
              enable_list.erase(it);
          }
          else
          {
            bsi->AddToStringList(section, Cheats::PATCH_ENABLE_CONFIG_KEY, ci.name.c_str());
            bsi->SetIntValue(section, ci.name.c_str(), range_value);
            if (it == enable_list.end())
              enable_list.push_back(ci.name);
          }

          SetSettingsChanged(bsi);
        }

        BeginMenuButtons();

        if (MenuButtonWithoutSummary(FSUI_VSTR("OK"), true, LAYOUT_CENTER_ALIGN_TEXT))
          CloseFixedPopupDialog();

        EndMenuButtons();

        EndFixedPopupDialog();
      }
    }
    else
    {
      const bool changed = ToggleButton(title.c_str(), summary.c_str(), &state, toggle_enabled);
      if (changed)
      {
        if (state)
        {
          bsi->AddToStringList(section, Cheats::PATCH_ENABLE_CONFIG_KEY, ci.name.c_str());
          enable_list.push_back(ci.name);
        }
        else
        {
          bsi->RemoveFromStringList(section, Cheats::PATCH_ENABLE_CONFIG_KEY, ci.name.c_str());
          enable_list.erase(enable_it);
        }

        SetSettingsChanged(bsi);
      }
    }
  };

  if (cheats)
  {
    MenuButtonWithoutSummary(
      FSUI_ICONVSTR(
        ICON_EMOJI_WARNING,
        "WARNING: Activating cheats can cause unpredictable behavior, crashing, soft-locks, or broken saved games."),
      false);

    MenuHeading(FSUI_VSTR("Settings"));

    bool enable_cheats = bsi->GetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "EnableCheats", false);
    if (ToggleButton(FSUI_ICONVSTR(ICON_PF_CHEATS, "Enable Cheats"),
                     FSUI_VSTR("Enables the cheats that are selected below."), &enable_cheats))
    {
      if (enable_cheats)
        bsi->SetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "EnableCheats", true);
      else
        bsi->DeleteValue(Cheats::CHEATS_CONFIG_SECTION, "EnableCheats");
      SetSettingsChanged(bsi);
    }

    bool load_database_cheats = bsi->GetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "LoadCheatsFromDatabase", true);
    if (ToggleButton(FSUI_ICONVSTR(ICON_FA_DATABASE, "Load Database Cheats"),
                     FSUI_VSTR("Enables loading of cheats for this game from DuckStation's database."),
                     &load_database_cheats))
    {
      if (load_database_cheats)
        bsi->DeleteValue(Cheats::CHEATS_CONFIG_SECTION, "LoadCheatsFromDatabase");
      else
        bsi->SetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "LoadCheatsFromDatabase", false);
      SetSettingsChanged(bsi);
      PopulatePatchesAndCheatsList();
    }

    bool sort_list = bsi->GetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "SortList", false);
    if (ToggleButton(FSUI_ICONVSTR(ICON_FA_ARROW_DOWN_A_Z, "Sort Alphabetically"),
                     FSUI_VSTR("Sorts the cheat list alphabetically by the name of the code."), &sort_list))
    {
      if (!sort_list)
        bsi->DeleteValue(Cheats::CHEATS_CONFIG_SECTION, "SortList");
      else
        bsi->SetBoolValue(Cheats::CHEATS_CONFIG_SECTION, "SortList", true);
      SetSettingsChanged(bsi);
      s_settings_locals.game_cheats_list =
        Cheats::GetCodeInfoList(s_settings_locals.game_settings_entry->serial,
                                s_settings_locals.game_settings_entry->hash, true, load_database_cheats, sort_list);
    }

    if (code_list.empty())
    {
      MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_STORE_SLASH, "No cheats are available for this game."), false);
    }
    else
    {
      for (const std::string_view& group : s_settings_locals.game_cheat_groups)
      {
        MenuHeading(group.empty() ? FSUI_VSTR("Ungrouped") : group);
        for (const Cheats::CodeInfo& ci : code_list)
        {
          if (ci.GetNameParentPart() != group)
            continue;

          draw_code(bsi, section, ci, code_list, enable_list, true, true);
        }
      }
    }
  }
  else
  {
    MenuButtonWithoutSummary(
      FSUI_ICONVSTR(
        ICON_EMOJI_WARNING,
        "WARNING: Activating game patches can cause unpredictable behavior, crashing, soft-locks, or broken "
        "saved games."),
      false);

    if (std::ranges::all_of(code_list, [](const Cheats::CodeInfo& ci) { return ci.hidden; }))
    {
      MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_FA_STORE_SLASH, "No patches are available for this game."), false);
    }
    else
    {
      // Patches that can be enabled automatically are tucked away in a collapsed section at the bottom.
      static constexpr auto is_compat_patch = [](const Cheats::CodeInfo& ci) { return ci.CanBeEnabledAutomatically(); };

      // Patches named "Group\Name" are placed in a collapsed section per group, after the ungrouped patches.
      static constexpr auto is_in_group = [](const Cheats::CodeInfo& ci, std::string_view group) {
        return (!ci.hidden && !is_compat_patch(ci) && ci.GetNameParentPart() == group);
      };

      if (std::ranges::any_of(code_list, [](const Cheats::CodeInfo& ci) { return is_in_group(ci, {}); }))
      {
        MenuHeading(FSUI_VSTR("Game Patches"));

        for (const Cheats::CodeInfo& ci : code_list)
        {
          if (is_in_group(ci, {}))
            draw_code(bsi, section, ci, code_list, enable_list, false, true);
        }
      }

      for (const std::string_view group : Cheats::GetCodeListUniquePrefixes(code_list, false))
      {
        if (std::ranges::none_of(code_list, [group](const Cheats::CodeInfo& ci) { return is_in_group(ci, group); }))
          continue;

        std::vector<std::string>& expanded_groups = s_settings_locals.expanded_patch_groups;
        const auto expanded_it = std::ranges::find(expanded_groups, group);
        const bool expanded = (expanded_it != expanded_groups.end());
        if (MenuHeadingButton(group, expanded ? ICON_FA_CHEVRON_UP : ICON_FA_CHEVRON_DOWN))
        {
          if (expanded)
            expanded_groups.erase(expanded_it);
          else
            expanded_groups.emplace_back(group);
        }

        if (expanded)
        {
          for (const Cheats::CodeInfo& ci : code_list)
          {
            if (is_in_group(ci, group))
              draw_code(bsi, section, ci, code_list, enable_list, false, true);
          }
        }
      }

      if (std::ranges::any_of(code_list, [](const Cheats::CodeInfo& ci) { return !ci.hidden && is_compat_patch(ci); }))
      {
        bool& expanded = s_settings_locals.compatibility_patches_expanded;
        if (MenuHeadingButton(FSUI_VSTR("Compatibility Patches"), expanded ? ICON_FA_CHEVRON_UP : ICON_FA_CHEVRON_DOWN))
        {
          expanded = !expanded;
        }

        if (expanded)
        {
          const bool automatic =
            GetEffectiveBoolSetting(bsi, Settings::INTERFACE_SECTION_NAME, "AutoEnablePatches", true);
          MenuButtonWithoutSummary(
            automatic ? FSUI_VSTR("These patches are enabled automatically when needed.") :
                        FSUI_VSTR("Automatic enabling is turned off, so these patches must be enabled manually."),
            false);

          for (const Cheats::CodeInfo& ci : code_list)
          {
            if (!ci.hidden && is_compat_patch(ci))
              draw_code(bsi, section, ci, code_list, enable_list, false, !automatic);
          }
        }
      }
    }
  }

  EndMenuButtons();
}
