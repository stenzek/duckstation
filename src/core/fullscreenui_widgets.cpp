// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "fullscreenui_widgets.h"
#include "core.h"
#include "fullscreenui.h"
#include "gpu_backend.h"
#include "host.h"
#include "imgui_overlays.h"
#include "sound_effect_manager.h"
#include "system.h"
#include "video_presenter.h"
#include "video_thread.h"

#include "util/gpu_device.h"
#include "util/http_cache.h"
#include "util/image.h"
#include "util/imgui_animated.h"
#include "util/imgui_gsvector.h"
#include "util/imgui_manager.h"
#include "util/input_manager.h"
#include "util/object_archive.h"
#include "util/shadergen.h"

#include "common/assert.h"
#include "common/easing.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/gsvector_formatter.h"
#include "common/log.h"
#include "common/lru_cache.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/threading.h"
#include "common/timer.h"

#include "fmt/core.h"

#include "IconsEmoji.h"
#include "IconsFontAwesome.h"
#include "IconsPromptFont.h"
#include "imgui_internal.h"
#include "imgui_stdlib.h"

#include <array>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <numeric>
#include <utility>
#include <variant>

using namespace std::string_view_literals;

LOG_CHANNEL(FullscreenUI);

namespace FullscreenUI {

namespace {
struct OnScreenKeyboardKey;
}

static constexpr float MENU_BACKGROUND_ANIMATION_TIME = 0.25f;
static constexpr float SMOOTH_SCROLLING_SPEED = 3.5f;
static constexpr float DRAG_SCROLL_THRESHOLD = 8.0f;     // layout units
static constexpr float DRAG_SCROLL_MIN_VELOCITY = 50.0f; // layout units/sec
static constexpr float DRAG_SCROLL_MAX_VELOCITY = 16000.0f;
static constexpr float DRAG_SCROLL_FRICTION = 2.0f;
static constexpr float DRAG_SCROLL_VELOCITY_HORIZON = 0.1f; // seconds of movement that the release velocity uses
static constexpr float DRAG_SCROLL_STOP_TIME = 0.04f;       // seconds without movement that count as stopped
static constexpr u32 DRAG_SCROLL_MAX_SAMPLES = 16;
static constexpr float TOUCH_HIGHLIGHT_DELAY = 0.1f; // seconds
static constexpr u32 LOADING_PROGRESS_SAMPLE_COUNT = 30;
static constexpr size_t NO_DRAWING_DIALOG = static_cast<size_t>(-1);

static constexpr int MENU_BUTTON_SPLIT_LAYER_BACKGROUND = 0;
static constexpr int MENU_BUTTON_SPLIT_LAYER_HIGHLIGHT = 1;
static constexpr int MENU_BUTTON_SPLIT_LAYER_FOREGROUND = 2;
static constexpr int NUM_MENU_BUTTON_SPLIT_LAYERS = 3;

// Render to a 720p-sized texture for consistent blur across all resolutions.
static constexpr u32 BLUR_TARGET_WIDTH = 1280;
static constexpr u32 BLUR_TARGET_HEIGHT = 720;

static constexpr const char* ON_SCREEN_KEYBOARD_ID = "##on_screen_keyboard";
static constexpr float ON_SCREEN_KEYBOARD_OPEN_TIME = 0.2f;
static constexpr float ON_SCREEN_KEYBOARD_CLOSE_TIME = 0.1f;

enum class SplitWindowFocusChange : u8
{
  None,
  FocusSidebar,
  FocusContent,
};

static std::optional<Image> LoadTextureImage(std::string_view path, u32 svg_width, u32 svg_height);
static std::optional<Image> LoadTextureImage(std::string_view filename, std::span<const u8> buffer, u32 svg_width,
                                             u32 svg_height);
static std::unique_ptr<GPUTexture> UploadTexture(std::string_view path, const Image& image);
static void QueueTextureUploadFromBuffer(std::string_view filename, const std::span<const u8>& buffer,
                                         std::string&& insert_name, u32 svg_width, u32 svg_height,
                                         bool use_task_for_decode);
static std::unique_ptr<GPUTexture> LoadTexture(std::string_view path, std::string_view name, u32 svg_width,
                                               u32 svg_height);
static GPUTexture* LookupCachedTextureAsync(std::string_view path, std::string_view name, u32 svg_width,
                                            u32 svg_height);

static bool CompilePipelines(Error* error);

static void DrawWithBlurTexture(const ImDrawList* parent_list, const ImDrawCmd* cmd, u32 base_vertex, u32 base_index);
static void RenderGaussianBlur(GPUTexture* source, GPUTexture* intermediate, GPUTexture* output,
                               const GSVector4i& blur_rect);

static void AppendFooterTextItems(SmallStringBase& dest,
                                  std::span<const std::pair<const char*, std::string_view>> items);

static void BeginMenuButtonDrawSplit();
static void EndMenuButtonDrawSplit();
static void SetMenuButtonSplitLayer(int layer);
static void DetailsPanelWrappedText(const TextStyle& style, std::string_view text, u32 max_lines);
static void DrawMenuButtonFrameAt(const ImVec2& frame_min, const ImVec2& frame_max, u32 col, bool border);
static void DrawMenuButtonFrameAtOnCurrentLayer(const ImVec2& frame_min, const ImVec2& frame_max, u32 col, bool border,
                                                bool gradient);
static void DrawMenuButtonFill(const ImVec2& p_min, const ImVec2& p_max, u32 col);
static void PostDrawMenuButtonFrame();
static bool ShouldHighlightHoveredItem(bool held);

static void DrawBackgroundProgressDialogs(float& current_y);
static void UpdateLoadingScreenProgress(s32 progress_min, s32 progress_max, s32 progress_value);
static bool GetLoadingScreenTimeEstimate(SmallString& out_str);
static void DrawLoadingScreen(ImDrawList* dl, std::string_view image, std::string_view title, std::string_view caption,
                              s32 progress_min, s32 progress_max, s32 progress_value, bool is_persistent);

// Returns true if any overlay windows are active, such as notifications or toasts.
static bool AreAnyNotificationsActive();

/// Updates the run-idle trigger for notifications.
static void UpdateNotificationsRunIdle();
static void UpdateLoadingScreenRunIdle();

static void DrawToast(float& current_y);
static void DrawLoadingScreen();

static ImGuiID GetBackgroundProgressID(std::string_view str_id);

static void UpdateTextStyles();

static float GetPillIconWidth(float height);

static void UpdateDragScroll();
static void AddDragScrollSample(double time, const ImVec2& position);
static ImVec2 GetDragScrollReleaseVelocity();

static void UpdateOnScreenKeyboardInput();
static void ActivateOnScreenKeyboardKey(const OnScreenKeyboardKey& key);
static void DrawOnScreenKeyboard();
static void FinishOnScreenKeyboard();
static void CloseOnScreenKeyboard(bool set_pending_confirmed);
static std::span<const std::span<const OnScreenKeyboardKey>> GetOnScreenKeyboardRows();
static bool IsOnScreenKeyboardKeyEnabled(const OnScreenKeyboardKey& key);

static void DrawDialogStack(size_t index);
static bool IsTopDialog(const PopupDialog* dialog);

static constexpr std::array s_theme_display_names = {
  FSUI_NSTR("Automatic"),   FSUI_NSTR("Dark"),         FSUI_NSTR("Light"),       FSUI_NSTR("AMOLED"),
  FSUI_NSTR("Cobalt Sky"),  FSUI_NSTR("Grey Matter"),  FSUI_NSTR("Green Giant"), FSUI_NSTR("Pinky Pals"),
  FSUI_NSTR("Dark Ocean"),  FSUI_NSTR("Dark Ruby"),    FSUI_NSTR("Purple Rain"), FSUI_NSTR("Midnight Amber"),
  FSUI_NSTR("Memory Card"), FSUI_NSTR("Night Garden"), FSUI_NSTR("Newsprint"),   FSUI_NSTR("High Contrast"),
  FSUI_NSTR("Glacier"),     FSUI_NSTR("Synthwave"),
};

static constexpr std::array s_theme_names = {
  "",           "Dark",        "Light",     "AMOLED",       "CobaltSky",  "GreyMatter",
  "GreenGiant", "PinkyPals",   "DarkOcean", "DarkRuby",     "PurpleRain", "MidnightAmber",
  "MemoryCard", "NightGarden", "Newsprint", "HighContrast", "Glacier",    "Synthwave",
};

// [0] = Mapping from Xbox button icons to PlayStation button icons.
// [1] = Swapped south/east face buttons.
using ControllerButtonMappingTable = std::array<std::pair<const char*, const char*>, 20>;
static constexpr ControllerButtonMappingTable GetButtonMapping(bool ps_buttons, bool swap_south_east)
{
  return ControllerButtonMappingTable{{
    {ICON_PF_XBOX, ps_buttons ? ICON_PF_PLAYSTATION : ICON_PF_XBOX},
    {ICON_PF_LEFT_TRIGGER_LT, ps_buttons ? ICON_PF_LEFT_TRIGGER_L2 : ICON_PF_LEFT_TRIGGER_LT},
    {ICON_PF_LEFT_TRIGGER_LT ICON_PF_RIGHT_TRIGGER_RT,
     ps_buttons ? ICON_PF_LEFT_TRIGGER_L2 ICON_PF_RIGHT_TRIGGER_R2 : ICON_PF_LEFT_TRIGGER_LT ICON_PF_RIGHT_TRIGGER_RT},
    {ICON_PF_RIGHT_TRIGGER_RT, ps_buttons ? ICON_PF_RIGHT_TRIGGER_R2 : ICON_PF_RIGHT_TRIGGER_RT},
    {ICON_PF_LEFT_SHOULDER_LB, ps_buttons ? ICON_PF_LEFT_SHOULDER_L1 : ICON_PF_LEFT_SHOULDER_LB},
    {ICON_PF_LEFT_SHOULDER_LB ICON_PF_RIGHT_SHOULDER_RB, ps_buttons ?
                                                           ICON_PF_LEFT_SHOULDER_L1 ICON_PF_RIGHT_SHOULDER_R1 :
                                                           ICON_PF_LEFT_SHOULDER_LB ICON_PF_RIGHT_SHOULDER_RB},
    {ICON_PF_RIGHT_SHOULDER_RB, ps_buttons ? ICON_PF_RIGHT_SHOULDER_R1 : ICON_PF_RIGHT_SHOULDER_RB},
    {ICON_PF_BUTTON_X, ps_buttons ? ICON_PF_BUTTON_SQUARE : ICON_PF_BUTTON_X},
    {ICON_PF_BUTTON_Y, ps_buttons ? ICON_PF_BUTTON_TRIANGLE : ICON_PF_BUTTON_Y},
    {ICON_PF_BUTTON_B, ps_buttons ? (swap_south_east ? ICON_PF_BUTTON_CROSS : ICON_PF_BUTTON_CIRCLE) :
                                    (swap_south_east ? ICON_PF_BUTTON_A : ICON_PF_BUTTON_B)},
    {ICON_PF_BUTTON_A, ps_buttons ? (swap_south_east ? ICON_PF_BUTTON_CIRCLE : ICON_PF_BUTTON_CROSS) :
                                    (swap_south_east ? ICON_PF_BUTTON_B : ICON_PF_BUTTON_A)},
    {ICON_PF_SHARE_CAPTURE, ps_buttons ? ICON_PF_DUALSHOCK_SHARE : ICON_PF_SHARE_CAPTURE},
    {ICON_PF_BURGER_MENU, ps_buttons ? ICON_PF_DUALSHOCK_OPTIONS : ICON_PF_BURGER_MENU},
    {ICON_PF_XBOX_DPAD_LEFT, ps_buttons ? ICON_PF_DPAD_LEFT : ICON_PF_XBOX_DPAD_LEFT},
    {ICON_PF_XBOX_DPAD_UP, ps_buttons ? ICON_PF_DPAD_UP : ICON_PF_XBOX_DPAD_UP},
    {ICON_PF_XBOX_DPAD_RIGHT, ps_buttons ? ICON_PF_DPAD_RIGHT : ICON_PF_XBOX_DPAD_RIGHT},
    {ICON_PF_XBOX_DPAD_DOWN, ps_buttons ? ICON_PF_DPAD_DOWN : ICON_PF_XBOX_DPAD_DOWN},
    {ICON_PF_XBOX_DPAD_LEFT_RIGHT, ps_buttons ? ICON_PF_DPAD_LEFT_RIGHT : ICON_PF_XBOX_DPAD_LEFT_RIGHT},
    {ICON_PF_XBOX_DPAD_UP_DOWN, ps_buttons ? ICON_PF_DPAD_UP_DOWN : ICON_PF_XBOX_DPAD_UP_DOWN},
    {ICON_PF_XBOX_DPAD, ps_buttons ? ICON_PF_DPAD : ICON_PF_XBOX_DPAD},
  }};
}
static constexpr const ControllerButtonMappingTable s_button_mapping[2][2] = {
  {GetButtonMapping(false, false), GetButtonMapping(false, true)},
  {GetButtonMapping(true, false), GetButtonMapping(true, true)}};
static_assert(
  []() {
    for (size_t i = 0; i < std::size(s_button_mapping); i++)
    {
      for (size_t j = 0; j < std::size(s_button_mapping[0]); j++)
      {
        for (size_t k = 1; k < std::size(s_button_mapping[0][0]); k++)
        {
          if (StringUtil::ConstexprCompare(s_button_mapping[i][j][k - 1].first, s_button_mapping[i][j][k].first) >= 0)
            return false;
        }
      }
    }
    return true;
  }(),
  "Button mapping is not sorted");

namespace {

enum class CloseButtonState : u8
{
  None,
  KeyboardPressed,
  MousePressed,
  GamepadPressed,
  AnyReleased,
  Cancelled,
};

enum class OnScreenKeyboardAction : u8
{
  Character,
  ToggleCase,
  TogglePage,
  CursorLeft,
  CursorRight,
  Backspace,
  NewLine,
  Confirm,
};

struct OnScreenKeyboardKey
{
  const char* label;
  OnScreenKeyboardAction action;
  u8 width;
  char character;
};

struct OnScreenKeyboardState
{
  ImGuiID target_id = 0;
  ImGuiID confirmed_id = 0;
  float animation_time_remaining = 0.0f;
  OnScreenKeyboardMode mode = OnScreenKeyboardMode::Alphanumeric;
  s8 selected_row = 0;
  s8 selected_column = 0;
  bool allow_decimal = false;
  bool allow_negative = false;
  bool allow_newline = false;
  bool uppercase = false;
  bool symbols = false;
  bool open = false;
  bool closing = false;
  bool active = false;
};

struct BackgroundProgressDialogData
{
  std::string message;
  ImGuiID id;
  s32 min;
  s32 max;
  s32 value;
};

class MessageDialog : public PopupDialog
{
public:
  using CallbackVariant = std::variant<InfoMessageDialogCallback, ConfirmMessageDialogCallback>;

  MessageDialog();
  ~MessageDialog();

  void Open(std::string icon, std::string_view title, std::string message, CallbackVariant callback,
            std::string first_button_text, std::string second_button_text, std::string third_button_text);
  void ClearState();

  void Draw();

private:
  static void InvokeCallback(CallbackVariant& cb, std::optional<s32> choice);

  std::string m_icon;
  std::string m_message;
  std::array<std::string, 3> m_buttons;
  CallbackVariant m_callback;
};

class ChoiceDialog : public PopupDialog
{
public:
  ChoiceDialog();
  ~ChoiceDialog();

  void Open(std::string_view title, ChoiceDialogOptions options, ChoiceDialogCallback callback, bool checkable);
  void ClearState();

  void Draw();

private:
  ChoiceDialogOptions m_options;
  ChoiceDialogCallback m_callback;
  bool m_checkable = false;
};

class DropdownDialog : public PopupDialog
{
public:
  DropdownDialog();
  ~DropdownDialog();

  std::string_view GetHiddenTitle() const;

  void Open(std::string_view hidden_title, DropdownDialogOptions options, DropdownDialogCallback callback,
            float min_width);
  void ClearState();
  void SetAnchorBounds(const ImRect& value_bb, const ImRect& frame_bb);

  void Draw();

private:
  DropdownDialogOptions m_options;
  DropdownDialogCallback m_callback;
  ImRect m_value_bb;
  ImRect m_frame_bb;
  ImVec2 m_anchor_pos = ImVec2(0.0f, 0.0f);
  ImVec2 m_anchor_pivot = ImVec2(0.0f, 0.0f);
  ImVec2 m_popup_size = ImVec2(0.0f, 0.0f);
};

class FileSelectorDialog : public PopupDialog
{
public:
  FileSelectorDialog();
  ~FileSelectorDialog();

  void Open(std::string_view title, FileSelectorCallback callback, FileSelectorFilters filters,
            std::string initial_directory);
  void ClearState();

  void Draw();

private:
  struct Item
  {
    Item() = default;
    Item(std::string display_name_, std::string full_path_, bool is_file_);
    Item(const Item&) = default;
    Item(Item&&) = default;
    ~Item() = default;

    Item& operator=(const Item&) = default;
    Item& operator=(Item&&) = default;

    std::string display_name;
    std::string full_path;
    bool is_file;
  };

  void PopulateItems();
  void SetDirectory(std::string dir);

  std::string m_current_directory;
  std::vector<Item> m_items;
  FileSelectorFilters m_filters;
  FileSelectorCallback m_callback;

  bool m_directory_changed = false;
  bool m_first_item_is_parent_directory = false;
};

class DirectorySelectorDialog : public PopupDialog
{
public:
  DirectorySelectorDialog();
  ~DirectorySelectorDialog();

  void Open(std::string_view title, DirectorySelectorCallback callback, std::string initial_directory,
            std::string default_directory);
  void ClearState();

  void Draw();

private:
  struct Item
  {
    Item() = default;
    Item(std::string display_name_, std::string full_path_, bool is_file_);
    Item(const Item&) = default;
    Item(Item&&) = default;
    ~Item() = default;

    Item& operator=(const Item&) = default;
    Item& operator=(Item&&) = default;

    std::string display_name;
    std::string full_path;
    bool is_file;
  };

  void PopulateItems();
  void SetDirectory(std::string dir);

  std::string m_current_directory;
  std::vector<Item> m_items;
  std::string m_default_directory;
  FileSelectorCallback m_callback;

  bool m_directory_changed = false;
  bool m_first_item_is_parent_directory = false;
};

class InputStringDialog : public PopupDialog
{
public:
  InputStringDialog();
  ~InputStringDialog();

  void Open(std::string_view title, std::string message, std::string caption, std::string ok_button_text,
            std::string initial_value, InputStringDialogCallback callback);
  void ClearState();

  void Draw();

private:
  std::string m_message;
  std::string m_caption;
  std::string m_text;
  std::string m_ok_text;
  InputStringDialogCallback m_callback;
};

class ProgressDialog : public PopupDialog
{
public:
  ProgressDialog();
  ~ProgressDialog();

  std::unique_ptr<ProgressCallbackWithPrompt> Open(std::string title, float window_unscaled_width);

  void Draw();

private:
  static constexpr float PROGRESS_BAR_ANIMATION_TIME = 0.5f;

  // State accessed by the worker thread, which can outlive the dialog.
  struct SharedState
  {
    std::atomic_bool cancelled{false};
    std::atomic_bool prompt_result{false};
    std::atomic_flag prompt_waiting = ATOMIC_FLAG_INIT;
  };

  // Releases the worker waiting on a prompt when destroyed, even if the prompt dialog never invokes its callback.
  struct PromptReply
  {
    explicit PromptReply(std::shared_ptr<SharedState> state_) : state(std::move(state_)) {}
    PromptReply(PromptReply&&) = default;
    ~PromptReply();

    std::shared_ptr<SharedState> state;
  };

  class ProgressCallbackImpl : public ProgressCallbackWithPrompt
  {
  public:
    ProgressCallbackImpl(u32 dialog_serial, std::shared_ptr<SharedState> shared_state);
    ~ProgressCallbackImpl() override;

    bool IsCancelled() const override;

    void AlertPrompt(PromptIcon icon, std::string_view message) override;
    bool ConfirmPrompt(PromptIcon icon, std::string_view message, std::string_view yes_text = {},
                       std::string_view no_text = {}) override;

  protected:
    static std::string GetIconString(PromptIcon icon);

    void StateChanged(StateChange changed) override;

  private:
    std::shared_ptr<SharedState> m_shared_state;
    u32 m_dialog_serial;
  };

  std::shared_ptr<SharedState> m_shared_state;
  std::string m_status_text;
  float m_last_frac = 0.0f;
  float m_animation_start_frac = 0.0f;
  float m_animation_target_frac = 0.0f;
  float m_animation_time = 0.0f;
  float m_width = 0.0f;
  u32 m_progress_value = 0;
  u32 m_progress_range = 0;
  bool m_cancellable = false;
};

class CustomDialog : public PopupDialog
{
public:
  CustomDialog();
  ~CustomDialog() override;

  void Open(std::string title, float window_padding, float window_rounding, const ImVec2& window_size,
            const ImVec2& min_window_size, CustomDialogDrawCallback draw_callback,
            CustomDialogCloseCallback close_callback);

  void Draw() override;

private:
  CustomDialogDrawCallback m_draw_callback;
  CustomDialogCloseCallback m_close_callback;
  ImVec2 m_window_size = {};
  ImVec2 m_min_window_size = {};
  float m_window_padding = 0.0f;
  float m_window_rounding = 0.0f;
};

class FixedPopupDialog : public PopupDialog
{
public:
  FixedPopupDialog();
  ~FixedPopupDialog();

  void Open(std::string title);

  // Drawn by its owner through Begin()/End(), not as part of the dialog stack.
  void Draw() override {}

  bool Begin(float scaled_window_padding = LayoutScale(20.0f), float scaled_window_rounding = LayoutScale(20.0f),
             const ImVec2& scaled_window_size = ImVec2(0.0f, 0.0f));
  void End();
};

struct TextureCacheWeigher
{
  static std::size_t operator()(const GPUTexture* tex) { return tex ? tex->GetVRAMUsage() : 0; }
};

struct WidgetsState
{
  Threading::Mutex shared_state_mutex;

  CloseButtonState close_button_state = CloseButtonState::None;
  FocusResetType focus_reset_queued = FocusResetType::None;
  TransitionState transition_state = TransitionState::Inactive;
  TransitionEffect transition_effect = TransitionEffect::Fade;
  s8 has_pending_nav_move = static_cast<s8>(ImGuiDir_None);
  bool blur_active = false;
  bool blur_valid = false;
  bool header_background_valid = false;

  bool loading_screen_open = false;

  bool drag_scroll_active = false;
  ImGuiID drag_scroll_released_window_id = 0; // only for the frame that the pointer is released
  ImGuiID drag_scroll_window_id = 0;
  float drag_scroll_position = 0.0f;
  float drag_scroll_velocity = 0.0f;

  ImVec2 horizontal_menu_button_size = {};

  LRUCache<std::string, GPUTexture*, GPUDevice::PooledTextureDeleter, TextureCacheWeigher> texture_cache{256, true};
  std::unique_ptr<GPUTexture> placeholder_texture;
  std::deque<std::pair<std::string, Image>> texture_upload_queue;
  std::vector<std::unique_ptr<GPUTexture>> texture_recycle_queue;

  // Transition Resources
  TransitionStartCallback transition_start_callback;
  std::unique_ptr<GPUTexture> transition_prev_texture;
  std::unique_ptr<GPUTexture> transition_current_texture;
  std::unique_ptr<GPUPipeline> transition_blend_pipeline;
  std::unique_ptr<GPUPipeline> transition_zoom_pipeline;
  float transition_total_time = 0.0f;
  float transition_remaining_time = 0.0f;

  // Blur resources
  GSVector2 blur_texture_scale = GSVector2::cxpr(0);
  GSVector4i blur_rect = GSVector4i::cxpr(0);
  std::unique_ptr<GPUTexture> blur_source_texture;
  std::unique_ptr<GPUTexture> blur_intermediate_texture;
  std::unique_ptr<GPUTexture> blur_output_texture;
  std::unique_ptr<GPUPipeline> blur_render_pipeline;
  std::unique_ptr<GPUPipeline> blur_apply_pipeline;
  std::unique_ptr<GPUPipeline> present_copy_pipeline;
  std::unique_ptr<GPUPipeline> carousel_pipeline;

  // The header image uses the same blur pipelines, but has its own cached render targets.
  std::string header_background_image_key;
  std::unique_ptr<GPUTexture> header_background_intermediate_texture;
  std::unique_ptr<GPUTexture> header_background_output_texture;

  SmallString fullscreen_footer_text;
  SmallString last_fullscreen_footer_text;
  std::span<const std::pair<const char*, const char*>> fullscreen_footer_icon_mapping;
  float fullscreen_text_change_time;

  ImGuiID enum_choice_button_id = 0;
  s32 enum_choice_button_value = 0;
  bool enum_choice_button_set = false;

  SplitWindowFocusChange split_window_focus_change = SplitWindowFocusChange::None;
  bool had_hovered_menu_item = false;
  bool has_hovered_menu_item = false;
  bool rendered_menu_item_border = false;
  u32 scroll_fade_vtx_start = 0;
  bool had_focus_reset = false;
  bool had_sound_effect = false;
  FooterBackground fullscreen_footer_background = FooterBackground::Blurred;

  ImAnimatedVec2 menu_button_frame_min_animated;
  ImAnimatedVec2 menu_button_frame_max_animated;

  ImGuiID toggle_button_animation_id = 0;
  double toggle_button_animation_start_time = 0.0;

  OnScreenKeyboardState on_screen_keyboard;
  FixedPopupDialog fixed_popup_dialog;

  std::vector<std::unique_ptr<PopupDialog>> dialog_stack;

  ImVec2 segmented_control_pos = {};
  u32 segmented_control_index = 0;
  size_t drawing_dialog_index = NO_DRAWING_DIALOG;
  u32 last_dialog_serial = 0;

  // The menu button that opened the dropdown, used to position it and to highlight the button while it's open.
  ImRect dropdown_anchor_value_bb;
  ImRect dropdown_anchor_frame_bb;
  u32 dropdown_dialog_serial = 0;

  std::string toast_title;
  std::string toast_message;
  Timer::Value toast_start_time;
  float toast_duration;

  std::vector<BackgroundProgressDialogData> background_progress_dialogs;

  // pointer positions since it was pressed, newest at (drag_scroll_sample_count - 1) % DRAG_SCROLL_MAX_SAMPLES
  struct DragScrollSample
  {
    double time;
    ImVec2 position;
  };
  std::array<DragScrollSample, DRAG_SCROLL_MAX_SAMPLES> drag_scroll_samples = {};
  u32 drag_scroll_sample_count = 0;

  std::string loading_screen_image;
  std::string loading_screen_title;
  std::string loading_screen_caption;
  s32 loading_screen_min = 0;
  s32 loading_screen_max = 0;
  s32 loading_screen_value = 0;

  u32 loading_screen_sample_index = 0;
  u32 loading_screen_valid_samples = 0;

  std::array<std::pair<Timer::Value, s32>, LOADING_PROGRESS_SAMPLE_COUNT> loading_screen_samples;

#if defined(_DEBUG) || defined(_DEVEL)
  ~WidgetsState();
#endif
};

} // namespace

ALIGN_TO_CACHE_LINE UIStyles UIStyle = {};
ALIGN_TO_CACHE_LINE static WidgetsState s_state;

} // namespace FullscreenUI

#if defined(_DEBUG) || defined(_DEVEL)

FullscreenUI::WidgetsState::~WidgetsState()
{
  DebugAssert(!transition_prev_texture);
  DebugAssert(!transition_current_texture);
  DebugAssert(!transition_zoom_pipeline);
  DebugAssert(!transition_blend_pipeline);
  DebugAssert(!blur_source_texture);
  DebugAssert(!blur_intermediate_texture);
  DebugAssert(!blur_output_texture);
  DebugAssert(!blur_render_pipeline);
  DebugAssert(!blur_apply_pipeline);
  DebugAssert(!present_copy_pipeline);
  DebugAssert(!header_background_intermediate_texture);
  DebugAssert(!header_background_output_texture);
}

#endif

void FullscreenUI::SetFont(ImFont* ui_font)
{
  UIStyle.Font = ui_font;

  // Generated artwork was rendered with the old font.
  InvalidateCachedTexture(GENERATED_ARTWORK_KEY_PREFIX);
}

bool FullscreenUI::InitializeWidgets(Error* error)
{
  if (!CreateWidgetsGPUResources(error))
    return false;

  s_state.focus_reset_queued = FocusResetType::ViewChanged;
  s_state.close_button_state = CloseButtonState::None;
  ResetMenuButtonFrame();

  UpdateWidgetsSettings();

  return true;
}

void FullscreenUI::ShutdownWidgets()
{
  DestroyWidgetsGPUResources();

  {
    std::unique_lock lock(s_state.shared_state_mutex);
    s_state.texture_upload_queue.clear();

    s_state.transition_state = TransitionState::Inactive;
    if (s_state.transition_start_callback) [[unlikely]]
      WARNING_LOG("Shutting down FullscreenUI while a transition callback is still set.");
    s_state.transition_start_callback = {};
    s_state.fullscreen_footer_icon_mapping = {};
    s_state.background_progress_dialogs.clear();
    s_state.fullscreen_footer_text.clear();
    s_state.last_fullscreen_footer_text.clear();
    s_state.fullscreen_text_change_time = 0.0f;
    s_state.on_screen_keyboard = {};
    s_state.dialog_stack.clear();
    s_state.fixed_popup_dialog.ClearState();
    s_state.toggle_button_animation_id = 0;
    s_state.toggle_button_animation_start_time = 0.0;
    s_state.drag_scroll_active = false;
    s_state.drag_scroll_window_id = 0;
  }

  UIStyle.Font = nullptr;

  UpdateLoadingScreenRunIdle();
  UpdateNotificationsRunIdle();
}

void FullscreenUI::UpdateWidgetsSettings()
{
  UIStyle.Animations = Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIAnimations", true);
  UIStyle.SmoothScrolling =
    Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUISmoothScrolling", true);
  UIStyle.MenuBorders =
    Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIMenuBorders", false);
  UIStyle.BlurMenuBackground =
    Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIBlurMenuBackground", true);
  UIStyle.SoundEffects =
    Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUISoundEffects", true);

  // Eviction happens at the start of the next frame.
  s_state.texture_cache.SetMaxWeight(
    static_cast<u64>(Core::GetBaseUIntSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUITextureCacheSize",
                                                   DEFAULT_TEXTURE_CACHE_SIZE_MB)) *
    1048576);

  const bool swap_face_buttons =
    Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUISwapGamepadFaceButtons", false);

  bool display_ps_icons = false;
  const TinyString gamepad_button_type =
    Core::GetBaseTinyStringSettingValue(Settings::INTERFACE_SECTION_NAME, "FullscreenUIGamepadButtonType", "Automatic");
  if (gamepad_button_type == "Automatic")
    display_ps_icons = (InputManager::GetLastGamepadButtonType() == InputManager::GamepadButtonType::PlayStation);
  else if (gamepad_button_type == "PlayStation")
    display_ps_icons = true;
  else
    display_ps_icons = false;

  // Don't bother setting a mapping if there's nothing to map.
  if (display_ps_icons || swap_face_buttons)
  {
    s_state.fullscreen_footer_icon_mapping =
      s_button_mapping[BoolToUInt8(display_ps_icons)][BoolToUInt8(swap_face_buttons)];
  }
  else
  {
    s_state.fullscreen_footer_icon_mapping = {};
  }

  UIStyle.UsingPSIcons = display_ps_icons;

  ImGuiManager::SetGamepadFaceButtonsSwapped(swap_face_buttons);
}

bool FullscreenUI::CreateWidgetsGPUResources(Error* error)
{
  if (!(s_state.placeholder_texture = LoadTexture("images/placeholder.png")))
  {
    Error::SetStringView(error, "Failed to load placeholder.png");
    return false;
  }

  if (!CompilePipelines(error))
    return false;

  return true;
}

void FullscreenUI::DestroyWidgetsGPUResources()
{
  RecycleQueuedTextures();

  g_gpu_device->RecycleTexture(std::move(s_state.blur_source_texture));
  g_gpu_device->RecycleTexture(std::move(s_state.blur_intermediate_texture));
  g_gpu_device->RecycleTexture(std::move(s_state.blur_output_texture));
  g_gpu_device->RecycleTexture(std::move(s_state.header_background_intermediate_texture));
  g_gpu_device->RecycleTexture(std::move(s_state.header_background_output_texture));
  s_state.header_background_image_key = {};
  s_state.header_background_valid = false;
  s_state.blur_render_pipeline.reset();
  s_state.blur_apply_pipeline.reset();
  s_state.present_copy_pipeline.reset();
  s_state.carousel_pipeline.reset();
  s_state.blur_active = false;
  s_state.blur_valid = false;

  s_state.transition_zoom_pipeline.reset();
  s_state.transition_blend_pipeline.reset();
  g_gpu_device->RecycleTexture(std::move(s_state.transition_prev_texture));
  g_gpu_device->RecycleTexture(std::move(s_state.transition_current_texture));

  s_state.placeholder_texture.reset();

  s_state.texture_cache.Clear();
}

GPUPipeline* FullscreenUI::GetPresentCopyPipeline()
{
  return s_state.present_copy_pipeline.get();
}

GPUPipeline* FullscreenUI::GetCarouselPipeline()
{
  return s_state.carousel_pipeline.get();
}

GPUTexture* FullscreenUI::GetPlaceholderTexture()
{
  return s_state.placeholder_texture.get();
}

std::optional<Image> FullscreenUI::LoadTextureImage(std::string_view path, u32 svg_width, u32 svg_height)
{
  // relative paths are resources
  const std::string full_path =
    Path::IsAbsolute(path) ? std::string(path) : EmuFolders::GetOverridableResourcePath(path);

  Error error;
  const std::optional<DynamicHeapArray<u8>> data = FileSystem::ReadBinaryFile(full_path.c_str(), &error);
  if (!data.has_value())
  {
    ERROR_LOG("Failed to read texture file '{}': {}", path, error.GetDescription());
    return std::nullopt;
  }

  return LoadTextureImage(path, data->cspan(), svg_width, svg_height);
}

std::optional<Image> FullscreenUI::LoadTextureImage(std::string_view filename, std::span<const u8> buffer,
                                                    u32 svg_width, u32 svg_height)
{
  std::optional<Image> image;
  Error error;

  if (StringUtil::EqualNoCase(Path::GetExtension(filename), "svg"))
  {
    image = Image();
    if (!image->RasterizeSVG(buffer, svg_width, svg_height, true, &error))
    {
      ERROR_LOG("Failed to rasterize SVG texture file '{}': {}", filename, error.GetDescription());
      image.reset();
    }
  }
  else
  {
    image = Image();
    if (!image->LoadFromBuffer(filename, buffer, &error))
    {
      ERROR_LOG("Failed to read texture resource '{}': {}", filename, error.GetDescription());
      image.reset();
    }
  }

  return image;
}

std::unique_ptr<GPUTexture> FullscreenUI::UploadTexture(std::string_view path, const Image& image)
{
  Error error;
  std::unique_ptr<GPUTexture> texture =
    g_gpu_device->FetchAndUploadTextureImage(image, GPUTexture::Flags::None, &error);
  if (!texture)
  {
    ERROR_LOG("Failed to upload texture '{}': {}", Path::GetFileTitle(path), error.GetDescription());
    return {};
  }

  DEV_LOG("Uploaded texture resource '{}' ({}x{})", path, image.GetWidth(), image.GetHeight());
  return texture;
}

void FullscreenUI::QueueTextureUploadFromBuffer(std::string_view filename, const std::span<const u8>& buffer,
                                                std::string&& insert_name, u32 svg_width, u32 svg_height,
                                                bool use_task_for_decode)
{
  if (buffer.empty())
  {
    ERROR_LOG("No data returned for {}", insert_name);
    return;
  }

  if (use_task_for_decode)
  {
    Host::QueueAsyncTask([filename = std::string(filename), buffer = DynamicHeapArray<u8>(buffer),
                          insert_name = std::move(insert_name), svg_width, svg_height]() mutable {
      QueueTextureUploadFromBuffer(filename, buffer, std::move(insert_name), svg_width, svg_height, false);
    });
    return;
  }

  std::optional<Image> image = LoadTextureImage(filename, buffer, svg_width, svg_height);
  if (!image.has_value())
    return;

  const std::lock_guard lock(s_state.shared_state_mutex);
  s_state.texture_upload_queue.emplace_back(std::move(insert_name), std::move(image.value()));
}

std::unique_ptr<GPUTexture> FullscreenUI::LoadTexture(std::string_view path, std::string_view name, u32 svg_width,
                                                      u32 svg_height)
{
  if (HTTPCache::IsHTTPURL(path))
  {
    const std::string_view filename = HTTPCache::GetURLFilename(path);
    const std::string_view& insert_name = name.empty() ? path : name;

    // avoid constructing callback until it's needed
    Error error;
    HTTPCache::LookupResult result = HTTPCache::Lookup(path, &error);
    if (result.status() == HTTPCache::LookupStatus::Miss)
    {
      result = HTTPCache::LookupOrFetch(path, &error,
                                        [filename = std::string(filename), insert_name = std::string(insert_name),
                                         svg_width, svg_height](std::span<const u8> data) mutable {
                                          QueueTextureUploadFromBuffer(filename, data, std::move(insert_name),
                                                                       svg_width, svg_height, true);
                                        });
    }

    switch (result.status())
    {
      case HTTPCache::LookupStatus::Hit:
      {
        const std::optional<Image> image = LoadTextureImage(filename, result.value().cspan(), svg_width, svg_height);
        if (image.has_value())
          return UploadTexture(path, image.value());
      }
      break;

      case HTTPCache::LookupStatus::Miss:
      {
        WARNING_LOG("Cache miss when trying to synchronously load texture from URL '{}'.", path);
      }
      break;

      case HTTPCache::LookupStatus::Error:
      {
        ERROR_LOG("Failed to load URL from cache '{}': {}", path, error.GetDescription());
      }
      break;

        DefaultCaseIsUnreachable();
    }

    return nullptr;
  }

  std::optional<Image> image(LoadTextureImage(path, svg_width, svg_height));
  if (image.has_value())
    return UploadTexture(path, image.value());

  return nullptr;
}

std::unique_ptr<GPUTexture> FullscreenUI::LoadTexture(std::string_view name)
{
  return LoadTexture(name, {}, 0, 0);
}

std::unique_ptr<GPUTexture> FullscreenUI::LoadTexture(std::string_view path, std::string_view name)
{
  return LoadTexture(path, name, 0, 0);
}

std::unique_ptr<GPUTexture> FullscreenUI::LoadTexture(std::string_view name, u32 svg_width, u32 svg_height)
{
  // ignore size hints if it's not needed, don't duplicate
  if (!TextureNeedsSVGDimensions(name))
    return LoadTexture(name, name, 0, 0);

  const SmallString wh_name = SmallString::from_format("{}#{}x{}", name, svg_width, svg_height);
  return LoadTexture(name, wh_name, svg_width, svg_height);
}

std::unique_ptr<GPUTexture> FullscreenUI::LoadTexture(std::string_view name, const ImVec2& size)
{
  return LoadTexture(name, name, static_cast<u32>(size.x), static_cast<u32>(size.y));
}

GPUTexture* FullscreenUI::FindCachedTexture(std::string_view name)
{
  // We want to return the placeholder if it's currently async loading.
  GPUTexture** tex_ptr = s_state.texture_cache.Lookup(name);
  return !tex_ptr ? nullptr : (*tex_ptr ? *tex_ptr : s_state.placeholder_texture.get());
}

GPUTexture* FullscreenUI::FindCachedTexture(std::string_view name, u32 svg_width, u32 svg_height)
{
  // ignore size hints if it's not needed, don't duplicate
  if (!TextureNeedsSVGDimensions(name))
    return FindCachedTexture(name);

  const SmallString wh_name = SmallString::from_format("{}#{}x{}", name, svg_width, svg_height);
  GPUTexture** tex_ptr = s_state.texture_cache.Lookup(wh_name.view());
  return !tex_ptr ? nullptr : (*tex_ptr ? *tex_ptr : s_state.placeholder_texture.get());
}

GPUTexture* FullscreenUI::FindCachedTexture(std::string_view name, const ImVec2& size)
{
  return FindCachedTexture(name, static_cast<u32>(size.x), static_cast<u32>(size.y));
}

GPUTexture* FullscreenUI::GetCachedTexture(std::string_view name)
{
  return GetCachedTexture(name, name);
}

GPUTexture* FullscreenUI::GetCachedTexture(std::string_view path, std::string_view name)
{
  GPUTexture** tex_ptr = s_state.texture_cache.Lookup(name);
  if (!tex_ptr)
  {
    std::unique_ptr<GPUTexture> tex = LoadTexture(path);
    if (tex)
      tex_ptr = s_state.texture_cache.Insert(std::string(name), tex.release());
  }

  return tex_ptr ? *tex_ptr : s_state.placeholder_texture.get();
}

GPUTexture* FullscreenUI::GetCachedTexture(std::string_view name, u32 svg_width, u32 svg_height)
{
  // ignore size hints if it's not needed, don't duplicate
  if (!TextureNeedsSVGDimensions(name))
    return GetCachedTexture(name);

  const SmallString wh_name = SmallString::from_format("{}#{}x{}", name, svg_width, svg_height);
  GPUTexture** tex_ptr = s_state.texture_cache.Lookup(wh_name.view());
  if (!tex_ptr)
  {
    std::unique_ptr<GPUTexture> tex = LoadTexture(name, svg_width, svg_height);
    if (tex)
      tex_ptr = s_state.texture_cache.Insert(std::string(wh_name.view()), tex.release());
  }

  return tex_ptr ? *tex_ptr : s_state.placeholder_texture.get();
}

GPUTexture* FullscreenUI::GetCachedTexture(std::string_view name, const ImVec2& size)
{
  return GetCachedTexture(name, static_cast<u32>(size.x), static_cast<u32>(size.y));
}

GPUTexture* FullscreenUI::LookupCachedTextureAsync(std::string_view path, std::string_view name, u32 svg_width,
                                                   u32 svg_height)
{
  const std::string_view lookup_name = name.empty() ? path : name;
  GPUTexture** tex_ptr = s_state.texture_cache.Lookup(lookup_name);
  if (tex_ptr)
    return *tex_ptr ? *tex_ptr : s_state.placeholder_texture.get();

  // insert the placeholder so the load won't insert if it's already evicted
  s_state.texture_cache.Insert(std::string(lookup_name), nullptr);

  // queue load
  Host::QueueAsyncTask([path = std::string(path), name = std::string(name), svg_width, svg_height]() mutable {
    std::string& insert_name = name.empty() ? path : name;
    if (HTTPCache::IsHTTPURL(path))
    {
      const std::string_view filename = HTTPCache::GetURLFilename(path);

      // avoid constructing callback until it's needed
      Error error;
      const HTTPCache::LookupResult result = HTTPCache::Lookup(path, &error);
      if (result.status() == HTTPCache::LookupStatus::Miss)
      {
        HTTPCache::LookupOrFetch(path, &error,
                                 [filename = std::string(filename), insert_name, svg_width,
                                  svg_height](const std::span<const u8>& data) mutable {
                                   QueueTextureUploadFromBuffer(filename, data, std::move(insert_name), svg_width,
                                                                svg_height, true);
                                 });
      }

      // callback won't be executed on hit
      if (result.status() == HTTPCache::LookupStatus::Hit)
      {
        QueueTextureUploadFromBuffer(filename, result.value().cspan(), std::move(insert_name), svg_width, svg_height,
                                     false);
      }
      else if (result.status() == HTTPCache::LookupStatus::Error)
      {
        ERROR_LOG("Failed to lookup texture for URL '{}': {}", path, error.GetDescription());
      }
    }
    else
    {
      std::optional<Image> image = LoadTextureImage(path, svg_width, svg_height);

      // don't bother queuing back if it doesn't exist
      if (!image.has_value())
        return;

      const std::lock_guard lock(s_state.shared_state_mutex);
      s_state.texture_upload_queue.emplace_back(std::move(insert_name), std::move(image.value()));
    }
  });

  return s_state.placeholder_texture.get();
}

GPUTexture* FullscreenUI::GetCachedTextureAsync(std::string_view name)
{
  return LookupCachedTextureAsync(name, {}, 0, 0);
}

GPUTexture* FullscreenUI::GetCachedTextureAsync(std::string_view path, std::string_view name)
{
  return LookupCachedTextureAsync(path, name, 0, 0);
}

GPUTexture* FullscreenUI::GetCachedTextureAsync(std::string_view name, u32 svg_width, u32 svg_height)
{
  // ignore size hints if it's not needed, don't duplicate
  if (!TextureNeedsSVGDimensions(name))
    return LookupCachedTextureAsync(name, {}, 0, 0);

  const SmallString wh_name = SmallString::from_format("{}#{}x{}", name, svg_width, svg_height);
  return LookupCachedTextureAsync(name, wh_name.view(), svg_width, svg_height);
}

GPUTexture* FullscreenUI::GetCachedTextureAsync(std::string_view name, const ImVec2& size)
{
  return GetCachedTextureAsync(name, static_cast<u32>(size.x), static_cast<u32>(size.y));
}

GPUTexture* FullscreenUI::InsertCachedTexture(std::string name, std::unique_ptr<GPUTexture> texture)
{
  return *s_state.texture_cache.Insert(std::move(name), texture.release());
}

bool FullscreenUI::InvalidateCachedTexture(std::string_view path)
{
  // need to do a partial match on this because SVG
  return (s_state.texture_cache.RemoveMatchingItems([&path](const std::string& key) { return key.starts_with(path); }) >
          0);
}

bool FullscreenUI::TextureNeedsSVGDimensions(std::string_view path)
{
  return StringUtil::EndsWithNoCase(Path::GetExtension(path), "svg");
}

void FullscreenUI::UploadAsyncTextures()
{
  std::unique_lock lock(s_state.shared_state_mutex);
  while (!s_state.texture_upload_queue.empty())
  {
    std::pair<std::string, Image> it(std::move(s_state.texture_upload_queue.front()));
    s_state.texture_upload_queue.pop_front();
    lock.unlock();

    // did it get evicted in the meantime? if so, don't bother uploading it
    GPUTexture** tex_ptr = s_state.texture_cache.Lookup(it.first);
    if (tex_ptr && !*tex_ptr)
    {
      std::unique_ptr<GPUTexture> tex = UploadTexture(it.first.c_str(), it.second);
      *tex_ptr = *s_state.texture_cache.Insert(std::move(it.first), tex.release());
    }

    lock.lock();
  }
}

void FullscreenUI::QueueTextureRecycle(std::unique_ptr<GPUTexture> texture)
{
  if (texture)
    s_state.texture_recycle_queue.push_back(std::move(texture));
}

void FullscreenUI::RecycleQueuedTextures()
{
  for (std::unique_ptr<GPUTexture>& tex : s_state.texture_recycle_queue)
    g_gpu_device->RecycleTexture(std::move(tex));
  s_state.texture_recycle_queue.clear();
}

void FullscreenUI::BeginTransition(TransitionStartCallback func, float time)
{
  BeginTransition(TransitionEffect::Fade, time, std::move(func));
}

void FullscreenUI::BeginTransition(TransitionEffect effect, float time, TransitionStartCallback func)
{
  if (s_state.transition_state == TransitionState::Inactive)
  {
    float real_time = (effect != TransitionEffect::None && UIStyle.Animations) ? time : 0.0f;
    if (real_time > 0.0f)
    {
      // Align the transition time so that the opacity step value is evenly distributed across the time.
      const float refresh_rate =
        g_gpu_device->HasMainSwapChain() ? g_gpu_device->GetMainSwapChain()->GetRefreshRate() : 0.0f;
      if (refresh_rate > 0.0f)
      {
        const float frame_time = 1.0f / refresh_rate;
        const float num_frames = std::ceil(time / frame_time);
        real_time = std::max(num_frames * frame_time, real_time);
      }
    }
    else
    {
      real_time = 0.0f;
    }

    s_state.transition_state = TransitionState::Starting;
    s_state.transition_effect = effect;
    s_state.transition_total_time = real_time;
    s_state.transition_remaining_time = real_time;
  }

  // chain any callback if we queue another transition in the middle of one already active. don't run it inline,
  // since we're likely being called from a window draw that is holding locks the callback may need.
  if (s_state.transition_start_callback)
  {
    if (s_state.transition_state == TransitionState::Starting)
      WARNING_LOG("More than one transition started");

    s_state.transition_start_callback = [prev = std::move(s_state.transition_start_callback),
                                         func = std::move(func)]() mutable {
      prev();
      if (func)
        func();
    };
  }
  else
  {
    s_state.transition_start_callback = std::move(func);
  }

  UpdateRunIdleState();
}

void FullscreenUI::CancelTransition()
{
  if (s_state.transition_state != TransitionState::Active)
    return;

  if (s_state.transition_start_callback)
  {
    TransitionStartCallback callback = std::move(s_state.transition_start_callback);
    s_state.transition_start_callback = {};
    callback();
  }

  s_state.transition_state = TransitionState::Inactive;
  s_state.transition_start_callback = {};
  s_state.transition_remaining_time = 0.0f;
}

void FullscreenUI::BeginTransition(float time, TransitionStartCallback func)
{
  BeginTransition(TransitionEffect::Fade, time, std::move(func));
}

bool FullscreenUI::IsTransitionActive()
{
  return (s_state.transition_state != TransitionState::Inactive);
}

FullscreenUI::TransitionState FullscreenUI::GetTransitionState()
{
  return s_state.transition_state;
}

GPUTexture* FullscreenUI::GetTransitionRenderTexture(GPUSwapChain* const swap_chain)
{
  const u32 swap_chain_width = swap_chain->GetPostRotatedWidth();
  const u32 swap_chain_height = swap_chain->GetPostRotatedHeight();
  if (!g_gpu_device->ResizeTexture(&s_state.transition_current_texture, swap_chain_width, swap_chain_height,
                                   GPUTexture::Type::RenderTarget, swap_chain->GetFormat(), GPUTexture::Flags::None,
                                   false))
  {
    ERROR_LOG("Failed to allocate {}x{} texture for transition, cancelling.", swap_chain_width, swap_chain_height);
    s_state.transition_state = TransitionState::Inactive;
    return nullptr;
  }

  return s_state.transition_current_texture.get();
}

bool FullscreenUI::CompilePipelines(Error* error)
{
  const RenderAPI render_api = g_gpu_device->GetRenderAPI();
  const ShaderGen shadergen(render_api, ShaderGen::GetShaderLanguageForAPI(render_api), false, false);
  GPUSwapChain* const swap_chain = g_gpu_device->GetMainSwapChain();

  std::unique_ptr<GPUShader> vs = g_gpu_device->CreateShader(GPUShaderStage::Vertex, shadergen.GetLanguage(),
                                                             shadergen.GeneratePassthroughVertexShader(), error);
  std::unique_ptr<GPUShader> fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(),
                                                             shadergen.GenerateTransitionFragmentShader(false), error);
  if (!vs || !fs)
  {
    Error::AddPrefix(error, "Failed to compile transition shaders: ");
    return false;
  }
  GL_OBJECT_NAME(vs, "Transition Vertex Shader");
  GL_OBJECT_NAME(fs, "Transition Blend Fragment Shader");

  GPUPipeline::GraphicsConfig plconfig;
  GPUBackend::SetScreenQuadInputLayout(plconfig);
  plconfig.layout = GPUPipeline::Layout::MultiTextureAndPushConstants;
  plconfig.rasterization = GPUPipeline::RasterizationState::GetNoCullState();
  plconfig.depth = GPUPipeline::DepthState::GetNoTestsState();
  plconfig.blend = GPUPipeline::BlendState::GetNoBlendingState();
  plconfig.SetTargetFormats(swap_chain ? swap_chain->GetFormat() : GPUTextureFormat::RGBA8);
  plconfig.render_pass_flags = GPUPipeline::NoRenderPassFlags;
  plconfig.vertex_shader = vs.get();
  plconfig.geometry_shader = nullptr;
  plconfig.fragment_shader = fs.get();

  s_state.transition_blend_pipeline = g_gpu_device->CreatePipeline(plconfig, error);
  if (!s_state.transition_blend_pipeline)
  {
    Error::AddPrefix(error, "Failed to create transition pipeline: ");
    return false;
  }
  GL_OBJECT_NAME(s_state.transition_blend_pipeline, "Transition Blend Pipeline");

  fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(),
                                  shadergen.GenerateTransitionFragmentShader(true), error);
  if (!fs)
  {
    Error::AddPrefix(error, "Failed to compile transition shaders: ");
    return false;
  }
  GL_OBJECT_NAME(fs, "Transition Zoom Fragment Shader");
  plconfig.fragment_shader = fs.get();
  s_state.transition_zoom_pipeline = g_gpu_device->CreatePipeline(plconfig, error);
  if (!s_state.transition_zoom_pipeline)
  {
    Error::AddPrefix(error, "Failed to create transition pipeline: ");
    return false;
  }
  GL_OBJECT_NAME(s_state.transition_zoom_pipeline, "Transition Zoom Pipeline");

  fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(),
                                  shadergen.GenerateCopyFragmentShader(false), error);
  if (!fs)
    return false;
  GL_OBJECT_NAME(fs, "Copy Fragment Shader");

  plconfig.layout = GPUPipeline::Layout::SingleTextureAndPushConstants;
  plconfig.fragment_shader = fs.get();
  if (!(s_state.present_copy_pipeline = g_gpu_device->CreatePipeline(plconfig, error)))
    return false;
  GL_OBJECT_NAME(s_state.present_copy_pipeline, "Present Copy Pipeline");

  fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(),
                                  shadergen.GenerateGaussianBlurFragmentShader(), error);
  if (!fs)
    return false;
  GL_OBJECT_NAME(fs, "Blur Fragment Shader");
  plconfig.fragment_shader = fs.get();
  if (!(s_state.blur_render_pipeline = g_gpu_device->CreatePipeline(plconfig, error)))
    return false;
  GL_OBJECT_NAME(s_state.blur_render_pipeline, "Blur Render Pipeline");

  vs = g_gpu_device->CreateShader(GPUShaderStage::Vertex, shadergen.GetLanguage(),
                                  shadergen.GenerateImGuiBlurVertexShader(), error);
  if (!vs)
    return false;
  GL_OBJECT_NAME(vs, "Blur Apply Vertex Shader");

  fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(),
                                  shadergen.GenerateImGuiBlurFragmentShader(), error);
  if (!fs)
    return false;
  GL_OBJECT_NAME(fs, "Blur Apply Fragment Shader");

  // Don't need texture coordinates, only pos+color.
  static constexpr GPUPipeline::VertexAttribute imgui_attributes[] = {
    GPUPipeline::VertexAttribute::Make(0, GPUPipeline::VertexAttribute::Semantic::Position, 0,
                                       GPUPipeline::VertexAttribute::Type::Float, 2, OFFSETOF(ImDrawVert, pos)),
    GPUPipeline::VertexAttribute::Make(1, GPUPipeline::VertexAttribute::Semantic::Color, 0,
                                       GPUPipeline::VertexAttribute::Type::UNorm8, 4, OFFSETOF(ImDrawVert, col)),
  };

  plconfig.layout = GPUPipeline::Layout::SingleTextureAndUBO;
  plconfig.input_layout.vertex_attributes = imgui_attributes;
  plconfig.input_layout.vertex_stride = sizeof(ImDrawVert);
  plconfig.primitive = GPUPipeline::Primitive::Triangles;
  plconfig.blend = GPUPipeline::BlendState::GetAlphaBlendingState();
  plconfig.blend.write_mask = 0x7;
  plconfig.vertex_shader = vs.get();
  plconfig.fragment_shader = fs.get();
  s_state.blur_apply_pipeline = g_gpu_device->CreatePipeline(plconfig, error);
  if (!s_state.blur_apply_pipeline)
    return false;

  GL_OBJECT_NAME(s_state.blur_apply_pipeline, "Blur Apply Pipeline");

  // Game list carousel covers, with the reflection fade and rounded corners for generated artwork.
  const auto uniforms = {"float4x4 u_mvp",     "float4 u_color",         "float u_fade_start",
                         "float u_fade_scale", "float2 u_corner_radius", "float u_flip_y"};

  // Quad is generated from the vertex ID, with the origin at the bottom-centre of the cover.
  std::stringstream ss;
  shadergen.WriteHeader(ss);
  shadergen.DeclareUniformBuffer(ss, uniforms, true);
  shadergen.DeclareVertexEntryPoint(ss, {}, 0, 1, {}, true);
  ss << R"(
{
  v_tex0 = float2(float(v_id & 1u), float(v_id >> 1u));
  v_pos = mul(u_mvp, float4(v_tex0.x - 0.5, v_tex0.y - 1.0, 0.0, 1.0));
  #if API_VULKAN
    v_pos.y = -v_pos.y;
  #endif
}
)";
  vs = g_gpu_device->CreateShader(GPUShaderStage::Vertex, shadergen.GetLanguage(), ss.str(), error);
  if (!vs)
    return false;
  GL_OBJECT_NAME(vs, "Carousel Vertex Shader");

  // Rendered textures are upside down on lower-left origin APIs, the fade and corners use the unflipped position.
  ss.str(std::string());
  shadergen.WriteHeader(ss);
  shadergen.DeclareUniformBuffer(ss, uniforms, true);
  shadergen.DeclareTexture(ss, "samp0", 0);
  shadergen.DeclareFragmentEntryPoint(ss, 0, 1);
  ss << R"(
{
  float2 coords = float2(v_tex0.x, (u_flip_y != 0.0) ? (1.0 - v_tex0.y) : v_tex0.y);
  o_col0 = u_color * SAMPLE_TEXTURE(samp0, coords);
  if (u_fade_scale > 0.0)
    o_col0.a *= saturate((v_tex0.y - u_fade_start) * u_fade_scale);
  if (u_corner_radius.x > 0.0)
  {
    float2 corner = max(abs(v_tex0 - float2(0.5, 0.5)) - (float2(0.5, 0.5) - u_corner_radius), float2(0.0, 0.0));
    float dist = length(corner / u_corner_radius) - 1.0;
    o_col0.a *= saturate(0.5 - dist / max(fwidth(dist), 0.00001));
  }
}
)";
  fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(), ss.str(), error);
  if (!fs)
    return false;
  GL_OBJECT_NAME(fs, "Carousel Fragment Shader");

  plconfig = {};
  plconfig.layout = GPUPipeline::Layout::SingleTextureAndPushConstants;
  plconfig.primitive = GPUPipeline::Primitive::TriangleStrips;
  plconfig.rasterization = GPUPipeline::RasterizationState::GetNoCullState();
  plconfig.depth = GPUPipeline::DepthState::GetNoTestsState();
  plconfig.blend = GPUPipeline::BlendState::GetAlphaBlendingState();
  plconfig.blend.write_mask = 0x7;
  plconfig.SetTargetFormats(swap_chain ? swap_chain->GetFormat() : GPUTextureFormat::RGBA8);
  plconfig.render_pass_flags = GPUPipeline::NoRenderPassFlags;
  plconfig.vertex_shader = vs.get();
  plconfig.geometry_shader = nullptr;
  plconfig.fragment_shader = fs.get();
  s_state.carousel_pipeline = g_gpu_device->CreatePipeline(plconfig, error);
  if (!s_state.carousel_pipeline)
    return false;

  GL_OBJECT_NAME(s_state.carousel_pipeline, "Carousel Pipeline");
  return true;
}

void FullscreenUI::RenderTransitionBlend(GPUSwapChain* swap_chain, GPUTexture* const transition_texture)
{
  if (s_state.transition_state == TransitionState::Starting)
  {
    // copy current frame
    if (!g_gpu_device->ResizeTexture(&s_state.transition_prev_texture, transition_texture->GetWidth(),
                                     transition_texture->GetHeight(), GPUTexture::Type::RenderTarget,
                                     transition_texture->GetFormat(), GPUTexture::Flags::None, false))
    {
      ERROR_LOG("Failed to allocate {}x{} texture for transition, cancelling.", transition_texture->GetWidth(),
                transition_texture->GetHeight());
      s_state.transition_state = TransitionState::Inactive;
      return;
    }

    g_gpu_device->CopyTextureRegion(s_state.transition_prev_texture.get(), 0, 0, 0, 0, transition_texture, 0, 0, 0, 0,
                                    transition_texture->GetWidth(), transition_texture->GetHeight());

    s_state.transition_state = TransitionState::Active;
  }

  const float transition_alpha = s_state.transition_remaining_time / s_state.transition_total_time;
  GPUTexture* textures[2];
  GPUPipeline* pipeline;
  float uniforms[4];

  // The textures are in framebuffer orientation, so the slide direction needs to follow the prerotation.
  const auto set_slide_offset = [&uniforms, swap_chain](float offset) {
    static constexpr const float slide_axis[8][2] = {{1.0f, 0.0f},  {0.0f, 1.0f},  {-1.0f, 0.0f}, {0.0f, -1.0f},
                                                     {-1.0f, 0.0f}, {0.0f, -1.0f}, {1.0f, 0.0f},  {0.0f, 1.0f}};
    const float* const axis = slide_axis[static_cast<size_t>(swap_chain->GetPreRotation())];
    uniforms[2] = offset * axis[0];
    uniforms[3] = offset * axis[1];
  };

  switch (s_state.transition_effect)
  {
    case TransitionEffect::Fade:
    {
      uniforms[0] = 1.0f - transition_alpha;
      uniforms[1] = transition_alpha;
      uniforms[2] = 0.0f;
      uniforms[3] = 0.0f;
      textures[0] = transition_texture;
      textures[1] = s_state.transition_prev_texture.get();
      pipeline = s_state.transition_blend_pipeline.get();
    }
    break;

    case TransitionEffect::ZoomIn:
    {
      static constexpr float START_SCALE = 0.95f;
      uniforms[1] = Easing::InCubic(transition_alpha);
      uniforms[0] = 1.0f - uniforms[1];
      uniforms[2] = START_SCALE + ((1.0f - START_SCALE) * uniforms[0]);
      uniforms[3] = uniforms[2];
      textures[0] = transition_texture;
      textures[1] = s_state.transition_prev_texture.get();
      pipeline = s_state.transition_zoom_pipeline.get();
    }
    break;

    case TransitionEffect::ZoomOut:
    {
      static constexpr float END_SCALE = 0.95f;
      uniforms[0] = Easing::InCubic(transition_alpha);
      uniforms[1] = 1.0f - uniforms[0];
      uniforms[2] = 1.0f + ((END_SCALE - 1.0f) * uniforms[1]);
      uniforms[3] = uniforms[2];
      textures[0] = s_state.transition_prev_texture.get();
      textures[1] = transition_texture;
      pipeline = s_state.transition_zoom_pipeline.get();
    }
    break;

    case TransitionEffect::SlideLeft:
    {
      static constexpr float START_POSITION = 0.95f;
      uniforms[1] = Easing::InCubic(transition_alpha);
      uniforms[0] = 1.0f - uniforms[1];
      set_slide_offset((1.0f - START_POSITION) * (1.0f - uniforms[0]));
      textures[0] = transition_texture;
      textures[1] = s_state.transition_prev_texture.get();
      pipeline = s_state.transition_blend_pipeline.get();
    }
    break;

    case TransitionEffect::SlideRight:
    {
      static constexpr float START_POSITION = 0.95f;
      uniforms[1] = Easing::InCubic(transition_alpha);
      uniforms[0] = 1.0f - uniforms[1];
      set_slide_offset(-((1.0f - START_POSITION) * (1.0f - uniforms[0])));
      textures[0] = transition_texture;
      textures[1] = s_state.transition_prev_texture.get();
      pipeline = s_state.transition_blend_pipeline.get();
    }
    break;

      DefaultCaseIsUnreachable();
  }

  g_gpu_device->SetPipeline(pipeline);
  g_gpu_device->SetTextureSampler(0, textures[0], g_gpu_device->GetNearestSampler());
  g_gpu_device->SetTextureSampler(1, textures[1], g_gpu_device->GetNearestSampler());
  g_gpu_device->SetViewportAndScissor(0, 0, swap_chain->GetPostRotatedWidth(), swap_chain->GetPostRotatedHeight());

  const GSVector2i size = swap_chain->GetPostRotatedSizeVec();
  const GSVector4 uv_rect = g_gpu_device->UsesLowerLeftOrigin() ? GSVector4::cxpr(0.0f, 1.0f, 1.0f, 0.0f) :
                                                                  GSVector4::cxpr(0.0f, 0.0f, 1.0f, 1.0f);
  VideoPresenter::DrawScreenQuad(GSVector4i::loadh(size), uv_rect, size, size, DisplayRotation::Normal,
                                 WindowInfoPrerotation::Identity, uniforms, sizeof(uniforms));

  // Don't leave it bound.
  g_gpu_device->SetTextureSampler(0, nullptr, nullptr);
  g_gpu_device->SetTextureSampler(1, nullptr, nullptr);
}

void FullscreenUI::UpdateTransitionState()
{
  if (s_state.transition_state == TransitionState::Inactive)
    return;

  // this callback will exist after starting if a second transition gets queued
  if (s_state.transition_start_callback)
  {
    TransitionStartCallback callback = std::move(s_state.transition_start_callback);
    s_state.transition_start_callback = {};
    callback();
  }

  s_state.transition_remaining_time -= ImGui::GetIO().DeltaTime;
  if (s_state.transition_remaining_time <= 0.0f)
  {
    // At 1080p we're only talking 2MB of VRAM, 16MB at 4K.. saves reallocating it on the next transition.
    // g_gpu_device->RecycleTexture(std::move(s_state.transition_current_texture));
    // g_gpu_device->RecycleTexture(std::move(s_state.transition_prev_texture));
    s_state.transition_state = TransitionState::Inactive;
    UpdateRunIdleState();
  }
}

bool FullscreenUI::CanBlurBackground()
{
  // If there's no video presenter, we have no way to get the current backbuffer for blurring, so don't even try.
  return VideoThread::HasGPUBackend();
}

void FullscreenUI::InvalidateBlurBackground()
{
  s_state.blur_valid = false;
}

GPUTexture* FullscreenUI::GetBlurRenderTexture(GPUSwapChain* const swap_chain)
{
  if (!s_state.blur_active)
    return nullptr;

  // clear for next frame
  s_state.blur_active = false;

  const u32 swap_chain_width = swap_chain->GetPostRotatedWidth();
  const u32 swap_chain_height = swap_chain->GetPostRotatedHeight();
  u32 blur_width, blur_height;
  if ((static_cast<float>(swap_chain_width) / static_cast<float>(swap_chain_height)) >
      (static_cast<float>(BLUR_TARGET_WIDTH) / static_cast<float>(BLUR_TARGET_HEIGHT)))
  {
    blur_width = BLUR_TARGET_WIDTH;
    blur_height = static_cast<u32>(BLUR_TARGET_WIDTH * swap_chain_height / swap_chain_width);
  }
  else
  {
    blur_height = BLUR_TARGET_HEIGHT;
    blur_width = static_cast<u32>(BLUR_TARGET_HEIGHT * swap_chain_width / swap_chain_height);
  }

  if (!s_state.blur_source_texture || s_state.blur_source_texture->GetWidth() != swap_chain_width ||
      s_state.blur_source_texture->GetHeight() != swap_chain_height)
  {
    if (!g_gpu_device->ResizeTexture(&s_state.blur_source_texture, swap_chain_width, swap_chain_height,
                                     GPUTexture::Type::RenderTarget, swap_chain->GetFormat(), GPUTexture::Flags::None,
                                     false) ||
        !g_gpu_device->ResizeTexture(&s_state.blur_intermediate_texture, blur_width, blur_height,
                                     GPUTexture::Type::RenderTarget, swap_chain->GetFormat(), GPUTexture::Flags::None,
                                     false) ||
        !g_gpu_device->ResizeTexture(&s_state.blur_output_texture, blur_width, blur_height,
                                     GPUTexture::Type::RenderTarget, swap_chain->GetFormat(), GPUTexture::Flags::None,
                                     false))
    {
      ERROR_LOG("Failed to allocate {}x{}/{}x{} blur source texture.", swap_chain_width, swap_chain_height, blur_width,
                blur_height);
      g_gpu_device->RecycleTexture(std::move(s_state.blur_source_texture));
      g_gpu_device->RecycleTexture(std::move(s_state.blur_intermediate_texture));
      g_gpu_device->RecycleTexture(std::move(s_state.blur_output_texture));
      return nullptr;
    }

    s_state.blur_texture_scale =
      GSVector2(s_state.blur_output_texture->GetSizeVec()) / GSVector2(s_state.blur_source_texture->GetSizeVec());
    s_state.blur_valid = false;
  }

  // skip rendering blur if it's unchanged
  GL_INS_FMT("Blur active, needs render: {}, scale: {}", !s_state.blur_valid, s_state.blur_texture_scale);
  return s_state.blur_valid ? nullptr : s_state.blur_source_texture.get();
}

const GSVector2& FullscreenUI::GetBlurTextureScale()
{
  return s_state.blur_texture_scale;
}

void FullscreenUI::RenderBlur(GPUSwapChain* const swap_chain, GPUTexture* const blur_render_texture)
{
  DebugAssert(s_state.blur_source_texture && s_state.blur_source_texture.get() == blur_render_texture);
  DebugAssert(s_state.blur_intermediate_texture);
  DebugAssert(s_state.blur_output_texture);
  DebugAssert(s_state.blur_render_pipeline);

  // We only blur the area of the screen where we need it for a background to save GPU cycles.
  // But because the blur is over a wide range of pixels, we need to expand the are on the first pass.
  static constexpr s32 BLUR_RADIUS = 30 + 1;

  // Scale the active area to the downsampled texture.
  const GSVector2i source_size_vec = s_state.blur_source_texture->GetSizeVec();
  const GSVector2i size_vec = s_state.blur_output_texture->GetSizeVec();
  const GSVector4i viewport = GSVector4i::loadh(size_vec);
  const GSVector4 blur_rect = GSVector4(
    GPUSwapChain::PreRotateClipRect(swap_chain->GetPreRotation(), swap_chain->GetSizeVec(), s_state.blur_rect));
  const GSVector4 scaled_blur_rectf = blur_rect * GSVector4::xyxy(s_state.blur_texture_scale);
  const GSVector4i scaled_blur_rect = GSVector4i(scaled_blur_rectf.floor().blend32<12>(scaled_blur_rectf.ceil()));
  const GSVector2 texel_size = GSVector2::cxpr(1.0f) / GSVector2(size_vec);

  GL_SCOPE_FMT("RenderDisplayBlur() Rect={}, ScaledRect={}", blur_rect, scaled_blur_rect);
  blur_render_texture->MakeReadyForSampling();
  g_gpu_device->SetViewport(viewport);

  GPUTexture* source_texture = s_state.blur_source_texture.get();
  if (!source_size_vec.eq(size_vec))
  {
    // Downsample is pulling more pixels than the first blur.
    const GSVector4i draw_rect =
      scaled_blur_rect.add32(GSVector4i::cxpr(-BLUR_RADIUS * 2, -BLUR_RADIUS * 2, BLUR_RADIUS * 2, BLUR_RADIUS * 2))
        .rintersect(viewport);

    GSVector4 uv_rect = GSVector4(draw_rect) * GSVector4::xyxy(texel_size);
    if (g_gpu_device->UsesLowerLeftOrigin())
      uv_rect = uv_rect.blend32<10>(GSVector4::cxpr(1.0f) - uv_rect);

    GL_SCOPE_FMT("Downsample Framebuffer: Rect={}", draw_rect);
    g_gpu_device->InvalidateRenderTarget(s_state.blur_output_texture.get());
    g_gpu_device->SetRenderTarget(s_state.blur_output_texture.get());
    g_gpu_device->SetPipeline(s_state.present_copy_pipeline.get());
    g_gpu_device->SetTextureSampler(0, blur_render_texture, g_gpu_device->GetLinearSampler());
    VideoPresenter::DrawScreenQuad(draw_rect, uv_rect, size_vec, size_vec, DisplayRotation::Normal,
                                   WindowInfoPrerotation::Identity, nullptr, 0);
    s_state.blur_output_texture->MakeReadyForSampling();
    source_texture = s_state.blur_output_texture.get();
  }

  RenderGaussianBlur(source_texture, s_state.blur_intermediate_texture.get(), s_state.blur_output_texture.get(),
                     scaled_blur_rect);
  s_state.blur_valid = true;
}

void FullscreenUI::RenderGaussianBlur(GPUTexture* source, GPUTexture* intermediate, GPUTexture* output,
                                      const GSVector4i& blur_rect)
{
  static constexpr s32 BLUR_RADIUS = 30 + 1;
  const GSVector2i size_vec = output->GetSizeVec();
  const GSVector4i viewport = GSVector4i::loadh(size_vec);
  const GSVector2 texel_size = GSVector2::cxpr(1.0f) / GSVector2(size_vec);

  source->MakeReadyForSampling();
  g_gpu_device->SetViewportAndScissor(viewport);
  g_gpu_device->SetPipeline(s_state.blur_render_pipeline.get());

  // Keep the horizontal pass wider so the vertical pass has enough samples at the edges.
  {
    const GSVector4i draw_rect =
      blur_rect.add32(GSVector4i::cxpr(-BLUR_RADIUS, -BLUR_RADIUS, BLUR_RADIUS, BLUR_RADIUS)).rintersect(viewport);
    GSVector4 uv_rect = GSVector4(draw_rect) * GSVector4::xyxy(texel_size);
    if (g_gpu_device->UsesLowerLeftOrigin())
      uv_rect = uv_rect.blend32<10>(GSVector4::cxpr(1.0f) - uv_rect);

    GL_SCOPE_FMT("Horizontal Blur: Rect={}", draw_rect);
    g_gpu_device->InvalidateRenderTarget(intermediate);
    g_gpu_device->SetRenderTarget(intermediate);
    g_gpu_device->SetTextureSampler(0, source, g_gpu_device->GetLinearSampler());

    const GSVector2 uniforms = texel_size.insert32<1, 1>(GSVector2::zero());
    VideoPresenter::DrawScreenQuad(draw_rect, uv_rect, size_vec, size_vec, DisplayRotation::Normal,
                                   WindowInfoPrerotation::Identity, &uniforms, sizeof(uniforms));
  }

  {
    // Second pass can be clamped to the actual sampled area. Add one for bilinear filtering.
    const GSVector4i draw_rect = blur_rect.add32(GSVector4i::cxpr(-1, -1, 1, 1)).rintersect(viewport);
    GSVector4 uv_rect = GSVector4(draw_rect) * GSVector4::xyxy(texel_size);
    if (g_gpu_device->UsesLowerLeftOrigin())
      uv_rect = uv_rect.blend32<10>(GSVector4::cxpr(1.0f) - uv_rect);

    GL_SCOPE_FMT("Vertical Blur: Rect={}", draw_rect);
    intermediate->MakeReadyForSampling();
    g_gpu_device->InvalidateRenderTarget(output);
    g_gpu_device->SetRenderTarget(output);
    g_gpu_device->SetTextureSampler(0, intermediate, g_gpu_device->GetLinearSampler());

    const GSVector2 uniforms = texel_size.insert32<0, 0>(GSVector2::zero());
    VideoPresenter::DrawScreenQuad(draw_rect, uv_rect, size_vec, size_vec, DisplayRotation::Normal,
                                   WindowInfoPrerotation::Identity, &uniforms, sizeof(uniforms));
  }

  output->MakeReadyForSampling();
}

GPUTexture* FullscreenUI::GetBlurredHeaderBackground(GPUTexture* image, std::string_view image_key, const ImVec2& size)
{
  // Don't blur the placeholder texture or invalid sizes.
  if (!image || image == s_state.placeholder_texture.get() || size.x <= 0.0f || size.y <= 0.0f)
    return nullptr;

  // Keep the blur radius comparable to the display blur at different output resolutions.
  const float scale =
    std::min({1.0f, static_cast<float>(BLUR_TARGET_WIDTH) / size.x, static_cast<float>(BLUR_TARGET_HEIGHT) / size.y});
  const u32 width = std::max(1u, static_cast<u32>(std::ceil(size.x * scale)));
  const u32 height = std::max(1u, static_cast<u32>(std::ceil(size.y * scale)));
  const GPUTextureFormat format =
    g_gpu_device->HasMainSwapChain() ? g_gpu_device->GetMainSwapChain()->GetFormat() : GPUTextureFormat::RGBA8;

  if (!s_state.header_background_output_texture || s_state.header_background_output_texture->GetWidth() != width ||
      s_state.header_background_output_texture->GetHeight() != height ||
      s_state.header_background_output_texture->GetFormat() != format)
  {
    if (!g_gpu_device->ResizeTexture(&s_state.header_background_intermediate_texture, width, height,
                                     GPUTexture::Type::RenderTarget, format, GPUTexture::Flags::None, false) ||
        !g_gpu_device->ResizeTexture(&s_state.header_background_output_texture, width, height,
                                     GPUTexture::Type::RenderTarget, format, GPUTexture::Flags::None, false))
    {
      ERROR_LOG("Failed to allocate {}x{} header background textures.", width, height);
      g_gpu_device->RecycleTexture(std::move(s_state.header_background_intermediate_texture));
      g_gpu_device->RecycleTexture(std::move(s_state.header_background_output_texture));
      s_state.header_background_valid = false;
      return nullptr;
    }

    s_state.header_background_valid = false;
  }

  // If the size nor image have changed, keep using the old image to avoid GPU load.
  if (s_state.header_background_image_key != image_key)
  {
    s_state.header_background_image_key = image_key;
    s_state.header_background_valid = false;
  }

  GPUTexture* const target = s_state.header_background_output_texture.get();
  if (s_state.header_background_valid)
    return target;

  GSVector4 uv_rect =
    ImRectToGSVector(FitImage(ImVec2(static_cast<float>(width), static_cast<float>(height)),
                              ImVec2(static_cast<float>(image->GetWidth()), static_cast<float>(image->GetHeight()))));
  if (g_gpu_device->UsesLowerLeftOrigin())
    uv_rect = uv_rect.blend32<10>(GSVector4::cxpr(1.0f) - uv_rect);

  image->MakeReadyForSampling();

  // Downsample first.
  const GSVector2i target_size(static_cast<s32>(width), static_cast<s32>(height));
  const GSVector4i target_rect = GSVector4i::loadh(target_size);
  g_gpu_device->InvalidateRenderTarget(target);
  g_gpu_device->SetRenderTarget(target);
  g_gpu_device->SetViewportAndScissor(target_rect);
  g_gpu_device->SetPipeline(s_state.present_copy_pipeline.get());
  g_gpu_device->SetTextureSampler(0, image, g_gpu_device->GetLinearSampler());
  VideoPresenter::DrawScreenQuad(target_rect, uv_rect, target_size, target_size, DisplayRotation::Normal,
                                 WindowInfoPrerotation::Identity, nullptr, 0);

  RenderGaussianBlur(s_state.header_background_output_texture.get(),
                     s_state.header_background_intermediate_texture.get(),
                     s_state.header_background_output_texture.get(), target_rect);

  s_state.header_background_valid = true;
  return s_state.header_background_output_texture.get();
}

bool FullscreenUI::BeginBlurBackground(ImDrawList* const dl, const ImVec2& bb_min, const ImVec2& bb_max)
{
  if (!CanBlurBackground())
    return false;

  const GSVector4i bounds =
    GSVector4i(GSVector4::xyxy(GSVector2::load<false>(&bb_min.x).floor(), GSVector2::load<false>(&bb_max.x).ceil()));

  if (s_state.blur_valid)
  {
    // If the rectangle gets larger, invalidate it.
    const GSVector4i prev_rect = s_state.blur_rect;
    s_state.blur_rect = s_state.blur_rect.runion(bounds);
    s_state.blur_valid &= s_state.blur_rect.eq(prev_rect);
  }

  s_state.blur_rect = (s_state.blur_active || s_state.blur_valid) ? s_state.blur_rect.runion(bounds) : bounds;
  s_state.blur_active = true;

  // should flush the current draw, if any
  // the callback is set in EndBlurBackground(), imgui asserts if a command with a callback changes vertex offset
  if (dl->CmdBuffer.back().ElemCount > 0)
    dl->AddDrawCmd();

  // use vertex rounding because we don't have the imgui texture..
  dl->PushDrawFlag(ImDrawFlags_UseTexForRoundCorners, false);
  return true;
}

void FullscreenUI::EndBlurBackground(ImDrawList* const dl)
{
  ImDrawCmd* const curr_cmd = &dl->CmdBuffer.Data[dl->CmdBuffer.Size - 1];
  if (curr_cmd->ElemCount == 0)
  {
    GL_INS("No vertices drawn with blur background, skipping.");
  }
  else
  {
    // flush the blurred draw
    curr_cmd->UserCallback = &DrawWithBlurTexture;
    dl->AddDrawCmd();
  }

  dl->PopDrawFlag();
}

void FullscreenUI::DrawWithBlurTexture(const ImDrawList* parent_list, const ImDrawCmd* cmd, u32 base_vertex,
                                       u32 base_index)
{
  g_gpu_device->SetPipeline(s_state.blur_apply_pipeline.get());
  g_gpu_device->SetTextureSampler(0, s_state.blur_output_texture.get(), g_gpu_device->GetLinearSampler());
  g_gpu_device->DrawIndexed(cmd->ElemCount, base_index + cmd->IdxOffset, base_vertex + cmd->VtxOffset);
}

void FullscreenUI::UpdateTextStyles()
{
  UIStyle.HeadingText = {UIStyle.LargeFontSize, UIStyle.BoldFontWeight, UIStyle.BackgroundTextColor};
  UIStyle.TitleText = {UIStyle.MediumFontSize, UIStyle.BoldFontWeight, UIStyle.BackgroundTextColor};
  UIStyle.BodyText = {UIStyle.MediumFontSize, UIStyle.NormalFontWeight, UIStyle.BackgroundTextColor};
  UIStyle.MutedText = {UIStyle.MediumFontSize, UIStyle.NormalFontWeight, UIStyle.MutedTextColor};
  UIStyle.SmallBoldText = {UIStyle.MediumSmallFontSize, UIStyle.BoldFontWeight, UIStyle.BackgroundTextColor};
  UIStyle.SmallMutedText = {UIStyle.MediumSmallFontSize, UIStyle.NormalFontWeight, UIStyle.MutedTextColor};
}

bool FullscreenUI::UpdateLayoutScale()
{
  static constexpr float LAYOUT_RATIO = LAYOUT_SCREEN_WIDTH / LAYOUT_SCREEN_HEIGHT;
  const ImGuiIO& io = ImGui::GetIO();

  const float screen_width = io.DisplaySize.x;
  const float screen_height = io.DisplaySize.y;
  const float screen_ratio = screen_width / screen_height;
  const float old_scale = UIStyle.LayoutScale;

  if (screen_ratio > LAYOUT_RATIO)
  {
    // screen is wider, use height, pad width
    UIStyle.LayoutScale = std::max(screen_height / LAYOUT_SCREEN_HEIGHT, 0.1f);
    UIStyle.LayoutPaddingTop = 0.0f;
    UIStyle.LayoutPaddingLeft = (screen_width - (LAYOUT_SCREEN_WIDTH * UIStyle.LayoutScale)) / 2.0f;
  }
  else
  {
    // screen is taller, use width, pad height
    UIStyle.LayoutScale = std::max(screen_width / LAYOUT_SCREEN_WIDTH, 0.1f);
    UIStyle.LayoutPaddingTop = (screen_height - (LAYOUT_SCREEN_HEIGHT * UIStyle.LayoutScale)) / 2.0f;
    UIStyle.LayoutPaddingLeft = 0.0f;
  }

  UIStyle.RcpLayoutScale = 1.0f / UIStyle.LayoutScale;
  UIStyle.LargeFontSize = LayoutScale(LAYOUT_LARGE_FONT_SIZE);
  UIStyle.MediumFontSize = LayoutScale(LAYOUT_MEDIUM_FONT_SIZE);
  UIStyle.MediumLargeFontSize = LayoutScale(LAYOUT_MEDIUM_LARGE_FONT_SIZE);
  UIStyle.MediumSmallFontSize = LayoutScale(LAYOUT_MEDIUM_SMALL_FONT_SIZE);
  UpdateTextStyles();

  return (UIStyle.LayoutScale != old_scale);
}

FullscreenUI::IconStackString::IconStackString(std::string_view icon, std::string_view str)
{
  SmallStackString::format("{} {}", icon, Host::TranslateToStringView(FSUI_TR_CONTEXT, str));
}

FullscreenUI::IconStackString::IconStackString(std::string_view icon, std::string_view str, std::string_view suffix)
{
  SmallStackString::format("{} {}##{}", icon, Host::TranslateToStringView(FSUI_TR_CONTEXT, str), suffix);
}

void FullscreenUI::FormatIconString(SmallStringBase& str, std::string_view icon, std::string_view label)
{
  str.format("{} {}", icon, Host::TranslateToStringView(FSUI_TR_CONTEXT, label));
}

ImRect FullscreenUI::CenterImage(const ImVec2& fit_size, const ImVec2& image_size)
{
  const float fit_ar = fit_size.x / fit_size.y;
  const float image_ar = image_size.x / image_size.y;

  ImRect ret;
  if (fit_ar > image_ar)
  {
    // center horizontally
    const float width = ImFloor(fit_size.y * image_ar);
    const float offset = ImFloor((fit_size.x - width) * 0.5f);
    const float height = fit_size.y;
    ret = ImRect(ImVec2(offset, 0.0f), ImVec2(offset + width, height));
  }
  else
  {
    // center vertically
    const float height = ImFloor(fit_size.x / image_ar);
    const float offset = ImFloor((fit_size.y - height) * 0.5f);
    const float width = fit_size.x;
    ret = ImRect(ImVec2(0.0f, offset), ImVec2(width, offset + height));
  }

  return ret;
}

ImRect FullscreenUI::CenterImage(const ImVec2& fit_rect, const GPUTexture* texture)
{
  const GSVector2 texture_size = GSVector2(texture->GetSizeVec());
  return CenterImage(fit_rect, ImVec2(texture_size.x, texture_size.y));
}

ImRect FullscreenUI::CenterImage(const ImRect& fit_rect, const ImVec2& image_size)
{
  ImRect ret(CenterImage(fit_rect.Max - fit_rect.Min, image_size));
  ret.Translate(fit_rect.Min);
  return ret;
}

ImRect FullscreenUI::CenterImage(const ImRect& fit_rect, const GPUTexture* texture)
{
  const GSVector2 texture_size = GSVector2(texture->GetSizeVec());
  return CenterImage(fit_rect, ImVec2(texture_size.x, texture_size.y));
}

void FullscreenUI::DrawEmptySlotTile(ImDrawList* dl, const ImRect& bb, float rounding, float alpha)
{
  dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundColor, 0.5f * alpha)), rounding);

  // ImGui has no dashed lines, so the straight edges are dashed and the corners are left solid.
  const u32 color = ImGui::GetColorU32(MulAlpha(UIStyle.BorderColor, alpha));
  const float thickness = LayoutScale(1.0f);
  const float dash = LayoutScale(5.0f);
  const float gap = LayoutScale(4.0f);
  const ImRect r(bb.Min + ImVec2(thickness * 0.5f, thickness * 0.5f),
                 bb.Max - ImVec2(thickness * 0.5f, thickness * 0.5f));

  const auto dashed_line = [&](const ImVec2& from, const ImVec2& to) {
    const ImVec2 delta = to - from;
    const float length = std::sqrt(delta.x * delta.x + delta.y * delta.y);
    const ImVec2 dir = delta / length;
    for (float pos = 0.0f; pos < length; pos += dash + gap)
      dl->AddLine(from + dir * pos, from + dir * std::min(pos + dash, length), color, thickness);
  };
  dashed_line(ImVec2(r.Min.x + rounding, r.Min.y), ImVec2(r.Max.x - rounding, r.Min.y));
  dashed_line(ImVec2(r.Min.x + rounding, r.Max.y), ImVec2(r.Max.x - rounding, r.Max.y));
  dashed_line(ImVec2(r.Min.x, r.Min.y + rounding), ImVec2(r.Min.x, r.Max.y - rounding));
  dashed_line(ImVec2(r.Max.x, r.Min.y + rounding), ImVec2(r.Max.x, r.Max.y - rounding));

  static constexpr float PI = 3.14159265358979f;
  const std::array<std::pair<ImVec2, float>, 4> corners = {{
    {ImVec2(r.Min.x + rounding, r.Min.y + rounding), PI},
    {ImVec2(r.Max.x - rounding, r.Min.y + rounding), PI * 1.5f},
    {ImVec2(r.Max.x - rounding, r.Max.y - rounding), 0.0f},
    {ImVec2(r.Min.x + rounding, r.Max.y - rounding), PI * 0.5f},
  }};
  for (const auto& [center, start] : corners)
  {
    dl->PathArcTo(center, rounding, start, start + PI * 0.5f, 6);
    dl->PathStroke(color, thickness);
  }

  RenderShadowedTextClipped(dl, UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, bb.Min, bb.Max,
                            ImGui::GetColorU32(MulAlpha(UIStyle.MutedTextColor, alpha)), ICON_FA_PLUS, nullptr,
                            ImVec2(0.5f, 0.5f));
}

ImRect FullscreenUI::FitImage(const ImVec2& fit_size, const ImVec2& image_size)
{
  ImRect rect;

  const float image_aspect = image_size.x / image_size.y;
  const float screen_aspect = fit_size.x / fit_size.y;

  if (screen_aspect < image_aspect)
  {
    // Screen is narrower than image - crop horizontally
    float cropAmount = 1.0f - (screen_aspect / image_aspect);
    float offset = cropAmount * 0.5f;
    rect.Min = ImVec2(offset, 0.0f);
    rect.Max = ImVec2(1.0f - offset, 1.0f);
  }
  else
  {
    // Screen is wider than image - crop vertically
    float cropAmount = 1.0f - (image_aspect / screen_aspect);
    float offset = cropAmount * 0.5f;
    rect.Min = ImVec2(0.0f, offset);
    rect.Max = ImVec2(1.0f, 1.0f - offset);
  }

  return rect;
}

void FullscreenUI::UpdateDragScroll()
{
  // Dragging/swiping with the pointer scrolls the window underneath, and cancels any pending button press.
  // This runs before any widgets, so that a press can be cancelled on the same frame the pointer is released.
  ImGuiContext& g = *GImGui;
  const ImGuiIO& io = g.IO;
  const ImGuiID drag_id = ImHashStr("##drag_scroll");
  s_state.drag_scroll_released_window_id = 0;

  // track the pointer from its press, so a flick's speed includes the movement before it started dragging
  if (io.MouseClicked[0])
    s_state.drag_scroll_sample_count = 0;
  if ((io.MouseDown[0] || io.MouseReleased[0]) &&
      (io.MouseClicked[0] || io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f))
  {
    AddDragScrollSample(g.Time, io.MousePos);
  }

  // pressing while flinging catches it, without pressing what's under the pointer
  ImGuiWindow* fling_window = nullptr;
  if (!s_state.drag_scroll_active && s_state.drag_scroll_window_id != 0 && io.MouseClicked[0] && g.HoveredWindow)
  {
    fling_window = ImGui::FindWindowByID(s_state.drag_scroll_window_id);
    if (fling_window && !ImGui::IsWindowChildOf(g.HoveredWindow, fling_window, false))
      fling_window = nullptr;
  }

  if (fling_window)
  {
    ImGui::SetActiveID(drag_id, g.HoveredWindow);
    g.MovingWindow = nullptr;
    s_state.drag_scroll_active = true;
    s_state.drag_scroll_position = fling_window->Scroll.y;
    s_state.drag_scroll_velocity = 0.0f;
  }
  else if (!s_state.drag_scroll_active)
  {
    // NewFrame() has already cleared a press on empty space if the pointer was released this frame
    ImGuiWindow* active_window = (g.ActiveId != 0) ? g.ActiveIdWindow : nullptr;
    ImGuiID active_id = g.ActiveId;
    if (!active_window && io.MouseReleased[0] && g.HoveredWindow && g.ActiveIdPreviousFrame == g.HoveredWindow->MoveId)
    {
      active_window = g.HoveredWindow;
      active_id = g.ActiveIdPreviousFrame;
    }

    // only take over empty space and buttons, not sliders/text inputs/scrollbars
    const float threshold = LayoutScale(DRAG_SCROLL_THRESHOLD);
    if (active_window && (io.MouseDown[0] || io.MouseReleased[0]) &&
        ImLengthSqr(io.MousePos - io.MouseClickedPos[0]) > (threshold * threshold) &&
        (active_id == active_window->MoveId ||
         (g.ActiveIdUsingNavDirMask == 0 && !g.ActiveIdUsingAllKeyboardKeys && !g.ScrollbarHeld)))
    {
      ImGuiWindow* window = active_window;
      while ((window->Flags & ImGuiWindowFlags_ChildWindow) &&
             (window->ScrollMax.y == 0.0f || (window->Flags & ImGuiWindowFlags_NoScrollWithMouse)))
      {
        window = window->ParentWindow;
      }
      if (window->ScrollMax.y == 0.0f ||
          (window->Flags & (ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoMouseInputs)))
      {
        window = nullptr;
      }

      ImGui::SetActiveID(drag_id, active_window);

      // our windows are positioned every frame, so cancel any "move" from clicking on empty space
      g.MovingWindow = nullptr;

      s_state.drag_scroll_active = true;
      s_state.drag_scroll_window_id = window ? window->ID : 0;
      s_state.drag_scroll_position = window ? window->Scroll.y : 0.0f;
      s_state.drag_scroll_velocity = 0.0f;
    }
    else if (io.MouseDown[0] || io.MouseWheel != 0.0f || g.NavMoveDir != ImGuiDir_None || g.NavActivateId != 0)
    {
      // stop inertia on any other input
      s_state.drag_scroll_window_id = 0;
    }
  }
  else if (g.ActiveId != drag_id)
  {
    // something else took over, e.g. a popup opening
    s_state.drag_scroll_active = false;
    s_state.drag_scroll_window_id = 0;
  }

  // stop if the window went away, or something else changed the scroll position, e.g. nav or a page change
  ImGuiWindow* window =
    (s_state.drag_scroll_window_id != 0) ? ImGui::FindWindowByID(s_state.drag_scroll_window_id) : nullptr;
  if (window && (!window->WasActive || (!s_state.drag_scroll_active &&
                                        window->ScrollExpected.y != ImRoundPositive64(s_state.drag_scroll_position))))
  {
    window = nullptr;
    s_state.drag_scroll_window_id = 0;
  }

  if (window)
  {
    if (s_state.drag_scroll_active)
    {
      // a touch jumps from where the last one ended, so the press that catches a fling doesn't scroll
      if (!io.MouseClicked[0])
        s_state.drag_scroll_position -= io.MouseDelta.y;
      if (!io.MouseDown[0])
        s_state.drag_scroll_velocity = GetDragScrollReleaseVelocity().y;
    }
    else
    {
      s_state.drag_scroll_position += s_state.drag_scroll_velocity * io.DeltaTime;
      s_state.drag_scroll_velocity *= std::exp(-DRAG_SCROLL_FRICTION * io.DeltaTime);
    }

    // bypass smooth scrolling, we want to track the pointer exactly
    s_state.drag_scroll_position = ImClamp(s_state.drag_scroll_position, 0.0f, window->ScrollMax.y);
    window->Scroll.y = window->ScrollExpected.y = ImRoundPositive64(s_state.drag_scroll_position);
  }

  if (s_state.drag_scroll_active)
  {
    if (io.MouseDown[0])
    {
      ImGui::KeepAliveID(drag_id);
    }
    else
    {
      s_state.drag_scroll_released_window_id = g.ActiveIdWindow ? g.ActiveIdWindow->ID : 0;
      ImGui::ClearActiveID();
      s_state.drag_scroll_active = false;
    }
  }

  if (window && !s_state.drag_scroll_active &&
      (std::abs(s_state.drag_scroll_velocity) < LayoutScale(DRAG_SCROLL_MIN_VELOCITY) ||
       s_state.drag_scroll_position == 0.0f || s_state.drag_scroll_position == window->ScrollMax.y))
  {
    s_state.drag_scroll_window_id = 0;
  }
}

void FullscreenUI::AddDragScrollSample(double time, const ImVec2& position)
{
  s_state.drag_scroll_samples[s_state.drag_scroll_sample_count % DRAG_SCROLL_MAX_SAMPLES] = {time, position};
  s_state.drag_scroll_sample_count++;
}

ImVec2 FullscreenUI::GetDragScrollReleaseVelocity()
{
  // Like Android's VelocityTracker, this fits a line to the pointer's recent positions, which evens out frames that
  // received more or fewer pointer updates than others. A pointer that stopped before it was released doesn't fling.
  const u32 count = std::min(s_state.drag_scroll_sample_count, DRAG_SCROLL_MAX_SAMPLES);
  if (count < 2)
    return ImVec2();

  const ImGuiContext& g = *GImGui;
  const WidgetsState::DragScrollSample& newest =
    s_state.drag_scroll_samples[(s_state.drag_scroll_sample_count - 1) % DRAG_SCROLL_MAX_SAMPLES];
  if ((g.Time - newest.time) > (DRAG_SCROLL_STOP_TIME + g.IO.DeltaTime))
    return ImVec2();

  // relative to the newest sample, to keep precision
  float n = 0.0f, sum_t = 0.0f, sum_tt = 0.0f;
  ImVec2 sum_p, sum_tp;
  for (u32 i = 0; i < count; i++)
  {
    const WidgetsState::DragScrollSample& sample =
      s_state.drag_scroll_samples[(s_state.drag_scroll_sample_count - 1 - i) % DRAG_SCROLL_MAX_SAMPLES];
    const float t = static_cast<float>(sample.time - newest.time);
    if (t < -DRAG_SCROLL_VELOCITY_HORIZON)
      break;

    const ImVec2 p = sample.position - newest.position;
    n += 1.0f;
    sum_t += t;
    sum_p += p;
    sum_tt += t * t;
    sum_tp += t * p;
  }

  const float denominator = n * sum_tt - sum_t * sum_t;
  if (denominator <= 0.0f)
    return ImVec2();

  // the content moves the opposite way to the pointer
  const ImVec2 velocity = -(sum_tp * n - sum_p * sum_t) / denominator;
  const float max_velocity = LayoutScale(DRAG_SCROLL_MAX_VELOCITY);
  return ImClamp(velocity, ImVec2(-max_velocity, -max_velocity), ImVec2(max_velocity, max_velocity));
}

bool FullscreenUI::GetWindowDrag(ImVec2* fling_distance)
{
  const ImGuiContext& g = *GImGui;
  const ImGuiWindow* const window = g.CurrentWindow;
  *fling_distance = ImVec2();
  if (s_state.drag_scroll_active)
    return (g.ActiveIdWindow == window);
  if (s_state.drag_scroll_released_window_id != window->ID)
    return false;

  // exponential decay from the release velocity travels velocity / friction in total
  *fling_distance = GetDragScrollReleaseVelocity() / DRAG_SCROLL_FRICTION;
  return true;
}

void FullscreenUI::BeginLayout()
{
  UpdateOnScreenKeyboardInput();
  UpdateDragScroll();

  // we evict from the texture cache at the start of the frame, in case we go over mid-frame,
  // we need to keep all those textures alive until the end of the frame
  s_state.texture_cache.ManualEvict();
  s_state.fullscreen_footer_background = FooterBackground::Blurred;
  PushResetLayout();
}

void FullscreenUI::EndLayout()
{
  // Dialogs above the bottom are drawn from within their parent's EndRender().
  DrawDialogStack(0);

  // Remove closed dialogs. Done after drawing, so dialogs are not destroyed while their callbacks run.
  std::erase_if(s_state.dialog_stack, [](const std::unique_ptr<PopupDialog>& dialog) { return !dialog->IsOpen(); });

  if (s_state.on_screen_keyboard.open)
    FinishOnScreenKeyboard();

#if 0
  if (HasActiveWindow())
  {
    s_state.fullscreen_footer_text.prepend_format("FPS: {:.2f} ({:.3f} ms)", GImGui->IO.Framerate,
                                                  1000.0f / GImGui->IO.Framerate);
  }
#endif

  DrawFullscreenFooter();

  PopResetLayout();

  s_state.fullscreen_footer_text.clear();

  s_state.split_window_focus_change = SplitWindowFocusChange::None;

  s_state.rendered_menu_item_border = false;
  s_state.had_hovered_menu_item = std::exchange(s_state.has_hovered_menu_item, false);

  if (!s_state.had_sound_effect)
  {
    if (GImGui->NavActivateId != 0)
      EnqueueSoundEffect(SFX_NAV_ACTIVATE);
    else if (GImGui->NavJustMovedToId != 0)
      EnqueueSoundEffect(SFX_NAV_MOVE);
  }

  // Avoid playing the move sound on focus reset, since it'll also be an active previously.
  s_state.had_sound_effect = s_state.had_focus_reset;
  s_state.had_focus_reset = false;
}

void FullscreenUI::EnqueueSoundEffect(std::string_view sound_effect)
{
  if (s_state.had_sound_effect || !UIStyle.SoundEffects)
    return;

  SoundEffectManager::EnqueueSoundEffect(sound_effect);
  s_state.had_sound_effect = true;
}

float FullscreenUI::GetScreenBottomMargin()
{
  return std::max(ImGuiManager::GetScreenMargin(),
                  LayoutScale(20.0f + (s_state.last_fullscreen_footer_text.empty() ? 0.0f : LAYOUT_FOOTER_HEIGHT)));
}

FullscreenUI::FixedPopupDialog::FixedPopupDialog() = default;

FullscreenUI::FixedPopupDialog::~FixedPopupDialog() = default;

void FullscreenUI::FixedPopupDialog::Open(std::string title)
{
  SetTitleAndOpen(std::move(title));
}

bool FullscreenUI::FixedPopupDialog::Begin(float scaled_window_padding /* = LayoutScale(20.0f) */,
                                           float scaled_window_rounding /* = LayoutScale(20.0f) */,
                                           const ImVec2& scaled_window_size /* = ImVec2(0.0f, 0.0f) */)
{
  return BeginRender(scaled_window_padding, scaled_window_rounding, scaled_window_size);
}

void FullscreenUI::FixedPopupDialog::End()
{
  EndRender();
}

bool FullscreenUI::IsFixedPopupDialogOpen(std::string_view name)
{
  return (s_state.fixed_popup_dialog.GetTitle() == name);
}

void FullscreenUI::OpenFixedPopupDialog(std::string_view name)
{
  // TODO: suffix?
  s_state.fixed_popup_dialog.Open(std::string(name));
}

void FullscreenUI::CloseFixedPopupDialog()
{
  s_state.fixed_popup_dialog.StartClose();
}

bool FullscreenUI::BeginFixedPopupDialog(float scaled_window_padding /* = LayoutScale(20.0f) */,
                                         float scaled_window_rounding /* = LayoutScale(20.0f) */,
                                         const ImVec2& scaled_window_size /* = ImVec2() */,
                                         const ImVec2& min_window_size /* = ImVec2() */)
{
  if (min_window_size.x > 0.0f || min_window_size.y > 0.0f)
    ImGui::SetNextWindowSizeConstraints(min_window_size, ImVec2(FLT_MAX, FLT_MAX));

  if (!s_state.fixed_popup_dialog.Begin(scaled_window_padding, scaled_window_rounding, scaled_window_size))
  {
    s_state.fixed_popup_dialog.ClearState();
    return false;
  }

  return true;
}

void FullscreenUI::EndFixedPopupDialog()
{
  s_state.fixed_popup_dialog.End();
}

FullscreenUI::CustomDialog::CustomDialog() = default;

FullscreenUI::CustomDialog::~CustomDialog()
{
  if (m_close_callback)
    m_close_callback();
}

void FullscreenUI::CustomDialog::Open(std::string title, float window_padding, float window_rounding,
                                      const ImVec2& window_size, const ImVec2& min_window_size,
                                      CustomDialogDrawCallback draw_callback, CustomDialogCloseCallback close_callback)
{
  SetTitleAndOpen(std::move(title));
  m_draw_callback = std::move(draw_callback);
  m_close_callback = std::move(close_callback);
  m_window_size = window_size;
  m_min_window_size = min_window_size;
  m_window_padding = window_padding;
  m_window_rounding = window_rounding;
}

void FullscreenUI::CustomDialog::Draw()
{
  if (!IsOpen())
    return;

  if (m_min_window_size.x > 0.0f || m_min_window_size.y > 0.0f)
  {
    ImGui::SetNextWindowSizeConstraints(LayoutScale(m_min_window_size.x, m_min_window_size.y),
                                        ImVec2(FLT_MAX, FLT_MAX));
  }

  if (!BeginRender(LayoutScale(m_window_padding), LayoutScale(m_window_rounding),
                   LayoutScale(m_window_size.x, m_window_size.y)))
  {
    ClearState();
    return;
  }

  m_draw_callback();

  EndRender();
}

void FullscreenUI::OpenCustomDialog(std::string title, float window_padding, float window_rounding,
                                    const ImVec2& window_size, const ImVec2& min_window_size,
                                    CustomDialogDrawCallback draw_callback,
                                    CustomDialogCloseCallback close_callback /* = {} */)
{
  PushDialog<CustomDialog>()->Open(std::move(title), window_padding, window_rounding, window_size, min_window_size,
                                   std::move(draw_callback), std::move(close_callback));
}

void FullscreenUI::CloseCurrentDialog()
{
  if (s_state.drawing_dialog_index != NO_DRAWING_DIALOG)
    s_state.dialog_stack[s_state.drawing_dialog_index]->StartClose();
}

void FullscreenUI::CloseCurrentDialogImmediately()
{
  if (s_state.drawing_dialog_index != NO_DRAWING_DIALOG)
    s_state.dialog_stack[s_state.drawing_dialog_index]->CloseImmediately();
}

u32 FullscreenUI::GetCurrentDialogSerial()
{
  return (s_state.drawing_dialog_index != NO_DRAWING_DIALOG) ?
           s_state.dialog_stack[s_state.drawing_dialog_index]->GetSerial() :
           0;
}

void FullscreenUI::CloseDialog(u32 serial)
{
  if (PopupDialog* const dialog = FindDialog(serial))
    dialog->StartClose();
}

void FullscreenUI::RenderOverlays()
{
  std::unique_lock lock(s_state.shared_state_mutex);
  if (!AreAnyNotificationsActive())
    return;

  DrawLoadingScreen();

  float bottom_center_y = ImGui::GetIO().DisplaySize.y - GetScreenBottomMargin();
  DrawBackgroundProgressDialogs(bottom_center_y);
  DrawToast(bottom_center_y);

  // cleared?
  if (!AreAnyNotificationsActive())
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::NotificationsActive, false);
}

void FullscreenUI::PushResetLayout()
{
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, LayoutScale(8.0f, 8.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, LayoutScale(4.0f, 3.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(LAYOUT_ITEM_X_SPACING, LAYOUT_ITEM_Y_SPACING));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, LayoutScale(4.0f, 4.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, LayoutScale(4.0f, 2.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, LayoutScale(21.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, LayoutScale(14.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, LayoutScale(10.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, LayoutScale(10.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, LayoutScale(4.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollSmooth, UIStyle.SmoothScrolling ? SMOOTH_SCROLLING_SPEED : 1.0f);
  ImGui::PushStyleVar(
    ImGuiStyleVar_ScrollStepSize,
    ImVec2(LayoutScale(LAYOUT_LARGE_FONT_SIZE), MenuButtonBounds::GetSingleLineHeight(LAYOUT_MENU_BUTTON_Y_PADDING)));
  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.BackgroundTextColor);
  ImGui::PushStyleColor(ImGuiCol_TextDisabled, UIStyle.DisabledColor);
  ImGui::PushStyleColor(ImGuiCol_Button, UIStyle.IsDarkTheme ? UIStyle.SecondaryColor : UIStyle.PopupBackgroundColor);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, DarkerColor(UIStyle.BackgroundHighlight, 1.2f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UIStyle.BackgroundHighlight);
  ImGui::PushStyleColor(ImGuiCol_Border, UIStyle.MenuFocusBorderColor);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, UIStyle.BackgroundColor);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, UIStyle.PrimaryColor);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, UIStyle.PrimaryLightColor);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, UIStyle.PrimaryDarkColor);
  ImGui::PushStyleColor(ImGuiCol_PopupBg, UIStyle.PopupBackgroundColor);
  ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.5f));
}

void FullscreenUI::PopResetLayout()
{
  ImGui::PopStyleColor(12);
  ImGui::PopStyleVar(14);
}

void FullscreenUI::QueueResetFocus(FocusResetType type)
{
  s_state.focus_reset_queued = type;
  s_state.close_button_state =
    (s_state.close_button_state != CloseButtonState::Cancelled) ? CloseButtonState::None : CloseButtonState::Cancelled;

  GImGui->NavMoveSubmitted = false;
  GImGui->NavMoveDir = ImGuiDir_None;
  GImGui->NavMoveFlags = ImGuiNavMoveFlags_None;
  GImGui->NavMoveScrollFlags = ImGuiScrollFlags_None;
  GImGui->NavMoveClipDir = GImGui->NavMoveDir;
  GImGui->NavScoringNoClipRect = ImRect(+FLT_MAX, +FLT_MAX, -FLT_MAX, -FLT_MAX);
}

void FullscreenUI::CancelResetFocus()
{
  s_state.focus_reset_queued = FocusResetType::None;
}

bool FullscreenUI::ResetFocusHere()
{
  if (s_state.focus_reset_queued == FocusResetType::None)
    return false;

  // don't take focus from dialogs
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (ImGui::FindBlockingModal(window))
    return false;

  // Set the flag that we drew an active/hovered item active for a frame, because otherwise there's one frame where
  // there'll be no frame drawn, which will cancel the animation. Also set the appearing flag, so that the default
  // focus set does actually go through.
  if (GImGui->NavCursorVisible && GImGui->NavHighlightItemUnderNav)
  {
    window->Appearing = true;
    s_state.has_hovered_menu_item = s_state.had_hovered_menu_item;
  }

  ImGui::SetWindowFocus();

  // If this is a popup closing, we don't want to reset the current nav item, since we were presumably opened by one.
  if (s_state.focus_reset_queued != FocusResetType::PopupClosed &&
      s_state.focus_reset_queued != FocusResetType::SplitWindowChanged)
  {
    ImGui::NavInitWindow(window, true);
  }
  else
  {
    ImGui::SetNavWindow(window);
  }

  // prevent any sound from playing on the nav change
  s_state.had_focus_reset = true;

  s_state.focus_reset_queued = FocusResetType::None;
  ResetMenuButtonFrame();
  return true;
}

bool FullscreenUI::IsFocusResetQueued()
{
  return (s_state.focus_reset_queued != FocusResetType::None);
}

bool FullscreenUI::IsFocusResetFromWindowChange()
{
  return (s_state.focus_reset_queued == FocusResetType::ViewChanged ||
          s_state.focus_reset_queued == FocusResetType::Other);
}

FullscreenUI::FocusResetType FullscreenUI::GetQueuedFocusResetType()
{
  return s_state.focus_reset_queued;
}

void FullscreenUI::ForceKeyNavEnabled()
{
  ImGuiContext& g = *ImGui::GetCurrentContext();
  g.ActiveIdSource = (g.ActiveIdSource == ImGuiInputSource_Mouse || g.ActiveIdSource == ImGuiInputSource_None) ?
                       ImGuiInputSource_Keyboard :
                       g.ActiveIdSource;
  g.NavInputSource = (g.NavInputSource == ImGuiInputSource_Mouse || g.NavInputSource == ImGuiInputSource_None) ?
                       ImGuiInputSource_Keyboard :
                       g.NavInputSource;
  g.NavCursorVisible = true;
  g.NavHighlightItemUnderNav = true;
}

bool FullscreenUI::WantsToCloseMenu()
{
  ImGuiContext& g = *GImGui;

  // Wait for the Close button to be pressed, THEN released
  if (s_state.close_button_state == CloseButtonState::None)
  {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
      s_state.close_button_state = CloseButtonState::KeyboardPressed;
    else if (ImGui::IsKeyPressed(ImGuiKey_MouseRight, false))
      s_state.close_button_state = CloseButtonState::MousePressed;
    else if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadCancel, false))
      s_state.close_button_state = CloseButtonState::GamepadPressed;
  }
  else if ((s_state.close_button_state == CloseButtonState::KeyboardPressed && ImGui::IsKeyReleased(ImGuiKey_Escape)) ||
           (s_state.close_button_state == CloseButtonState::GamepadPressed &&
            ImGui::IsKeyReleased(ImGuiKey_NavGamepadCancel)))
  {
    EnqueueSoundEffect(SFX_NAV_BACK);
    s_state.close_button_state = CloseButtonState::AnyReleased;
  }
  else if ((s_state.close_button_state == CloseButtonState::MousePressed && ImGui::IsKeyReleased(ImGuiKey_MouseRight)))
  {
    s_state.close_button_state = CloseButtonState::AnyReleased;
  }
  return (s_state.close_button_state == CloseButtonState::AnyReleased);
}

void FullscreenUI::ResetCloseMenuIfNeeded()
{
  // If s_close_button_state reached the "Released" state, reset it after the tick
  s_state.close_button_state =
    (s_state.close_button_state >= CloseButtonState::AnyReleased) ? CloseButtonState::None : s_state.close_button_state;
}

void FullscreenUI::CancelPendingMenuClose()
{
  s_state.close_button_state = CloseButtonState::Cancelled;
}

void FullscreenUI::PushPrimaryColor()
{
  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.PrimaryTextColor);
  ImGui::PushStyleColor(ImGuiCol_TextDisabled, DarkerColor(UIStyle.PrimaryTextColor, 0.6f));
  ImGui::PushStyleColor(ImGuiCol_Button, UIStyle.PrimaryDarkColor);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, DarkerColor(UIStyle.PrimaryLightColor, 1.2f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UIStyle.PrimaryLightColor);
  ImGui::PushStyleColor(ImGuiCol_Border, DarkerColor(UIStyle.PrimaryLightColor, 2.0f));
}

void FullscreenUI::PopPrimaryColor()
{
  ImGui::PopStyleColor(6);
}

void FullscreenUI::DrawRoundedGradientRect(ImDrawList* const dl, const ImVec2& pos_min, const ImVec2& pos_max,
                                           ImU32 col_left, ImU32 col_right, float rounding)
{
  dl->AddRectFilled(pos_min, ImVec2(pos_min.x + rounding, pos_max.y), col_left, rounding, ImDrawFlags_RoundLeft);
  dl->AddRectFilledMultiColor(ImVec2(pos_min.x + rounding, pos_min.y), ImVec2(pos_max.x - rounding, pos_max.y),
                              col_left, col_right, col_right, col_left);
  dl->AddRectFilled(ImVec2(pos_max.x - rounding, pos_min.y), pos_max, col_right, rounding, ImDrawFlags_RoundRight);
}

void FullscreenUI::DrawSpinner(ImDrawList* const dl, const ImVec2& pos, ImU32 color, float size, float thickness)
{
  // based off https://github.com/ocornut/imgui/issues/1901
  static constexpr u32 num_segments = 30;
  const float radius = ImFloor(size * 0.5f);
  const ImVec2 center = ImVec2(pos.x + radius, pos.y + radius);
  const float start = std::abs(ImSin(static_cast<float>(GImGui->Time * 1.8f)) * static_cast<float>(num_segments - 5));
  const float a_min = IM_PI * 2.0f * start / static_cast<float>(num_segments);
  const float a_max = IM_PI * 2.0f * (static_cast<float>(num_segments - 3) / static_cast<float>(num_segments));
  for (u32 i = 0; i < num_segments; i++)
  {
    const float a = a_min + ((float)i / (float)num_segments) * (a_max - a_min);
    dl->PathLineTo(ImVec2(center.x + ImCos(static_cast<float>(a + GImGui->Time * 8.0f)) * radius,
                          center.y + ImSin(static_cast<float>(a + GImGui->Time * 8.0f)) * radius));
  }
  dl->PathStroke(color, thickness, 0);
}

bool FullscreenUI::BeginFullscreenColumns(const char* title, float pos_y, bool expand_to_screen_width, bool footer)
{
  ImGui::SetNextWindowPos(ImVec2(expand_to_screen_width ? 0.0f : UIStyle.LayoutPaddingLeft, pos_y));
  ImGui::SetNextWindowSize(
    ImVec2(expand_to_screen_width ? ImGui::GetIO().DisplaySize.x : LayoutScale(LAYOUT_SCREEN_WIDTH),
           ImGui::GetIO().DisplaySize.y - pos_y - (footer ? LayoutScale(LAYOUT_FOOTER_HEIGHT) : 0.0f)));

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

  bool clipped;
  if (title)
  {
    ImGui::PushFont(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight);
    clipped = ImGui::Begin(title, nullptr,
                           ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground);
    ImGui::PopFont();
  }
  else
  {
    clipped = ImGui::Begin("fullscreen_ui_columns_parent", nullptr,
                           ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoBackground);
  }

  return clipped;
}

void FullscreenUI::EndFullscreenColumns()
{
  ImGui::End();
  ImGui::PopStyleVar(3);
}

bool FullscreenUI::BeginFullscreenColumnWindow(float start, float end, const char* name, const ImVec4& background,
                                               const ImVec2& padding, ImGuiWindowFlags flags)
{
  start = LayoutScale(start);
  end = LayoutScale(end);

  if (start < 0.0f)
    start = ImGui::GetIO().DisplaySize.x + start;
  if (end <= 0.0f)
    end = ImGui::GetIO().DisplaySize.x + end;

  const ImVec2 pos(start, 0.0f);
  const ImVec2 size(end - start, ImGui::GetCurrentWindow()->Size.y);

  ImGui::PushStyleColor(ImGuiCol_ChildBg, background);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, LayoutScale(padding));

  ImGui::SetCursorPos(pos);

  return ImGui::BeginChild(name, size,
                           ((padding.x != 0.0f || padding.y != 0.0f) ? ImGuiChildFlags_AlwaysUseWindowPadding : 0) |
                             ImGuiChildFlags_NavFlattened | ImGuiChildFlags_NoNavCancel,
                           flags);
}

void FullscreenUI::EndFullscreenColumnWindow()
{
  ImGui::EndChild();
  ImGui::PopStyleVar();
  ImGui::PopStyleColor();
}

bool FullscreenUI::BeginFullscreenWindow(float left, float top, float width, float height, const char* name,
                                         const ImVec4& background /* = HEX_TO_IMVEC4(0x212121, 0xFF) */,
                                         float rounding /*= 0.0f*/, const ImVec2& padding /*= 0.0f*/,
                                         ImGuiWindowFlags flags /*= 0*/)
{
  if (left < 0.0f)
    left = (LAYOUT_SCREEN_WIDTH - width) * -left;
  if (top < 0.0f)
    top = (LAYOUT_SCREEN_HEIGHT - height) * -top;

  const ImVec2 pos(ImVec2(LayoutScale(left) + UIStyle.LayoutPaddingLeft, LayoutScale(top) + UIStyle.LayoutPaddingTop));
  const ImVec2 size(LayoutScale(ImVec2(width, height)));
  return BeginFullscreenWindow(pos, size, name, background, rounding, padding, flags);
}

bool FullscreenUI::BeginFullscreenWindow(const ImVec2& position, const ImVec2& size, const char* name,
                                         const ImVec4& background /* = HEX_TO_IMVEC4(0x212121, 0xFF) */,
                                         float rounding /*= 0.0f*/, const ImVec2& padding /*= 0.0f*/,
                                         ImGuiWindowFlags flags /*= 0*/, bool blur /*= false*/)
{
  ImGui::SetNextWindowPos(position);
  ImGui::SetNextWindowSize(size);

  ImGui::PushStyleColor(ImGuiCol_WindowBg, background);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, LayoutScale(padding));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

  const bool actually_blur = (blur && UIStyle.BlurMenuBackground && CanBlurBackground());
  const bool has_background = (background.w != 0.0f);
  const bool res = ImGui::Begin(name, nullptr,
                                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                                  ImGuiWindowFlags_NoBringToFrontOnFocus |
                                  ((!has_background || actually_blur) ? ImGuiWindowFlags_NoBackground : 0) | flags);

  if (res && actually_blur && has_background)
  {
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    const ImVec2 bg_min = position;
    const ImVec2 bg_max = position + size;
    if (BeginBlurBackground(dl, bg_min, bg_max))
    {
      dl->AddRectFilled(bg_min, bg_max,
                        ImGui::GetColorU32(ImVec4(background.x * background.w, background.y * background.w,
                                                  background.z * background.w, 1.0f)));
      EndBlurBackground(dl);
    }
    else if (has_background)
    {
      dl->AddRectFilled(bg_min, bg_max, ImGui::GetColorU32(background));
    }
  }

  return res;
}

void FullscreenUI::EndFullscreenWindow(bool allow_wrap_x, bool allow_wrap_y)
{
  if (allow_wrap_x || allow_wrap_y)
    SetWindowNavWrapping(allow_wrap_x, allow_wrap_y);

  ImGui::End();
  ImGui::PopStyleVar(3);
  ImGui::PopStyleColor();
}

void FullscreenUI::SetWindowNavWrapping(bool allow_wrap_x /*= false*/, bool allow_wrap_y /*= true*/)
{
  DebugAssert(allow_wrap_x || allow_wrap_y);
  if (ImGuiWindow* const win = ImGui::GetCurrentWindowRead(); GImGui->NavWindow == win)
  {
    ImGui::NavMoveRequestTryWrapping(win, (allow_wrap_x ? ImGuiNavMoveFlags_LoopX : 0) |
                                            (allow_wrap_y ? ImGuiNavMoveFlags_LoopY : 0));
  }
}

bool FullscreenUI::BeginBlurWindow(const char* name, bool* p_open /* = nullptr */, ImGuiWindowFlags flags /* = 0 */,
                                   bool blur /* = true */)
{
  const ImVec4& background = GImGui->Style.Colors[ImGuiCol_WindowBg];
  const bool actually_blur = (blur && UIStyle.BlurMenuBackground && CanBlurBackground());
  const bool has_background = (background.w != 0.0f);
  const bool res = ImGui::Begin(name, p_open,
                                ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                                  ImGuiWindowFlags_NoBringToFrontOnFocus |
                                  ((!has_background || actually_blur) ? ImGuiWindowFlags_NoBackground : 0) | flags);

  if (res && actually_blur && has_background)
  {
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    ImGuiWindow* const win = ImGui::GetCurrentWindow();
    const ImVec2& bg_min = win->Pos;
    const ImVec2& bg_max = win->Pos + win->Size;
    if (BeginBlurBackground(dl, bg_min, bg_max))
    {
      if (has_background)
      {
        dl->AddRectFilled(bg_min, bg_max,
                          ImGui::GetColorU32(ImVec4(background.x * background.w, background.y * background.w,
                                                    background.z * background.w, 1.0f)),
                          win->WindowRounding);
      }
      EndBlurBackground(dl);
    }
    else if (has_background)
    {
      dl->AddRectFilled(bg_min, bg_max, ImGui::GetColorU32(background), win->WindowRounding);
    }
  }

  return res;
}

bool FullscreenUI::IsGamepadInputSource()
{
  return (ImGui::GetCurrentContext()->NavInputSource == ImGuiInputSource_Gamepad);
}

std::string_view FullscreenUI::GetControllerIconMapping(std::string_view icon)
{
  const auto iter =
    std::lower_bound(s_state.fullscreen_footer_icon_mapping.begin(), s_state.fullscreen_footer_icon_mapping.end(), icon,
                     [](const auto& it, const auto& value) { return (it.first < value); });
  if (iter != s_state.fullscreen_footer_icon_mapping.end() && iter->first == icon)
    icon = iter->second;
  return icon;
}

std::string_view FullscreenUI::GetInputHint(std::string_view gamepad_icon, std::string_view keyboard_icon)
{
  return IsGamepadInputSource() ? GetControllerIconMapping(gamepad_icon) : keyboard_icon;
}

float FullscreenUI::MeasureInputHint(std::string_view hint)
{
  return MeasureText(UIStyle.MutedText, hint).x;
}

float FullscreenUI::DrawInputHint(ImDrawList* dl, const ImVec2& pos, float height, std::string_view hint)
{
  const TextStyle& style = UIStyle.MutedText;
  return RenderText(dl, ImVec2(pos.x, pos.y + ImFloor((height - style.font_size) * 0.5f)), style, hint);
}

void FullscreenUI::AppendFooterTextItems(SmallStringBase& dest,
                                         std::span<const std::pair<const char*, std::string_view>> items)
{
  // Tabs are expanded to a fixed width when drawing, so the spacing doesn't depend on the font.
  bool first = true;
  for (const auto& [icon, text] : items)
  {
    if (!icon || text.empty())
      continue;

    if (!std::exchange(first, false))
      dest.append("\t\t\t");

    dest.append(GetControllerIconMapping(icon));
    dest.append('\t');
    dest.append(text);
  }
}

void FullscreenUI::SetFullscreenFooterText(std::span<const std::pair<const char*, std::string_view>> items)
{
  SetFullscreenFooterText({}, items);
}

void FullscreenUI::SetFullscreenFooterText(std::span<const std::pair<const char*, std::string_view>> left_items,
                                           std::span<const std::pair<const char*, std::string_view>> right_items)
{
  // Left and right sides are separated by a carriage return.
  s_state.fullscreen_footer_text.clear();
  AppendFooterTextItems(s_state.fullscreen_footer_text, left_items);
  s_state.fullscreen_footer_text.append('\r');
  AppendFooterTextItems(s_state.fullscreen_footer_text, right_items);
  if (s_state.fullscreen_footer_text.length() == 1)
    s_state.fullscreen_footer_text.clear();
}

void FullscreenUI::SetStandardSelectionFooterText(bool back_instead_of_cancel)
{
  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_XBOX_DPAD_UP_DOWN, FSUI_VSTR("Change Selection")),
                 std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                 std::make_pair(ICON_PF_BUTTON_B, back_instead_of_cancel ? FSUI_VSTR("Back") : FSUI_VSTR("Cancel"))});
  }
  else
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_ARROW_UP ICON_PF_ARROW_DOWN, FSUI_VSTR("Change Selection")),
                 std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")),
                 std::make_pair(ICON_PF_ESC, back_instead_of_cancel ? FSUI_VSTR("Back") : FSUI_VSTR("Cancel"))});
  }
}

void FullscreenUI::SetFullscreenFooterBackground(FooterBackground background)
{
  s_state.fullscreen_footer_background = background;
}

void FullscreenUI::DrawFullscreenFooter()
{
  const ImGuiIO& io = ImGui::GetIO();
  if (s_state.fullscreen_footer_text.empty())
  {
    s_state.last_fullscreen_footer_text.clear();
    return;
  }

  static constexpr float TRANSITION_TIME = 0.15f;
  static constexpr float TAB_WIDTH = 8.0f;

  const ImVec2 padding = LayoutScale(LAYOUT_FOOTER_X_PADDING, LAYOUT_FOOTER_Y_PADDING);
  const float height = LayoutScale(LAYOUT_FOOTER_HEIGHT);
  const float tab_width = LayoutScale(TAB_WIDTH);
  const ImVec2 shadow_offset = LayoutScale(LAYOUT_SHADOW_OFFSET, LAYOUT_SHADOW_OFFSET);
  const FooterBackground background = s_state.fullscreen_footer_background;
  const u32 text_color =
    ImGui::GetColorU32((background == FooterBackground::None) ? UIStyle.BackgroundTextColor : UIStyle.PrimaryTextColor);

  ImDrawList* const dl = ImGui::GetForegroundDrawList();
  const ImVec2 bb_min = ImVec2(0.0f, io.DisplaySize.y - height);
  const ImVec2& bb_max = io.DisplaySize;
  if (background == FooterBackground::Blurred && UIStyle.BlurMenuBackground && BeginBlurBackground(dl, bb_min, bb_max))
  {
    dl->AddRectFilled(bb_min, bb_max, ImGui::GetColorU32(ModAlpha(UIStyle.PrimaryColor, 1.0f)), 0.0f);
    EndBlurBackground(dl);
  }
  else if (background != FooterBackground::None)
  {
    dl->AddRectFilled(bb_min, bb_max, ImGui::GetColorU32(ModAlpha(UIStyle.PrimaryColor, GetBackgroundAlpha())), 0.0f);
  }

  ImFont* const font = UIStyle.Font;
  const float font_size = UIStyle.MediumFontSize;
  const float font_weight = UIStyle.BoldFontWeight;
  const float text_y = io.DisplaySize.y - font_size - padding.y;

  const auto measure_text = [&font, &font_size, &font_weight, &tab_width](std::string_view text) {
    float width = 0.0f;
    for (std::string_view::size_type pos = 0; pos < text.length();)
    {
      if (text[pos] == '\t' || text[pos] == '\r')
      {
        width += (text[pos] == '\t') ? tab_width : 0.0f;
        pos++;
        continue;
      }

      const std::string_view::size_type epos = std::min(text.find_first_of("\t\r", pos), text.length());
      width += font->CalcTextSizeA(font_size, font_weight, FLT_MAX, 0.0f, text.data() + pos, text.data() + epos).x;
      pos = epos;
    }
    return width;
  };

  const auto draw_text = [&font, &font_size, &font_weight, &tab_width, &padding, &text_color, &measure_text, &text_y,
                          &shadow_offset, &dl, &io](std::string_view text, float opacity) {
    const u32 color = ModAlpha(text_color, opacity);
    const u32 shadow_color = MulAlpha(UIStyle.ShadowColor, opacity);
    float x = padding.x;
    for (std::string_view::size_type pos = 0; pos < text.length();)
    {
      if (text[pos] == '\t')
      {
        x += tab_width;
        pos++;
        continue;
      }
      else if (text[pos] == '\r')
      {
        // Switch to the right side, aligning the remaining text to the edge of the screen.
        pos++;
        x = io.DisplaySize.x - padding.x - measure_text(text.substr(pos));
        continue;
      }

      const std::string_view::size_type epos = std::min(text.find_first_of("\t\r", pos), text.length());
      const char* const start_ptr = text.data() + pos;
      const char* const end_ptr = text.data() + epos;
      if ((shadow_color >> IM_COL32_A_SHIFT) > 0)
        dl->AddText(font, font_size, font_weight, ImVec2(x, text_y) + shadow_offset, shadow_color, start_ptr, end_ptr);
      dl->AddText(font, font_size, font_weight, ImVec2(x, text_y), color, start_ptr, end_ptr);
      x += font->CalcTextSizeA(font_size, font_weight, FLT_MAX, 0.0f, start_ptr, end_ptr).x;
      pos = epos;
    }
  };

  float prev_opacity = 0.0f;
  if (!s_state.last_fullscreen_footer_text.empty() &&
      s_state.fullscreen_footer_text != s_state.last_fullscreen_footer_text)
  {
    if (s_state.fullscreen_text_change_time == 0.0f)
      s_state.fullscreen_text_change_time = TRANSITION_TIME;
    else
      s_state.fullscreen_text_change_time = std::max(s_state.fullscreen_text_change_time - io.DeltaTime, 0.0f);

    if (s_state.fullscreen_text_change_time == 0.0f)
      s_state.last_fullscreen_footer_text = s_state.fullscreen_footer_text;

    prev_opacity = s_state.fullscreen_text_change_time * (1.0f / TRANSITION_TIME);
    if (prev_opacity > 0.0f)
      draw_text(s_state.last_fullscreen_footer_text, prev_opacity);
  }
  else if (s_state.last_fullscreen_footer_text.empty())
  {
    s_state.last_fullscreen_footer_text = s_state.fullscreen_footer_text;
  }

  if (prev_opacity < 1.0f)
    draw_text(s_state.fullscreen_footer_text, 1.0f - prev_opacity);
}

void FullscreenUI::BeginMenuButtons(u32 num_items /* = 0 */, float y_align /* = 0.0f */,
                                    float x_padding /* = LAYOUT_MENU_BUTTON_X_PADDING */,
                                    float y_padding /* = LAYOUT_MENU_BUTTON_Y_PADDING */, float x_spacing /* = 0.0f */,
                                    float y_spacing /* = LAYOUT_MENU_BUTTON_SPACING */)
{
  if (ImGui::IsWindowFocused())
  {
    // If we're scrolling up and down, it's possible that the first menu item won't be enabled.
    // If so, track when the scroll happens, and if we moved to a new ID. If not, scroll the parent window.
    if (GImGui->NavMoveDir != ImGuiDir_None)
    {
      s_state.has_pending_nav_move = static_cast<s8>(GImGui->NavMoveDir);
    }
    else if (s_state.has_pending_nav_move != ImGuiDir_None)
    {
      if (GImGui->NavJustMovedToId == 0)
      {
        if (s_state.has_pending_nav_move == ImGuiDir_Up)
        {
          ImGui::SetScrollY(std::max(ImGui::GetScrollY() - MenuButtonBounds::GetSingleLineHeight(y_padding), 0.0f));
        }
        else if (s_state.has_pending_nav_move == ImGuiDir_Down)
        {
          ImGui::SetScrollY(
            std::min(ImGui::GetScrollY() + MenuButtonBounds::GetSingleLineHeight(y_padding), ImGui::GetScrollMaxY()));
        }
      }

      s_state.has_pending_nav_move = ImGuiDir_None;
    }
  }

  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, LayoutScale(x_padding, y_padding));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,
                      LayoutScale(UIStyle.MenuBorders ? LAYOUT_FRAME_BORDER_SIZE : 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(x_spacing, y_spacing));

  if (y_align != 0.0f)
  {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float real_item_height = MenuButtonBounds::GetSingleLineHeight(y_padding) + style.ItemSpacing.y;
    const float total_size = (static_cast<float>(num_items) * real_item_height - style.ItemSpacing.y);
    const float window_height = ImGui::GetWindowHeight() - (style.WindowPadding.y * 2.0f);
    if (window_height > total_size)
      ImGui::SetCursorPosY((window_height - total_size) * y_align);
  }

  BeginMenuButtonDrawSplit();
}

void FullscreenUI::EndMenuButtons()
{
  PostDrawMenuButtonFrame();
  EndMenuButtonDrawSplit();

  ImGui::PopStyleVar(4);
}

void FullscreenUI::BeginScrollFade()
{
  s_state.scroll_fade_vtx_start = static_cast<u32>(ImGui::GetWindowDrawList()->VtxBuffer.Size);
}

void FullscreenUI::EndScrollFade()
{
  const ImGuiWindow* const window = ImGui::GetCurrentWindowRead();
  const float band = LayoutScale(LAYOUT_SCROLL_FADE_HEIGHT);

  // Ramp each edge in with the remaining scroll distance so the fade doesn't pop.
  const float top_strength = std::min(window->Scroll.y, band) / band;
  const float bottom_strength = std::min(std::max(window->ScrollMax.y - window->Scroll.y, 0.0f), band) / band;
  if (top_strength <= 0.0f && bottom_strength <= 0.0f)
    return;

  const float top = window->InnerRect.Min.y;
  const float bottom = window->InnerRect.Max.y;
  ImDrawList* const dl = window->DrawList;
  for (ImDrawVert* vtx = dl->VtxBuffer.Data + s_state.scroll_fade_vtx_start; vtx != dl->VtxBuffer.end(); ++vtx)
  {
    const float y = vtx->pos.y;
    float factor = 1.0f;
    if (y < top + band)
      factor = 1.0f - top_strength * (1.0f - std::max(y - top, 0.0f) / band);
    else if (y > bottom - band)
      factor = 1.0f - bottom_strength * (1.0f - std::max(bottom - y, 0.0f) / band);
    else
      continue;

    const u32 alpha = static_cast<u32>(static_cast<float>((vtx->col >> IM_COL32_A_SHIFT) & 0xFF) * factor);
    vtx->col = (vtx->col & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
  }
}

float FullscreenUI::GetMenuButtonAvailableWidth()
{
  return MenuButtonBounds::CalcAvailWidth();
}

bool FullscreenUI::MenuButtonFrame(std::string_view str_id, float height, bool enabled, ImRect* item_bb, bool* visible,
                                   bool* hovered, ImGuiButtonFlags flags /*= 0*/)
{
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const float avail_width = MenuButtonBounds::CalcAvailWidth();
  const ImGuiStyle& style = ImGui::GetStyle();

  *item_bb = ImRect(pos + style.FramePadding, pos + style.FramePadding + ImVec2(avail_width, height));
  const ImRect frame_bb = ImRect(pos, pos + style.FramePadding * 2.0f + ImVec2(avail_width, height));
  return MenuButtonFrame(str_id, enabled, frame_bb, visible, hovered, flags);
}

void FullscreenUI::DrawWindowTitle(std::string_view title)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  const ImVec2 pos(window->DC.CursorPos + LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING, LAYOUT_MENU_BUTTON_Y_PADDING));
  const ImVec2 size(window->WorkRect.GetWidth() - (LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING) * 2.0f),
                    UIStyle.LargeFontSize + LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING) * 2.0f);
  const ImRect rect(pos, pos + size);

  ImGui::ItemSize(size);
  if (!ImGui::ItemAdd(rect, window->GetID("window_title")))
    return;

  ImGui::PushFont(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight);
  ImGui::RenderTextClipped(rect.Min, rect.Max, IMSTR_START_END(title), nullptr, ImVec2(0.0f, 0.0f), &rect);
  ImGui::PopFont();

  const ImVec2 line_start(pos.x, pos.y + UIStyle.LargeFontSize + LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING));
  const ImVec2 line_end(pos.x + size.x, line_start.y);
  const float line_thickness = LayoutScale(1.0f);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddLine(line_start, line_end, IM_COL32(255, 255, 255, 255), line_thickness);
}

bool FullscreenUI::MenuButtonFrame(std::string_view str_id, bool enabled, const ImRect& bb, bool* visible,
                                   bool* hovered, ImGuiButtonFlags flags)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (ImGui::GetCurrentWindowRead()->SkipItems)
  {
    *visible = false;
    *hovered = false;
    return false;
  }

  const ImGuiID id = window->GetID(IMSTR_START_END(str_id));
  ImGui::ItemSize(bb.GetSize());
  if (enabled)
  {
    if (!ImGui::ItemAdd(bb, id))
    {
      *visible = false;
      *hovered = false;
      return false;
    }
  }
  else
  {
    if (ImGui::IsClippedEx(bb, id))
    {
      *visible = false;
      *hovered = false;
      return false;
    }
  }

  *visible = true;

  bool pressed;
  if (enabled)
  {
    bool held;
    pressed = ImGui::ButtonBehavior(bb, id, hovered, &held, flags);
    *hovered |= (GImGui->NavInitResult.ID == id);
    if (*hovered)
      DrawMenuButtonFrame(bb.Min, bb.Max, held);
  }
  else
  {
    pressed = false;
    *hovered = false;
  }

  return pressed;
}

bool FullscreenUI::ShouldHighlightHoveredItem(bool held)
{
  // Like Android's tap timeout, a touch only highlights once it's held without scrolling.
  const ImGuiIO& io = ImGui::GetIO();
  return (io.MouseSource != ImGuiMouseSource_TouchScreen || GImGui->NavCursorVisible ||
          (held && io.MouseDownDuration[ImGuiMouseButton_Left] >= TOUCH_HIGHLIGHT_DELAY));
}

void FullscreenUI::DrawMenuButtonFrame(const ImVec2& p_min, const ImVec2& p_max, bool held)
{
  if (!ShouldHighlightHoveredItem(held))
    return;

  const ImGuiIO& io = ImGui::GetIO();
  ImVec2 frame_min = p_min;
  ImVec2 frame_max = p_max;

  if (UIStyle.Animations && io.NavVisible && GImGui->CurrentWindow == GImGui->NavWindow)
  {
    if (!s_state.had_hovered_menu_item || io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)
    {
      s_state.menu_button_frame_min_animated.Reset(frame_min);
      s_state.menu_button_frame_max_animated.Reset(frame_max);
      s_state.has_hovered_menu_item = true;
    }
    else
    {
      if (frame_min.x != s_state.menu_button_frame_min_animated.GetEndValue().x ||
          frame_min.y != s_state.menu_button_frame_min_animated.GetEndValue().y)
      {
        s_state.menu_button_frame_min_animated.Start(s_state.menu_button_frame_min_animated.GetCurrentValue(),
                                                     frame_min, MENU_BACKGROUND_ANIMATION_TIME);
      }
      if (frame_max.x != s_state.menu_button_frame_max_animated.GetEndValue().x ||
          frame_max.y != s_state.menu_button_frame_max_animated.GetEndValue().y)
      {
        s_state.menu_button_frame_max_animated.Start(s_state.menu_button_frame_max_animated.GetCurrentValue(),
                                                     frame_max, MENU_BACKGROUND_ANIMATION_TIME);
      }
      frame_min = s_state.menu_button_frame_min_animated.UpdateAndGetValue();
      frame_max = s_state.menu_button_frame_max_animated.UpdateAndGetValue();
      s_state.has_hovered_menu_item = true;
    }
  }

  if (!s_state.rendered_menu_item_border)
  {
    s_state.rendered_menu_item_border = true;

    const ImU32 col = ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered);
    DrawMenuButtonFrameAt(frame_min, frame_max, col, true);
  }
}

void FullscreenUI::DrawMenuButtonBackground(u32 color)
{
  SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_BACKGROUND);
  DrawMenuButtonFill(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), color);
  SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
}

void FullscreenUI::DrawMenuButtonFill(const ImVec2& p_min, const ImVec2& p_max, u32 col)
{
  const ImVec4 col_vec = ImGui::ColorConvertU32ToFloat4(col);
  const u32 top_col =
    ImGui::ColorConvertFloat4ToU32(ImLerp(col_vec, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), UIStyle.MenuGradientLighten));
  const u32 bottom_col =
    ImGui::ColorConvertFloat4ToU32(ImLerp(col_vec, ImVec4(0.0f, 0.0f, 0.0f, 1.0f), UIStyle.MenuGradientDarken));

  ImDrawList* const dl = ImGui::GetWindowDrawList();
  const int vtx_start = dl->VtxBuffer.Size;
  dl->AddRectFilled(p_min, p_max, col, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
  ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, vtx_start, dl->VtxBuffer.Size, p_min, ImVec2(p_min.x, p_max.y),
                                                top_col, bottom_col);
}

void FullscreenUI::DrawMenuButtonFrameAt(const ImVec2& frame_min, const ImVec2& frame_max, u32 col, bool border)
{
  SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_HIGHLIGHT);

  DrawMenuButtonFrameAtOnCurrentLayer(frame_min, frame_max, col, border, true);

  SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
}

void FullscreenUI::DrawMenuButtonFrameAtOnCurrentLayer(const ImVec2& frame_min, const ImVec2& frame_max, u32 col,
                                                       bool border, bool gradient)
{
  const float rounding = LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING);
  if (gradient)
    DrawMenuButtonFill(frame_min, frame_max, col);
  else
    ImGui::RenderFrame(frame_min, frame_max, col, false, rounding);

  if (border && UIStyle.MenuBorders)
  {
    const float t = std::min(std::abs(static_cast<float>(std::sin(ImGui::GetTime() * 0.75)) * 0.75f), 0.7f) + 0.3f;
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::GetColorU32(ImGuiCol_Border, t));
    ImGui::RenderFrameBorder(frame_min, frame_max, rounding);
    ImGui::PopStyleColor();
  }
}

void FullscreenUI::PostDrawMenuButtonFrame()
{
  if (s_state.rendered_menu_item_border || !s_state.had_hovered_menu_item || GImGui->CurrentWindow != GImGui->NavWindow)
    return;

  // updating might finish the animation
  const ImVec2& frame_min = s_state.menu_button_frame_min_animated.UpdateAndGetValue();
  const ImVec2& frame_max = s_state.menu_button_frame_max_animated.UpdateAndGetValue();
  const ImU32 col = ImGui::GetColorU32(ImGuiCol_ButtonHovered);
  DrawMenuButtonFrameAt(frame_min, frame_max, col, true);
}

void FullscreenUI::BeginMenuButtonDrawSplit()
{
  // NOTE: I would use my own splitter instance here, but we're currently nesting these calls
  // due to the setting popups that get created inline...
  ImDrawList* const dl = ImGui::GetWindowDrawList();
  dl->_Splitter.Split(dl, NUM_MENU_BUTTON_SPLIT_LAYERS);
  dl->_Splitter.SetCurrentChannel(dl, MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
}

void FullscreenUI::EndMenuButtonDrawSplit()
{
  ImDrawList* const dl = ImGui::GetWindowDrawList();
  DebugAssert(dl->_Splitter._Count == NUM_MENU_BUTTON_SPLIT_LAYERS);
  dl->_Splitter.Merge(ImGui::GetWindowDrawList());
}

void FullscreenUI::SetMenuButtonSplitLayer(int layer)
{
  ImDrawList* const dl = ImGui::GetWindowDrawList();
  DebugAssert(dl->_Splitter._Count == NUM_MENU_BUTTON_SPLIT_LAYERS);
  dl->_Splitter.SetCurrentChannel(dl, layer);
}

float FullscreenUI::MenuButtonBounds::CalcAvailWidth()
{
  return ImGui::GetCurrentWindowRead()->WorkRect.GetWidth() - ImGui::GetStyle().FramePadding.x * 2.0f;
}

void FullscreenUI::MenuButtonBounds::CalcValueSize(const std::string_view& value, float font_size)
{
  SetValueSize(value.empty() ? ImVec2() :
                               UIStyle.Font->CalcTextSizeA(font_size, UIStyle.BoldFontWeight, FLT_MAX,
                                                           available_width * 0.5f, IMSTR_START_END(value)));
}

void FullscreenUI::MenuButtonBounds::SetValueSize(const ImVec2& size)
{
  value_size = size;
  available_non_value_width = available_width - ((size.x > 0.0f) ? (size.x + LayoutScale(16.0f)) : 0.0f);
}

void FullscreenUI::MenuButtonBounds::CalcTitleSize(const std::string_view& title, float font_size)
{
  const std::string_view real_title = FullscreenUI::RemoveHash(title);
  title_size = real_title.empty() ? ImVec2() :
                                    UIStyle.Font->CalcTextSizeA(font_size, UIStyle.BoldFontWeight, FLT_MAX,
                                                                available_non_value_width, IMSTR_START_END(real_title));
}

void FullscreenUI::MenuButtonBounds::CalcSummarySize(const std::string_view& summary, float font_size)
{
  summary_size = summary.empty() ? ImVec2() :
                                   UIStyle.Font->CalcTextSizeA(font_size, UIStyle.NormalFontWeight, FLT_MAX,
                                                               available_non_value_width, IMSTR_START_END(summary));
}

FullscreenUI::MenuButtonBounds::MenuButtonBounds(const std::string_view& title, const std::string_view& value,
                                                 const std::string_view& summary)
{
  CalcValueSize(value, UIStyle.LargeFontSize);
  CalcTitleSize(title, UIStyle.LargeFontSize);
  CalcSummarySize(summary, UIStyle.MediumFontSize);
  CalcBB();
}

FullscreenUI::MenuButtonBounds::MenuButtonBounds(const std::string_view& title, const std::string_view& value,
                                                 float value_x_padding, const std::string_view& summary)
{
  CalcValueSize(value, UIStyle.LargeFontSize);
  if (value_size.x > 0.0f)
  {
    const float total_padding = value_x_padding * 2.0f;
    value_size.x += total_padding;
    available_non_value_width -= total_padding;
  }
  CalcTitleSize(title, UIStyle.LargeFontSize);
  CalcSummarySize(summary, UIStyle.MediumFontSize);
  CalcBB();
}

FullscreenUI::MenuButtonBounds::MenuButtonBounds(const std::string_view& title, const std::string_view& value,
                                                 const std::string_view& summary, float left_margin,
                                                 float title_value_size, float summary_size)
{
  // ugly, but only used for compact game list, whatever
  const float orig_width = available_width;
  available_width -= left_margin;

  CalcValueSize(value, title_value_size);
  CalcTitleSize(title, title_value_size);
  CalcSummarySize(summary, summary_size);

  available_width = orig_width;

  CalcBB();

  title_bb.Min.x += left_margin;
  title_bb.Max.x += left_margin;
  summary_bb.Min.x += left_margin;
  summary_bb.Max.x += left_margin;
}

FullscreenUI::MenuButtonBounds::MenuButtonBounds(const std::string_view& title, const ImVec2& value_size,
                                                 const std::string_view& summary)
{
  SetValueSize(value_size);
  CalcTitleSize(title, UIStyle.LargeFontSize);
  CalcSummarySize(summary, UIStyle.MediumFontSize);
  CalcBB();
}

FullscreenUI::MenuButtonBounds::MenuButtonBounds(const ImVec2& title_size, const ImVec2& value_size,
                                                 const ImVec2& summary_size)
  : title_size(title_size), value_size(value_size), summary_size(summary_size), available_width(CalcAvailWidth())
{
  CalcBB();
}

void FullscreenUI::MenuButtonBounds::CalcBB()
{
  // give the frame a bit of a chin, because otherwise it's too cramped
  const ImVec2& padding = ImGui::GetStyle().FramePadding;
  const ImVec2 pos = ImGui::GetCurrentWindowRead()->DC.CursorPos + padding;
  const float summary_spacing = LayoutScale(LAYOUT_MENU_ITEM_TITLE_SUMMARY_SPACING);
  const float content_height =
    std::max(title_size.y, value_size.y) +
    ((summary_size.x > 0.0f) ? (summary_size.y + LayoutScale(LAYOUT_MENU_ITEM_EXTRA_HEIGHT) + summary_spacing) : 0.0f);
  const ImVec2 br_pos = pos + ImVec2(available_width, content_height);

  frame_bb = ImRect(pos - padding, br_pos + padding);
  title_bb = ImRect(pos, ImVec2(pos.x + title_size.x, pos.y + title_size.y));

  // give the title the full bounding box if there's no value
  if (value_size.x > 0.0f)
    value_bb = ImRect(ImVec2(br_pos.x - value_size.x, pos.y), br_pos);
  else
    title_bb.Max.x = br_pos.x;

  if (summary_size.x > 0.0f)
  {
    const float summary_start_y = pos.y + title_size.y + summary_spacing;
    summary_bb =
      ImRect(ImVec2(pos.x, summary_start_y), ImVec2(pos.x + summary_size.x, summary_start_y + summary_size.y));
  }
}

float FullscreenUI::MenuButtonBounds::GetSingleLineHeight(float padding)
{
  return (LayoutScale(padding) * 2.0f) + UIStyle.LargeFontSize;
}

float FullscreenUI::MenuButtonBounds::GetSummaryLineHeight(float y_padding)
{
  return GetSingleLineHeight(y_padding) + LayoutScale(LAYOUT_MENU_ITEM_TITLE_SUMMARY_SPACING) + UIStyle.MediumFontSize +
         LayoutScale(LAYOUT_MENU_ITEM_EXTRA_HEIGHT);
}

void FullscreenUI::ResetMenuButtonFrame()
{
  s_state.had_hovered_menu_item = false;
  s_state.has_hovered_menu_item = false;
}

void FullscreenUI::RenderShadowedTextClipped(ImDrawList* draw_list, ImFont* font, float font_size, float font_weight,
                                             const ImVec2& pos_min, const ImVec2& pos_max, u32 color,
                                             std::string_view text, const ImVec2* text_size_if_known,
                                             const ImVec2& align, float wrap_width, const ImRect* clip_rect,
                                             float shadow_offset)
{
  if (text.empty())
    return;

  const char* text_display_end = ImGui::FindRenderedTextEnd(IMSTR_START_END(text));
  const size_t text_len = (text_display_end - text.data());
  if (text_len == 0)
    return;

  text = text.substr(0, text_len);

  // Perform CPU side clipping for single clipped element to avoid using scissor state
  ImVec2 pos = pos_min;
  const ImVec2 text_size = text_size_if_known ?
                             *text_size_if_known :
                             font->CalcTextSizeA(font_size, font_weight, FLT_MAX, 0.0f, IMSTR_START_END(text), nullptr);

  const ImVec2* clip_min = clip_rect ? &clip_rect->Min : &pos_min;
  const ImVec2* clip_max = clip_rect ? &clip_rect->Max : &pos_max;
  bool need_clipping = (pos.x + text_size.x > clip_max->x) || (pos.y + text_size.y > clip_max->y);
  if (clip_rect) // If we had no explicit clipping rectangle then pos==clip_min
    need_clipping |= (pos.x < clip_min->x) || (pos.y < clip_min->y);

  // Align whole block. We should defer that to the better rendering function when we'll have support for individual
  // line alignment.
  if (align.x > 0.0f)
    pos.x = ImMax(pos.x, pos.x + (pos_max.x - pos.x - text_size.x) * align.x);
  if (align.y > 0.0f)
    pos.y = ImMax(pos.y, pos.y + (pos_max.y - pos.y - text_size.y) * align.y);

  // Render
  const u32 alpha = (color /*& IM_COL32_A_MASK*/) >> IM_COL32_A_SHIFT;
  if (alpha == 0)
    return;

  const u32 shadow_color = MulAlpha(UIStyle.ShadowColor, alpha);
  if (need_clipping)
  {
    ImVec4 fine_clip_rect(clip_min->x, clip_min->y, clip_max->x, clip_max->y);
    if ((shadow_color >> IM_COL32_A_SHIFT) > 0)
    {
      draw_list->AddText(font, font_size, font_weight, ImVec2(pos.x + shadow_offset, pos.y + shadow_offset),
                         shadow_color, IMSTR_START_END(text), wrap_width, &fine_clip_rect);
    }
    draw_list->AddText(font, font_size, font_weight, pos, color, IMSTR_START_END(text), wrap_width, &fine_clip_rect);
  }
  else
  {
    if ((shadow_color >> IM_COL32_A_SHIFT) > 0)
    {
      draw_list->AddText(font, font_size, font_weight, ImVec2(pos.x + shadow_offset, pos.y + shadow_offset),
                         shadow_color, IMSTR_START_END(text), wrap_width, nullptr);
    }

    draw_list->AddText(font, font_size, font_weight, pos, color, IMSTR_START_END(text), wrap_width, nullptr);
  }
}

void FullscreenUI::RenderShadowedTextClipped(ImDrawList* draw_list, ImFont* font, float font_size, float font_weight,
                                             const ImVec2& pos_min, const ImVec2& pos_max, u32 color,
                                             std::string_view text, const ImVec2* text_size_if_known /* = nullptr */,
                                             const ImVec2& align /* = ImVec2(0, 0)*/, float wrap_width /* = 0.0f*/,
                                             const ImRect* clip_rect /* = nullptr */)
{
  RenderShadowedTextClipped(draw_list, font, font_size, font_weight, pos_min, pos_max, color, text, text_size_if_known,
                            align, wrap_width, clip_rect, LayoutScale(LAYOUT_SHADOW_OFFSET));
}

void FullscreenUI::RenderShadowedTextClipped(ImFont* font, float font_size, float font_weight, const ImVec2& pos_min,
                                             const ImVec2& pos_max, u32 color, std::string_view text,
                                             const ImVec2* text_size_if_known /* = nullptr */,
                                             const ImVec2& align /* = ImVec2(0, 0)*/, float wrap_width /* = 0.0f*/,
                                             const ImRect* clip_rect /* = nullptr */)
{
  RenderShadowedTextClipped(ImGui::GetWindowDrawList(), font, font_size, font_weight, pos_min, pos_max, color, text,
                            text_size_if_known, align, wrap_width, clip_rect);
}

void FullscreenUI::RenderMultiLineShadowedTextClipped(ImDrawList* draw_list, ImFont* font, float font_size,
                                                      float font_weight, const ImVec2& pos_min, const ImVec2& pos_max,
                                                      u32 color, std::string_view text, const ImVec2& align,
                                                      float wrap_width, const ImRect* clip_rect /* = nullptr */,
                                                      float shadow_offset /* = LayoutScale(LAYOUT_SHADOW_OFFSET) */)
{
  if (text.empty())
    return;

  const char* text_display_end = ImGui::FindRenderedTextEnd(IMSTR_START_END(text));
  const size_t text_len = (text_display_end - text.data());
  if (text_len == 0)
    return;

  text = text.substr(0, text_len);

  const char* text_ptr = text.data();
  const char* text_end = text.data() + text_len;
  ImVec2 current_pos = pos_min;
  while (text_ptr < text_end)
  {
    const char* line_end = font->CalcWordWrapPosition(font_size, font_weight, text_ptr, text_end, wrap_width);
    const ImVec2 line_size = font->CalcTextSizeA(font_size, font_weight, FLT_MAX, 0.0f, text_ptr, line_end);
    RenderShadowedTextClipped(draw_list, font, font_size, font_weight, current_pos, pos_max, color,
                              std::string_view(text_ptr, line_end), &line_size, align, 0.0f, clip_rect, shadow_offset);

    current_pos.y += line_size.y;
    text_ptr = line_end;
  }
}

void FullscreenUI::RenderShadowedTextClipped(ImDrawList* draw_list, const ImVec2& pos_min, const ImVec2& pos_max,
                                             const TextStyle& style, std::string_view text,
                                             const ImVec2& align /* = ImVec2(0.0f, 0.0f) */,
                                             const ImRect* clip_rect /* = nullptr */)
{
  RenderShadowedTextClipped(draw_list, UIStyle.Font, style.font_size, style.font_weight, pos_min, pos_max,
                            ImGui::GetColorU32(style.color), text, nullptr, align, 0.0f, clip_rect);
}

void FullscreenUI::RenderShadowedTextEllipsis(ImDrawList* draw_list, const ImVec2& pos_min, const ImVec2& pos_max,
                                              const TextStyle& style, std::string_view text,
                                              const ImVec2& align /* = ImVec2(0.0f, 0.0f) */)
{
  if (text.empty())
    return;

  ImFont* const font = UIStyle.Font;
  const u32 color = ImGui::GetColorU32(style.color);
  const float avail_width = pos_max.x - pos_min.x;
  const ImVec2 text_size = MeasureText(style, text);
  if (text_size.x <= avail_width)
  {
    RenderShadowedTextClipped(draw_list, font, style.font_size, style.font_weight, pos_min, pos_max, color, text,
                              &text_size, align);
    return;
  }

  char ellipsis[5];
  const int ellipsis_len = ImTextCharToUtf8(ellipsis, font->EllipsisChar);
  const float ellipsis_width = MeasureText(style, std::string_view(ellipsis, static_cast<size_t>(ellipsis_len))).x;

  // keep as much as fits alongside the ellipsis, without trailing whitespace
  const char* text_end = text.data() + text.length();
  font->CalcTextSizeA(style.font_size, style.font_weight, std::max(avail_width - ellipsis_width, 0.0f), 0.0f,
                      text.data(), text_end, &text_end);
  while (text_end > text.data() && (text_end[-1] == ' ' || text_end[-1] == '\t'))
    text_end--;

  SmallString truncated;
  truncated.append(std::string_view(text.data(), text_end));
  truncated.append(std::string_view(ellipsis, static_cast<size_t>(ellipsis_len)));
  RenderShadowedTextClipped(draw_list, font, style.font_size, style.font_weight, pos_min, pos_max, color, truncated,
                            nullptr, align);
}

float FullscreenUI::RenderText(ImDrawList* draw_list, const ImVec2& pos, const TextStyle& style, std::string_view text)
{
  draw_list->AddText(UIStyle.Font, style.font_size, style.font_weight, pos, ImGui::GetColorU32(style.color),
                     IMSTR_START_END(text));
  return MeasureText(style, text).x;
}

FullscreenUI::InlineRun::InlineRun(float spacing) : m_spacing(spacing), m_next_spacing(spacing)
{
}

FullscreenUI::InlineRun::Item& FullscreenUI::InlineRun::AddItem(ItemType type, float width, float height)
{
  DebugAssert(m_num_items < MAX_ITEMS);
  Item& item = m_items[m_num_items++];
  item = {};
  item.type = type;
  item.spacing = (m_num_items > 1) ? m_next_spacing : 0.0f;
  item.width = width;
  item.height = height;
  m_next_spacing = m_spacing;
  return item;
}

u32 FullscreenUI::InlineRun::AddText(const TextStyle& style, u32 offset, u8 flags)
{
  const std::string_view text = m_buffer.view().substr(offset);
  Item& item = AddItem(ItemType::Text, MeasureText(style, text).x, style.font_size);
  item.flags = flags;
  item.text_offset = static_cast<u16>(offset);
  item.text_length = static_cast<u16>(text.length());
  item.style = style;
  return m_num_items - 1;
}

u32 FullscreenUI::InlineRun::AddPill(const TextStyle& style, u32 offset, u32 bg_color, float height, float rounding)
{
  const std::string_view text = m_buffer.view().substr(offset);
  Item& item = AddItem(ItemType::Pill, MeasurePill(text, height, style).x, height);
  item.text_offset = static_cast<u16>(offset);
  item.text_length = static_cast<u16>(text.length());
  item.style = style;
  item.bg_color = bg_color;
  item.rounding = rounding;
  return m_num_items - 1;
}

u32 FullscreenUI::InlineRun::Text(const TextStyle& style, std::string_view text, u8 flags)
{
  const u32 offset = m_buffer.length();
  m_buffer.append(text);
  return AddText(style, offset, flags);
}

u32 FullscreenUI::InlineRun::Hint(std::string_view hint)
{
  return Text(UIStyle.MutedText, hint);
}

u32 FullscreenUI::InlineRun::Pill(std::string_view text, const TextStyle& style, u32 bg_color, float height,
                                  float rounding)
{
  const u32 offset = m_buffer.length();
  m_buffer.append(text);
  return AddPill(style, offset, bg_color, height, rounding);
}

u32 FullscreenUI::InlineRun::Space(float width, float height, u8 flags)
{
  AddItem(ItemType::Space, width, height).flags = flags;
  return m_num_items - 1;
}

u32 FullscreenUI::InlineRun::Fill()
{
  AddItem(ItemType::Fill, 0.0f, 0.0f).spacing = 0.0f;
  return m_num_items - 1;
}

void FullscreenUI::InlineRun::Spacing(float spacing)
{
  m_next_spacing = spacing;
}

float FullscreenUI::InlineRun::GetWidth() const
{
  float width = 0.0f;
  for (u32 i = 0; i < m_num_items; i++)
    width += m_items[i].spacing + m_items[i].width;
  return width;
}

void FullscreenUI::InlineRun::Draw(ImDrawList* dl, const ImRect& bb, float align_x)
{
  const float avail_width = bb.GetWidth();
  const float avail_height = bb.GetHeight();
  const float width = GetWidth();
  u32 num_fill = 0, num_shrink = 0;
  float shrink_width = 0.0f;
  for (u32 i = 0; i < m_num_items; i++)
  {
    num_fill += BoolToUInt32(m_items[i].type == ItemType::Fill);
    if (m_items[i].flags & Shrink)
    {
      num_shrink++;
      shrink_width += m_items[i].width;
    }
  }

  // shrink items narrower than an equal share of their space keep their width, the rest split what's left
  float shrink_limit = std::numeric_limits<float>::max();
  if (width > avail_width && num_shrink > 0)
  {
    const float shrink_avail = avail_width - (width - shrink_width);
    shrink_limit = shrink_avail / static_cast<float>(num_shrink);
    for (u32 pass = 1; pass < num_shrink; pass++)
    {
      float kept_width = 0.0f;
      u32 num_limited = 0;
      for (u32 i = 0; i < m_num_items; i++)
      {
        if (!(m_items[i].flags & Shrink))
          continue;
        else if (m_items[i].width <= shrink_limit)
          kept_width += m_items[i].width;
        else
          num_limited++;
      }
      if (num_limited == 0)
        break;
      shrink_limit = (shrink_avail - kept_width) / static_cast<float>(num_limited);
    }
    shrink_limit = std::max(shrink_limit, 0.0f);
  }

  const float fill_width = (num_fill > 0) ? (std::max(avail_width - width, 0.0f) / static_cast<float>(num_fill)) : 0.0f;
  float x = bb.Min.x;
  if (num_fill == 0 && width <= avail_width)
    x += ImFloor((avail_width - width) * align_x);

  for (u32 i = 0; i < m_num_items; i++)
  {
    Item& item = m_items[i];
    x += item.spacing;

    float item_width = item.width;
    if (item.type == ItemType::Fill)
    {
      item_width = fill_width;
    }
    else if (item.flags & Shrink)
    {
      item_width = std::min(item_width, shrink_limit);
    }

    const float item_height = (item.height > 0.0f) ? item.height : avail_height;
    const float item_top = bb.Min.y + ImFloor((avail_height - item_height) * ((item.flags & Bottom) ? 1.0f : 0.5f));
    item.rect = ImRect(x, item_top, x + item_width, item_top + item_height);
    x += item_width;

    const std::string_view text = m_buffer.view().substr(item.text_offset, item.text_length);
    switch (item.type)
    {
      case ItemType::Text:
      {
        if (item.flags & (Shadow | Shrink))
          RenderShadowedTextEllipsis(dl, item.rect.Min, item.rect.Max, item.style, text);
        else
          RenderText(dl, item.rect.Min, item.style, text);
      }
      break;

      case ItemType::Pill:
        DrawPill(dl, item.rect.Min, item_height, text, item.style, item.bg_color, item.rounding);
        break;

      default:
        break;
    }
  }
}

ImVec2 FullscreenUI::MeasurePill(std::string_view text, float height, float font_size, float font_weight)
{
  const float text_width = MeasureText(font_size, font_weight, text).x;
  return ImVec2(text_width + height * 0.8f, height);
}

float FullscreenUI::DrawPill(ImDrawList* dl, const ImVec2& pos, float height, std::string_view text,
                             const TextStyle& style, u32 bg_color, float rounding /* = -1.0f */)
{
  const ImVec2 size = MeasurePill(text, height, style);
  const ImVec2 pos_max = pos + size;
  dl->AddRectFilled(pos, pos_max, bg_color, (rounding < 0.0f) ? (height * 0.5f) : rounding);
  RenderText(dl, pos + (size - MeasureText(style, text)) * 0.5f, style, text);
  return size.x;
}

void FullscreenUI::BeginSegmentedList()
{
  BeginScrollFade();
  BeginMenuButtons(0, 0.0f, LAYOUT_MENU_BUTTON_X_PADDING, LAYOUT_MENU_BUTTON_Y_PADDING, 0.0f,
                   LAYOUT_SEGMENTED_LIST_SPACING);
}

void FullscreenUI::EndSegmentedList()
{
  EndMenuButtons();
  EndScrollFade();
}

bool FullscreenUI::SegmentedListItem(std::string_view str_id, float height, ImRect* item_bb, bool* visible,
                                     bool* hovered)
{
  const bool pressed = MenuButtonFrame(str_id, height, true, item_bb, visible, hovered);
  if (!*visible)
    return pressed;

  DrawMenuButtonBackground(
    ImGui::GetColorU32(ModAlpha(UIStyle.SurfaceRaisedColor, LAYOUT_SEGMENTED_LIST_BACKGROUND_ALPHA)));

  if (GImGui->NavJustMovedToId == ImGui::GetItemID())
  {
    const ImVec2 fade_margin = ImVec2(0.0f, LayoutScale(LAYOUT_SCROLL_FADE_HEIGHT));
    ImGui::ScrollToRect(ImGui::GetCurrentWindow(),
                        ImRect(ImGui::GetItemRectMin() - fade_margin, ImGui::GetItemRectMax() + fade_margin),
                        ImGuiScrollFlags_KeepVisibleEdgeY);
  }

  return pressed;
}

void FullscreenUI::DrawProgressBar(ImDrawList* dl, const ImRect& rect, float frac, u32 bg_color, u32 fill_color,
                                   float rounding)
{
  dl->AddRectFilled(rect.Min, rect.Max, bg_color, rounding);

  frac = std::clamp(frac, 0.0f, 1.0f);
  if (frac > 0.0f)
    dl->AddRectFilled(rect.Min, ImVec2(rect.Min.x + rect.GetWidth() * frac, rect.Max.y), fill_color, rounding);
}

void FullscreenUI::DrawAchievementProgressRing(ImDrawList* dl, const ImRect& rect, u32 unlocked, u32 unlocked_hardcore,
                                               u32 total)
{
  // same colours as the game list in the Qt interface
  static constexpr u32 UNLOCKED_COLOR = IM_COL32(248, 183, 5, 255);
  static constexpr u32 HARDCORE_COLOR = IM_COL32(44, 151, 250, 255);
  static constexpr u32 TICK_COLOR = IM_COL32(0, 0, 0, 170);
  static constexpr u32 NUM_DASHES = 10;

  const ImVec2 center = rect.GetCenter();
  const float outer_radius = std::min(rect.GetWidth(), rect.GetHeight()) * 0.5f;
  const float thickness = LayoutScale(2.5f);
  const float radius = outer_radius - thickness * 0.5f;
  const u32 track_color = ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundTextColor, 0.25f));
  const auto draw_arc = [&dl, &center, &radius](float start, float end, u32 color, float arc_thickness) {
    if (end <= start)
      return;

    dl->PathArcTo(center, radius, (start * 2.0f - 0.5f) * IM_PI, (end * 2.0f - 0.5f) * IM_PI);
    dl->PathStroke(color, arc_thickness);
  };

  if (total == 0)
  {
    const float dash_thickness = LayoutScale(1.5f);
    for (u32 i = 0; i < NUM_DASHES; i++)
    {
      const float start = static_cast<float>(i) / static_cast<float>(NUM_DASHES);
      draw_arc(start, start + 0.55f / static_cast<float>(NUM_DASHES), track_color, dash_thickness);
    }
    return;
  }

  const u32 total_unlocked = std::min(std::max(unlocked, unlocked_hardcore), total);
  if (total_unlocked == total)
  {
    dl->AddCircleFilled(center, outer_radius, ImGui::GetColorU32(UNLOCKED_COLOR));
    dl->PathLineTo(center + ImVec2(outer_radius * -0.45f, 0.0f));
    dl->PathLineTo(center + ImVec2(outer_radius * -0.1f, outer_radius * 0.35f));
    dl->PathLineTo(center + ImVec2(outer_radius * 0.45f, outer_radius * -0.35f));
    dl->PathStroke(ImGui::GetColorU32(TICK_COLOR), LayoutScale(2.0f));
    return;
  }

  const float hardcore_frac = static_cast<float>(std::min(unlocked_hardcore, total)) / static_cast<float>(total);
  const float unlocked_frac = static_cast<float>(total_unlocked) / static_cast<float>(total);
  dl->AddCircle(center, radius, track_color, 0, thickness);
  draw_arc(0.0f, hardcore_frac, ImGui::GetColorU32(HARDCORE_COLOR), thickness);
  draw_arc(hardcore_frac, unlocked_frac, ImGui::GetColorU32(UNLOCKED_COLOR), thickness);
}

void FullscreenUI::DetailsPanelLine(InlineRun& run, float height)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const ImVec2 pos = window->DC.CursorPos;
  ImGui::ItemSize(ImVec2(0.0f, height));
  if (!window->SkipItems)
    run.Draw(window->DrawList, ImRect(pos, ImVec2(window->WorkRect.Max.x, pos.y + height)));
}

void FullscreenUI::DetailsPanelTitle(std::string_view text, u32 max_lines /* = 1 */)
{
  DetailsPanelWrappedText(UIStyle.HeadingText.WithWeight(UIStyle.ExtraBoldFontWeight), text, max_lines);
}

void FullscreenUI::DetailsPanelText(std::string_view text, u32 max_lines)
{
  DetailsPanelWrappedText(UIStyle.SmallMutedText, text, max_lines);
}

void FullscreenUI::DetailsPanelWrappedText(const TextStyle& style, std::string_view text, u32 max_lines)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const ImVec2 pos = window->DC.CursorPos;
  const float wrap_width = window->WorkRect.Max.x - pos.x;
  const float height = std::min(
    UIStyle.Font->CalcTextSizeA(style.font_size, style.font_weight, FLT_MAX, wrap_width, IMSTR_START_END(text)).y,
    style.font_size * static_cast<float>(max_lines));
  ImGui::ItemSize(ImVec2(0.0f, height));
  if (window->SkipItems)
    return;

  const ImRect bb(pos, ImVec2(window->WorkRect.Max.x, pos.y + height));
  RenderShadowedTextClipped(window->DrawList, UIStyle.Font, style.font_size, style.font_weight, bb.Min, bb.Max,
                            ImGui::GetColorU32(style.color), text, nullptr, ImVec2(0.0f, 0.0f), wrap_width, &bb);
}

float FullscreenUI::GetDetailsPanelStatsHeight()
{
  return UIStyle.TitleText.font_size + LayoutScale(LAYOUT_DETAILS_PANEL_STAT_SPACING) +
         UIStyle.SmallMutedText.font_size;
}

void FullscreenUI::DetailsPanelStats(std::span<const std::pair<std::string_view, std::string_view>> stats)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const ImVec2 pos = window->DC.CursorPos;
  const float height = GetDetailsPanelStatsHeight();
  ImGui::ItemSize(ImVec2(0.0f, height));
  if (window->SkipItems)
    return;

  const float column_width = ImFloor((window->WorkRect.Max.x - pos.x) / static_cast<float>(stats.size()));
  const float label_y = pos.y + height - UIStyle.SmallMutedText.font_size;
  float x = pos.x;
  for (const auto& [value, label] : stats)
  {
    const float max_x = x + column_width - LayoutScale(8.0f);
    RenderShadowedTextEllipsis(window->DrawList, ImVec2(x, pos.y), ImVec2(max_x, label_y), UIStyle.TitleText, value);
    RenderShadowedTextEllipsis(window->DrawList, ImVec2(x, label_y), ImVec2(max_x, pos.y + height),
                               UIStyle.SmallMutedText, label);
    x += column_width;
  }
}

void FullscreenUI::DetailsPanelProperty(std::string_view label, std::string_view value,
                                        GPUTexture* image /* = nullptr */, const ImVec2& image_size /* = ImVec2() */)
{
  InlineRun run(LayoutScale(10.0f));
  run.Text(UIStyle.SmallMutedText, label, InlineRun::Shrink);
  run.Fill();
  run.Text(UIStyle.SmallMutedText, value, InlineRun::Shrink);
  const u32 image_item = image ? run.Space(image_size.x, image_size.y) : 0;
  DetailsPanelLine(run, UIStyle.SmallMutedText.font_size);

  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  if (image && !window->SkipItems)
  {
    const ImRect& image_bb = run.GetItemRect(image_item);
    window->DrawList->AddImage(image, image_bb.Min, image_bb.Max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                               ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, UIStyle.MutedTextColor.w)));
  }
}

ImVec2 FullscreenUI::RenderOutlinedText(ImDrawList* draw_list, ImFont* font, float size, float weight,
                                        const ImVec2& pos, ImU32 col, std::string_view text)
{
  if (text.empty())
    return ImVec2();

  if (!font)
    font = draw_list->_Data->Font;
  if (size == 0.0f)
    size = draw_list->_Data->FontSize;
  if (weight == 0.0f)
    weight = draw_list->_Data->FontWeight;

  // Align to be pixel perfect
begin:
  float x = IM_TRUNC(pos.x);
  float y = IM_TRUNC(pos.y);

  const float line_height = size;
  ImFontBaked* baked = font->GetFontBaked(size, weight);

  const float scale = size / baked->Size;
  const float origin_x = x;

  // Reserve vertices for remaining worse case (over-reserving is useful and easily amortized)
  const int vtx_count_max = (int)(text.length()) * 4 * 25;
  const int idx_count_max = (int)(text.length()) * 6 * 25;
  const int idx_expected_size = draw_list->IdxBuffer.Size + idx_count_max;
  draw_list->PrimReserve(idx_count_max, vtx_count_max);
  ImDrawVert* vtx_write = draw_list->_VtxWritePtr;
  ImDrawIdx* idx_write = draw_list->_IdxWritePtr;
  unsigned int vtx_index = draw_list->_VtxCurrentIdx;
  const int cmd_count = draw_list->CmdBuffer.Size;

  const ImU32 col_untinted = col | ~IM_COL32_A_MASK;

  const char* s = text.data();
  const char* text_end = text.data() + text.length();

#define VTX(x_, y_, col_, u_, v_)                                                                                      \
  vtx_write->pos.x = (x_);                                                                                             \
  vtx_write->pos.y = (y_);                                                                                             \
  vtx_write->col = (col_);                                                                                             \
  vtx_write->uv.x = (u_);                                                                                              \
  vtx_write->uv.y = (v_);                                                                                              \
  vtx_write++;
#define IDX()                                                                                                          \
  (*idx_write++) = (ImDrawIdx)(vtx_index);                                                                             \
  (*idx_write++) = (ImDrawIdx)(vtx_index + 1);                                                                         \
  (*idx_write++) = (ImDrawIdx)(vtx_index + 2);                                                                         \
  (*idx_write++) = (ImDrawIdx)(vtx_index);                                                                             \
  (*idx_write++) = (ImDrawIdx)(vtx_index + 2);                                                                         \
  (*idx_write++) = (ImDrawIdx)(vtx_index + 3);                                                                         \
  vtx_index += 4;

  // Right-to-left lines are drawn at their reordered positions, x still advances in logical order.
  ImVector<ImFontBidiChar> bidi_chars;
  ImVector<int> bidi_order;
  const char* bidi_line_end = nullptr;
  int bidi_index = 0;
  const auto update_bidi_line = [&](const char* line_start) {
    bidi_line_end = nullptr;
    if (!(font->Flags & ImFontFlags_Bidi))
      return;
    const char* line_end = static_cast<const char*>(std::memchr(line_start, '\n', text_end - line_start));
    line_end = line_end ? line_end : text_end;
    if (ImFontBuildBidiLine(baked, scale, text.data(), line_start, line_end, bidi_chars, bidi_order))
    {
      bidi_line_end = line_end;
      bidi_index = 0;
    }
  };
  const auto get_bidi_glyph_x = [&](const char* char_start, unsigned int& c) {
    if (!bidi_line_end || char_start >= bidi_line_end)
      return x;
    const ImFontBidiChar& bc = bidi_chars[bidi_index++];
    c = bc.c;
    return origin_x + bc.x;
  };

  // outline pass
  update_bidi_line(s);
  while (s < text_end)
  {
    // Decode and advance source
    const char* char_start = s;
    unsigned int c = (unsigned int)*s;
    if (c < 0x80)
      s += 1;
    else
      s += ImTextCharFromUtf8(&c, s, text_end);
    const float glyph_x = get_bidi_glyph_x(char_start, c);

    if (c < 32)
    {
      if (c == '\n')
      {
        x = origin_x;
        y += line_height;
        update_bidi_line(s);
        continue;
      }
      if (c == '\r')
        continue;
    }

    const ImFontGlyph* glyph = baked->FindGlyph((ImWchar)c);
    const float char_width = glyph->AdvanceX * scale;
    if (glyph->Visible)
    {
      const float x1 = glyph_x + glyph->X0 * scale;
      const float x2 = glyph_x + glyph->X1 * scale;
      const float y1 = y + glyph->Y0 * scale;
      const float y2 = y + glyph->Y1 * scale;
      constexpr ImU32 outline_col = IM_COL32(0, 0, 0, 35);
      const float u1 = glyph->U0;
      const float v1 = glyph->V0;
      const float u2 = glyph->U1;
      const float v2 = glyph->V1;

      for (int ofy = -2; ofy <= 2; ofy++)
      {
        for (int ofx = -2; ofx <= 2; ofx++)
        {
          if (ofx == 0 && ofy == 0)
            continue;

          VTX(x1 + ofx, y1 + ofy, outline_col, u1, v1);
          VTX(x2 + ofx, y1 + ofy, outline_col, u2, v1);
          VTX(x2 + ofx, y2 + ofy, outline_col, u2, v2);
          VTX(x1 + ofx, y2 + ofy, outline_col, u1, v2);
          IDX();
        }
      }
    }
    x += char_width;
  }

  x = IM_TRUNC(pos.x);
  y = IM_TRUNC(pos.y);
  s = text.data();

  update_bidi_line(s);
  while (s < text_end)
  {
    // Decode and advance source
    const char* char_start = s;
    unsigned int c = (unsigned int)*s;
    if (c < 0x80)
      s += 1;
    else
      s += ImTextCharFromUtf8(&c, s, text_end);
    const float glyph_x = get_bidi_glyph_x(char_start, c);

    if (c < 32)
    {
      if (c == '\n')
      {
        x = origin_x;
        y += line_height;
        update_bidi_line(s);
        continue;
      }
      if (c == '\r')
        continue;
    }

    const ImFontGlyph* glyph = baked->FindGlyph((ImWchar)c);
    const float char_width = glyph->AdvanceX * scale;
    if (glyph->Visible)
    {
      const float x1 = glyph_x + glyph->X0 * scale;
      const float x2 = glyph_x + glyph->X1 * scale;
      const float y1 = y + glyph->Y0 * scale;
      const float y2 = y + glyph->Y1 * scale;
      const float u1 = glyph->U0;
      const float v1 = glyph->V0;
      const float u2 = glyph->U1;
      const float v2 = glyph->V1;
      const ImU32 glyph_col = glyph->Colored ? col_untinted : col;
      VTX(x1, y1, glyph_col, u1, v1);
      VTX(x2, y1, glyph_col, u2, v1);
      VTX(x2, y2, glyph_col, u2, v2);
      VTX(x1, y2, glyph_col, u1, v2);
      IDX();
    }
    x += char_width;
  }

#undef IDX
#undef VTX

  // Edge case: calling RenderText() with unloaded glyphs triggering texture change. It doesn't happen via ImGui::
  // calls because CalcTextSize() is always used.
  if (cmd_count != draw_list->CmdBuffer.Size) //-V547
  {
    IM_ASSERT(draw_list->CmdBuffer[draw_list->CmdBuffer.Size - 1].ElemCount == 0);
    draw_list->CmdBuffer.pop_back();
    draw_list->PrimUnreserve(idx_count_max, vtx_count_max);
    draw_list->AddDrawCmd();
    // IMGUI_DEBUG_LOG("RenderText: cancel and retry to missing glyphs.\n"); // [DEBUG]
    // draw_list->AddRectFilled(pos, pos + ImVec2(10, 10), IM_COL32(255, 0, 0, 255)); // [DEBUG]
    goto begin;
    // RenderText(draw_list, size, pos, col, clip_rect, text_begin, text_end, wrap_width, cpu_fine_clip); //
    // FIXME-OPT: Would a 'goto begin' be better for code-gen? return;
  }

  // Give back unused vertices (clipped ones, blanks) ~ this is essentially a PrimUnreserve() action.
  draw_list->VtxBuffer.Size = (int)(vtx_write - draw_list->VtxBuffer.Data); // Same as calling shrink()
  draw_list->IdxBuffer.Size = (int)(idx_write - draw_list->IdxBuffer.Data);
  draw_list->CmdBuffer[draw_list->CmdBuffer.Size - 1].ElemCount -= (idx_expected_size - draw_list->IdxBuffer.Size);
  draw_list->_VtxWritePtr = vtx_write;
  draw_list->_IdxWritePtr = idx_write;
  draw_list->_VtxCurrentIdx = vtx_index;
  return ImVec2(x - pos.x, y - pos.y);
}

void FullscreenUI::RenderAutoLabelText(ImDrawList* draw_list, ImFont* font, float font_size, float font_weight,
                                       float label_weight, const ImVec2& pos_min, const ImVec2& pos_max, u32 color,
                                       std::string_view text, char separator, float shadow_offset)
{
  const std::string_view::size_type label_end = text.find(separator);

  ImVec2 text_pos = pos_min;

  std::string_view remaining;
  if (label_end != std::string_view::npos)
  {
    // include label in bold part
    const std::string_view label = text.substr(0, label_end + 1);
    const ImVec2 size = font->CalcTextSizeA(font_size, font_weight, FLT_MAX, 0.0f, IMSTR_START_END(label));
    RenderShadowedTextClipped(draw_list, font, font_size, label_weight, text_pos, pos_max, color, label, &size,
                              ImVec2(0.0f, 0.0f), 0.0f, nullptr, shadow_offset);

    text_pos.x += size.x;
    remaining = text.substr(label_end + 1);
  }
  else
  {
    remaining = text;
  }

  const ImVec2 size = font->CalcTextSizeA(font_size, font_weight, FLT_MAX, 0.0f, IMSTR_START_END(remaining));
  RenderShadowedTextClipped(draw_list, font, font_size, font_weight, text_pos, pos_max, color, remaining, &size,
                            ImVec2(0.0f, 0.0f), 0.0f, nullptr, shadow_offset);
}

void FullscreenUI::TextAlignedMultiLine(float align_x, const char* text, const char* text_end, float wrap_width)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return;

  ImGuiContext& g = *GImGui;
  IM_ASSERT(text != NULL);

  if (text_end == NULL)
    text_end = text + strlen(text);

  const ImVec2 text_pos = window->DC.CursorPos;
  const ImRect clip_rect = window->ClipRect;
  wrap_width = (wrap_width < 0.0f) ? ImGui::GetContentRegionAvail().x : wrap_width;

  ImVec2 pos = text_pos;
  const char* text_remaining = text;

  while (text_remaining < text_end)
  {
    // Find the end of the current wrapped line
    const char* line_end = text_remaining;

    // Process text word by word to find natural line breaks
    while (line_end < text_end)
    {
      const char* word_start = line_end;
      const char* word_end = word_start;

      // Handle explicit newlines
      if (*line_end == '\n')
      {
        line_end++;
        break;
      }

      // Find end of current word (including spaces)
      while (word_end < text_end && *word_end != ' ' && *word_end != '\n')
        word_end++;

      // Include trailing space if present
      if (word_end < text_end && *word_end == ' ')
        word_end++;

      // Calculate width if we add this word
      const ImVec2 word_size = ImGui::CalcTextSize(text_remaining, word_end, false, -1.0f);

      // If adding this word would exceed wrap width, break here
      if (word_size.x > wrap_width && line_end > text_remaining)
        break;

      line_end = word_end;
    }

    // If we didn't advance at all, force at least one character to prevent infinite loop
    if (line_end == text_remaining && line_end < text_end)
      line_end++;

    // Calculate actual line size for the determined line segment
    const ImVec2 line_size = ImGui::CalcTextSize(text_remaining, line_end, false, -1.0f);

    // Calculate aligned position for this line
    ImVec2 line_pos = pos;
    if (align_x > 0.0f)
    {
      float offset_x = (wrap_width - line_size.x) * align_x;
      line_pos.x += offset_x;
    }

    // Render the line
    if (line_size.x > 0.0f)
    {
      ImGui::RenderTextClipped(line_pos, ImVec2(line_pos.x + line_size.x, line_pos.y + line_size.y), text_remaining,
                               line_end, &line_size, ImVec2(0.0f, 0.0f), &clip_rect);
    }

    // Move to next line
    pos.y += g.FontSize + g.Style.ItemSpacing.y;
    text_remaining = line_end;

    // Skip trailing spaces at the beginning of the next line
    while (text_remaining < text_end && *text_remaining == ' ')
      text_remaining++;
  }

  // Update cursor position to account for the rendered text
  const ImVec2 text_size = ImVec2(wrap_width, pos.y - text_pos.y);
  const ImRect bb(text_pos, text_pos + text_size);
  ImGui::ItemSize(text_size);
  ImGui::ItemAdd(bb, 0);
}

void FullscreenUI::TextUnformatted(std::string_view text)
{
  ImGui::TextUnformatted(IMSTR_START_END(text));
}

void FullscreenUI::MenuHeading(std::string_view title, bool draw_line /*= true*/)
{
  const float line_thickness = LayoutScale(1.0f);
  const float line_padding = LayoutScale(5.0f);
  const float avail_width = MenuButtonBounds::CalcAvailWidth();

  const ImGuiWindow* const window = ImGui::GetCurrentWindowRead();
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 pos = ImVec2(window->DC.CursorPos + style.FramePadding);

  static constexpr const float& font_size = UIStyle.LargeFontSize;
  static constexpr const float& font_weight = UIStyle.BoldFontWeight;
  const ImVec2 title_size =
    UIStyle.Font->CalcTextSizeA(font_size, font_weight, FLT_MAX, avail_width, IMSTR_START_END(title));
  const u32 title_color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  RenderShadowedTextClipped(UIStyle.Font, font_size, font_weight, pos, pos + title_size, title_color, title,
                            &title_size, ImVec2(0.0f, 0.0f), avail_width);

  float total_height = UIStyle.LargeFontSize + style.FramePadding.y;

  if (draw_line)
  {
    const ImVec2 line_start = ImVec2(pos.x, pos.y + title_size.y + line_padding);
    const ImVec2 line_end = ImVec2(line_start.x + avail_width, line_start.y);

    window->DrawList->AddLine(line_start, line_end, title_color, line_thickness);
    total_height += line_thickness + line_padding;
  }

  ImGui::Dummy(ImVec2(0.0f, total_height));
}

void FullscreenUI::MenuSeparator()
{
  const float line_thickness = LayoutScale(1.0f);
  const float line_padding = LayoutScale(5.0f);
  const float avail_width = MenuButtonBounds::CalcAvailWidth();

  const ImGuiWindow* const window = ImGui::GetCurrentWindowRead();
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 pos = ImVec2(window->DC.CursorPos.x + style.FramePadding.x, window->DC.CursorPos.y);
  const ImVec2 line_start = ImVec2(pos.x, pos.y + line_padding);
  const ImVec2 line_end = ImVec2(line_start.x + avail_width, line_start.y);

  window->DrawList->AddLine(line_start, line_end, ImGui::GetColorU32(ImGuiCol_TextDisabled), line_thickness);

  const float total_height = line_thickness + style.FramePadding.y;
  ImGui::Dummy(ImVec2(0.0f, total_height));
}

bool FullscreenUI::MenuHeadingButton(std::string_view title, std::string_view value /*= {}*/,
                                     float font_size /*= UIStyle.LargeFontSize */, bool enabled /*= true*/,
                                     bool draw_line /*= true*/)
{
  const MenuButtonBounds bb(title, value, {}, 0.0f, font_size);
  bool visible, hovered;
  const bool pressed = MenuButtonFrame(title, enabled, bb.frame_bb, &visible, &hovered);
  if (!visible)
    return false;

  const u32 color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  RenderShadowedTextClipped(UIStyle.Font, font_size, UIStyle.BoldFontWeight, bb.title_bb.Min, bb.title_bb.Max, color,
                            title, &bb.title_size, ImVec2(0.0f, 0.0f), bb.title_size.x, &bb.title_bb);

  if (!value.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, font_size, UIStyle.BoldFontWeight, bb.value_bb.Min, bb.value_bb.Max, color,
                              value, &bb.value_size, ImVec2(0.0f, 0.0f), bb.value_size.x, &bb.value_bb);
  }

  if (draw_line)
  {
    const float line_thickness = draw_line ? LayoutScale(1.0f) : 0.0f;
    const float line_padding = draw_line ? LayoutScale(5.0f) : 0.0f;
    const ImVec2 line_start(bb.title_bb.Min.x, bb.title_bb.Max.y + line_padding);
    const ImVec2 line_end(bb.title_bb.Min.x + bb.available_width, line_start.y);
    const ImVec2 shadow_offset = LayoutScale(LAYOUT_SHADOW_OFFSET, LAYOUT_SHADOW_OFFSET);
    ImGui::GetWindowDrawList()->AddLine(line_start + shadow_offset, line_end + shadow_offset, UIStyle.ShadowColor,
                                        line_thickness);
    ImGui::GetWindowDrawList()->AddLine(line_start, line_end, ImGui::GetColorU32(ImGuiCol_TextDisabled),
                                        line_thickness);
  }

  return pressed;
}

bool FullscreenUI::MenuButton(std::string_view title, std::string_view summary, bool enabled /* = true */,
                              const ImVec2& text_align /* = ImVec2(0.0f, 0.0f) */)
{
  bool visible;
  return MenuButtonWithVisibilityQuery(title, title, summary, {}, &visible, enabled, text_align);
}

bool FullscreenUI::MenuButtonWithoutSummary(std::string_view title, bool enabled /* = true */,
                                            const ImVec2& text_align /* = ImVec2(0.0f, 0.0f) */)
{
  bool visible;
  return MenuButtonWithVisibilityQuery(title, title, {}, {}, &visible, enabled, text_align);
}

bool FullscreenUI::MenuButtonWithValue(std::string_view title, std::string_view summary, std::string_view value,
                                       bool enabled /* = true*/, const ImVec2& text_align /* = ImVec2(0.0f, 0.0f)*/)
{
  bool visible;
  return MenuButtonWithVisibilityQuery(title, title, summary, value, &visible, enabled, text_align);
}

bool FullscreenUI::MenuButtonWithVisibilityQuery(std::string_view str_id, std::string_view title,
                                                 std::string_view summary, std::string_view value, bool* visible,
                                                 bool enabled /* = true */,
                                                 const ImVec2& text_align /* = ImVec2(0.0f, 0.0f) */)
{
  const MenuButtonBounds bb(title, value, summary);

  bool hovered;
  bool pressed = MenuButtonFrame(str_id, enabled, bb.frame_bb, visible, &hovered);
  if (!*visible)
    return false;

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];
  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.title_bb.Min,
                            bb.title_bb.Max, ImGui::GetColorU32(color), title, &bb.title_size, text_align,
                            bb.title_size.x, &bb.title_bb);

  if (!value.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.value_bb.Min,
                              bb.value_bb.Max, ImGui::GetColorU32(color), value, &bb.value_size, ImVec2(1.0f, 0.5f),
                              bb.value_size.x, &bb.value_bb);
  }

  if (!summary.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, bb.summary_bb.Min,
                              bb.summary_bb.Max, ImGui::GetColorU32(DarkerColor(color)), summary, &bb.summary_size,
                              text_align, bb.summary_size.x, &bb.summary_bb);
  }

  return pressed;
}

bool FullscreenUI::MenuButtonWithInlineValue(std::string_view title, std::string_view value,
                                             std::string_view right_value, bool enabled /* = true */,
                                             const float min_title_width /* = 0.0f */,
                                             const ImVec2& text_align /* = ImVec2(0.0f, 0.0f) */)
{
  const ImVec2 title_size = title.empty() ? ImVec2() :
                                            UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight,
                                                                        FLT_MAX, 0.0f, IMSTR_START_END(title));
  const ImVec2 separator_size =
    UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f, " ");
  const ImVec2 value_size = value.empty() ? ImVec2() :
                                            UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.NormalFontWeight,
                                                                        FLT_MAX, 0.0f, IMSTR_START_END(value));
  const ImVec2 right_value_size = right_value.empty() ?
                                    ImVec2() :
                                    UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, FLT_MAX,
                                                                0.0f, IMSTR_START_END(right_value));
  const float title_space = std::max(title_size.x, min_title_width) + separator_size.x;
  const ImVec2 total_size = ImVec2(title_space + value_size.x, std::max(title_size.y, value_size.y));
  const MenuButtonBounds bb(total_size, right_value_size, ImVec2());

  bool hovered, visible;
  bool pressed = MenuButtonFrame(title, enabled, bb.frame_bb, &visible, &hovered);
  if (!visible)
    return false;

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];
  if (!title.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.title_bb.Min,
                              bb.title_bb.Max, ImGui::GetColorU32(color), title, &title_size, text_align, title_size.x,
                              &bb.title_bb);
  }

  if (!value.empty())
  {
    const ImVec2 new_pos = ImVec2(bb.title_bb.Min.x + title_space, bb.title_bb.Min.y);
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.NormalFontWeight, new_pos, bb.title_bb.Max,
                              ImGui::GetColorU32(DarkerColor(color)), value, &value_size, text_align, value_size.x,
                              &bb.title_bb);
  }

  if (!right_value.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.value_bb.Min,
                              bb.value_bb.Max, ImGui::GetColorU32(color), right_value, &bb.value_size,
                              ImVec2(1.0f, 0.5f), bb.value_size.x, &bb.value_bb);
  }

  return pressed;
}

bool FullscreenUI::MenuImageButton(std::string_view title, std::string_view summary, std::string_view value,
                                   ImTextureID image, const ImVec2& image_size, bool enabled /*= true*/,
                                   const ImVec2& uv0 /*= ImVec2(0.0f, 0.0f)*/,
                                   const ImVec2& uv1 /*= ImVec2(1.0f, 1.0f)*/)
{
  ImVec2 real_image_size = image_size;
  if (real_image_size.x <= 0.0f || real_image_size.y <= 0.0f)
  {
    const float size =
      summary.empty() ? MenuButtonBounds::GetSingleLineHeight(0.0f) : MenuButtonBounds::GetSummaryLineHeight(0.0f);
    real_image_size = ImVec2(size, size);
  }

  const float image_margin = LayoutScale(15.0f);
  const float left_margin = real_image_size.x + image_margin;
  const MenuButtonBounds bb(title, value, summary, left_margin);

  bool visible, hovered;
  bool pressed = MenuButtonFrame(title, enabled, bb.frame_bb, &visible, &hovered);
  if (!visible)
    return false;

  const ImRect image_rect(
    CenterImage(ImRect(ImVec2(bb.title_bb.Min.x - left_margin, bb.title_bb.Min.y),
                       ImVec2(bb.title_bb.Min.x - image_margin, bb.title_bb.Min.y + real_image_size.y)),
                ImVec2(static_cast<float>(image->GetWidth()), static_cast<float>(image->GetHeight()))));

  ImGui::GetWindowDrawList()->AddImage(image, image_rect.Min, image_rect.Max, uv0, uv1,
                                       enabled ? IM_COL32(255, 255, 255, 255) :
                                                 ImGui::GetColorU32(ImGuiCol_TextDisabled));

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];
  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.title_bb.Min,
                            bb.title_bb.Max, ImGui::GetColorU32(color), title, &bb.title_size, ImVec2(0.0f, 0.0f),
                            bb.title_size.x, &bb.title_bb);

  if (!value.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.value_bb.Min,
                              bb.value_bb.Max, ImGui::GetColorU32(color), value, &bb.value_size, ImVec2(1.0f, 0.5f),
                              bb.value_size.x, &bb.value_bb);
  }

  if (!summary.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, bb.summary_bb.Min,
                              bb.summary_bb.Max, ImGui::GetColorU32(DarkerColor(color)), summary, &bb.summary_size,
                              ImVec2(0.0f, 0.0f), bb.summary_size.x, &bb.summary_bb);
  }

  return pressed;
}

bool FullscreenUI::FloatingButton(std::string_view text, float x, float y, float anchor_x /* = 0.0f */,
                                  float anchor_y /* = 0.0f */, bool enabled /* = true */,
                                  ImVec2* out_position /* = nullptr */, bool repeat_button /* = false */)
{
  const ImVec2 text_size = UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight,
                                                       std::numeric_limits<float>::max(), 0.0f, IMSTR_START_END(text));
  const ImVec2& padding = ImGui::GetStyle().FramePadding;
  const float width = (padding.x * 2.0f) + text_size.x;
  const float height = (padding.y * 2.0f) + text_size.y;

  const ImVec2 window_size = ImGui::GetWindowSize();
  if (anchor_x == -1.0f)
    x -= width;
  else if (anchor_x == -0.5f)
    x -= (width * 0.5f);
  else if (anchor_x == 0.5f)
    x = (window_size.x * 0.5f) - (width * 0.5f) - LayoutScale(x);
  else if (anchor_x == 1.0f)
    x = window_size.x - width - LayoutScale(x);
  else
    x = LayoutScale(x);
  if (anchor_y == -1.0f)
    y -= height;
  else if (anchor_y == -0.5f)
    y -= (height * 0.5f);
  else if (anchor_y == 0.5f)
    y = (window_size.y * 0.5f) - (height * 0.5f) - LayoutScale(y);
  else if (anchor_y == 1.0f)
    y = window_size.y - height - LayoutScale(y);
  else
    y = LayoutScale(y);

  if (out_position)
    *out_position = ImVec2(x, y);

  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const ImVec2 base(ImGui::GetWindowPos() + ImVec2(x, y));
  ImRect bb(base, base + ImVec2(width, height));

  const ImGuiID id = window->GetID(IMSTR_START_END(text));
  if (enabled)
  {
    if (!ImGui::ItemAdd(bb, id, nullptr, repeat_button ? ImGuiItemFlags_ButtonRepeat : 0))
      return false;
  }
  else
  {
    if (ImGui::IsClippedEx(bb, id))
      return false;
  }

  bool hovered;
  bool pressed;
  if (enabled)
  {
    bool held;
    pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held);
    hovered = ((hovered && ShouldHighlightHoveredItem(held)) || GImGui->NavInitResult.ID == id);
    if (hovered)
    {
      const ImU32 col = ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered);
      DrawMenuButtonFrameAtOnCurrentLayer(bb.Min, bb.Max, col, true, true);
    }
  }
  else
  {
    hovered = false;
    pressed = false;
  }

  bb.Min += padding;
  bb.Max -= padding;

  const u32 color = enabled ? ImGui::GetColorU32(ImGuiCol_Text) : ImGui::GetColorU32(ImGuiCol_TextDisabled);
  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.Min, bb.Max, color, text,
                            nullptr, ImVec2(0.0f, 0.0f), 0.0f, &bb);
  return pressed;
}

bool FullscreenUI::ToggleButton(std::string_view title, std::string_view summary, bool* v, bool enabled /* = true */)
{
  const ImVec2 toggle_size = LayoutScale(50.0f, 25.0f);
  const MenuButtonBounds bb(title, ImVec2(toggle_size.x, toggle_size.y), summary);

  bool visible, hovered;
  bool pressed = MenuButtonFrame(title, enabled, bb.frame_bb, &visible, &hovered, 0);
  if (!visible)
    return false;

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];

  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.title_bb.Min,
                            bb.title_bb.Max, ImGui::GetColorU32(color), title, &bb.title_size, ImVec2(0.0f, 0.0f),
                            bb.title_size.x, &bb.title_bb);

  if (!summary.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, bb.summary_bb.Min,
                              bb.summary_bb.Max, ImGui::GetColorU32(DarkerColor(color)), summary, &bb.summary_size,
                              ImVec2(0.0f, 0.0f), bb.summary_size.x, &bb.summary_bb);
  }

  const ImGuiID id = ImGui::GetCurrentWindow()->GetID(IMSTR_START_END(title));
  if (pressed)
  {
    *v = !*v;
    s_state.toggle_button_animation_id = id;
    s_state.toggle_button_animation_start_time = ImGui::GetTime();
  }

  float t = *v ? 1.0f : 0.0f;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  if (UIStyle.Animations && s_state.toggle_button_animation_id == id)
  {
    static constexpr const float ANIM_SPEED = 0.08f;
    float t_anim =
      ImSaturate(static_cast<float>(ImGui::GetTime() - s_state.toggle_button_animation_start_time) / ANIM_SPEED);
    t = *v ? (t_anim) : (1.0f - t_anim);
  }

  ImU32 col_bg;
  ImU32 col_knob;
  if (!enabled)
  {
    col_bg = ImGui::GetColorU32(UIStyle.DisabledColor);
    col_knob = IM_COL32(200, 200, 200, 200);
  }
  else
  {
    col_bg = ImGui::GetColorU32(ImLerp(HEX_TO_IMVEC4(0x8C8C8C, 0xff), UIStyle.SecondaryStrongColor, t));
    col_knob = IM_COL32(255, 255, 255, 255);
  }

  const float toggle_radius = toggle_size.y * 0.5f;
  const float toggle_y_offset = ImFloor((bb.value_bb.GetHeight() - toggle_size.y) * 0.5f);
  const ImVec2 toggle_pos = ImVec2(bb.value_bb.Min.x, bb.value_bb.Min.y + toggle_y_offset);
  dl->AddRectFilled(toggle_pos, ImVec2(toggle_pos.x + toggle_size.x, toggle_pos.y + toggle_size.y), col_bg,
                    toggle_size.y * 0.5f);
  dl->AddCircleFilled(
    ImVec2(toggle_pos.x + toggle_radius + t * (toggle_size.x - toggle_radius * 2.0f), toggle_pos.y + toggle_radius),
    toggle_radius - 1.5f, col_knob, 32);

  return pressed;
}

bool FullscreenUI::ThreeWayToggleButton(std::string_view title, std::string_view summary, std::optional<bool>* v,
                                        bool enabled /* = true */)
{
  const ImVec2 toggle_size = LayoutScale(50.0f, 25.0f);
  const MenuButtonBounds bb(title, ImVec2(toggle_size.x, toggle_size.y), summary);

  bool visible, hovered;
  bool pressed = MenuButtonFrame(title, enabled, bb.frame_bb, &visible, &hovered, 0);
  if (!visible)
    return false;

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];

  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.title_bb.Min,
                            bb.title_bb.Max, ImGui::GetColorU32(color), title, &bb.title_size, ImVec2(0.0f, 0.0f),
                            bb.title_size.x, &bb.title_bb);

  if (!summary.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, bb.summary_bb.Min,
                              bb.summary_bb.Max, ImGui::GetColorU32(DarkerColor(color)), summary, &bb.summary_size,
                              ImVec2(0.0f, 0.0f), bb.summary_size.x, &bb.summary_bb);
  }

  const ImGuiID id = ImGui::GetCurrentWindow()->GetID(IMSTR_START_END(title));
  if (pressed)
  {
    if (v->has_value() && v->value())
      *v = false;
    else if (v->has_value() && !v->value())
      v->reset();
    else
      *v = true;

    s_state.toggle_button_animation_id = id;
    s_state.toggle_button_animation_start_time = ImGui::GetTime();
  }

  float t = v->has_value() ? (v->value() ? 1.0f : 0.0f) : 0.5f;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  float ANIM_SPEED = 0.08f;
  if (s_state.toggle_button_animation_id == id)
  {
    float t_anim =
      ImSaturate(static_cast<float>(ImGui::GetTime() - s_state.toggle_button_animation_start_time) / ANIM_SPEED);
    t = (v->has_value() ? (v->value() ? std::min(t_anim + 0.5f, 1.0f) : (1.0f - t_anim)) : (t_anim * 0.5f));
  }

  const float color_t = v->has_value() ? t : 0.0f;

  ImU32 col_bg;
  if (!enabled)
    col_bg = IM_COL32(0x75, 0x75, 0x75, 0xff);
  else if (hovered)
    col_bg = ImGui::GetColorU32(ImLerp(v->has_value() ? HEX_TO_IMVEC4(0xf05100, 0xff) : HEX_TO_IMVEC4(0x9e9e9e, 0xff),
                                       UIStyle.SecondaryStrongColor, color_t));
  else
    col_bg = ImGui::GetColorU32(ImLerp(v->has_value() ? HEX_TO_IMVEC4(0xc45100, 0xff) : HEX_TO_IMVEC4(0x757575, 0xff),
                                       UIStyle.SecondaryStrongColor, color_t));

  const float toggle_radius = toggle_size.y * 0.5f;
  const float toggle_y_offset = ImFloor((bb.value_bb.GetHeight() - toggle_size.y) * 0.5f);
  const ImVec2 toggle_pos = ImVec2(bb.value_bb.Min.x, bb.value_bb.Min.y + toggle_y_offset);
  dl->AddRectFilled(toggle_pos, ImVec2(toggle_pos.x + toggle_size.x, toggle_pos.y + toggle_size.y), col_bg,
                    toggle_size.y * 0.5f);
  dl->AddCircleFilled(
    ImVec2(toggle_pos.x + toggle_radius + t * (toggle_size.x - toggle_radius * 2.0f), toggle_pos.y + toggle_radius),
    toggle_radius - 1.5f, IM_COL32(255, 255, 255, 255), 32);

  return pressed;
}

bool FullscreenUI::EnumChoiceButtonImpl(std::string_view title, std::string_view summary, s32* value_pointer,
                                        const char* (*to_display_name_function)(s32 value, void* opaque), void* opaque,
                                        u32 count, bool enabled)
{
  const bool pressed = MenuButtonWithValue(title, summary, to_display_name_function(*value_pointer, opaque), enabled);

  if (pressed)
  {
    s_state.enum_choice_button_id = ImGui::GetID(IMSTR_START_END(title));
    s_state.enum_choice_button_value = *value_pointer;
    s_state.enum_choice_button_set = false;

    ChoiceDialogOptions options;
    options.reserve(count);
    for (u32 i = 0; i < count; i++)
      options.emplace_back(to_display_name_function(static_cast<s32>(i), opaque),
                           static_cast<u32>(*value_pointer) == i);
    OpenChoiceDialog(title, false, std::move(options), [](s32 index, const std::string& title, bool checked) {
      if (index >= 0)
        s_state.enum_choice_button_value = index;

      s_state.enum_choice_button_set = true;
      CloseCurrentDialog();
    });
  }

  bool changed = false;
  if (s_state.enum_choice_button_set && s_state.enum_choice_button_id == ImGui::GetID(IMSTR_START_END(title)))
  {
    changed = s_state.enum_choice_button_value != *value_pointer;
    if (changed)
      *value_pointer = s_state.enum_choice_button_value;

    s_state.enum_choice_button_id = 0;
    s_state.enum_choice_button_value = 0;
    s_state.enum_choice_button_set = false;
  }

  return changed;
}

bool FullscreenUI::MenuActionButton(std::string_view title, std::string_view summary, std::string_view value,
                                    bool dropdown_icon /* = false */, bool enabled /* = true */)
{
  const SmallString display_value =
    SmallString::from_format("{}  {}", value, dropdown_icon ? ICON_PF_EXPAND_UP_DOWN_LINE : ICON_FA_CHEVRON_RIGHT);
  const float box_padding_x = LayoutScale(15.0f);
  const MenuButtonBounds bb(title, display_value, box_padding_x, summary);

  bool visible, hovered;
  bool pressed = MenuButtonFrame(title, enabled, bb.frame_bb, &visible, &hovered);
  if (!visible)
    return false;

  const DropdownDialog* dropdown = dropdown_icon ? FindDialog<DropdownDialog>(s_state.dropdown_dialog_serial) : nullptr;
  if (!hovered && dropdown && dropdown->GetHiddenTitle() == title)
  {
    ImGui::RenderFrame(bb.frame_bb.Min, bb.frame_bb.Max,
                       ImGui::GetColorU32(DarkerColor(UIStyle.BackgroundColor, UIStyle.IsDarkTheme ? 1.4f : 0.2f)),
                       false, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
  }

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];

  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.title_bb.Min,
                            bb.title_bb.Max, ImGui::GetColorU32(color), title, &bb.title_size, ImVec2(0.0f, 0.0f),
                            bb.title_size.x, &bb.title_bb);

  if (!summary.empty())
  {
    RenderShadowedTextClipped(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, bb.summary_bb.Min,
                              bb.summary_bb.Max, ImGui::GetColorU32(DarkerColor(color)), summary, &bb.summary_size,
                              ImVec2(0.0f, 0.0f), bb.summary_size.x, &bb.summary_bb);
  }

  // Draw lighter background box behind the value text.
  if (!display_value.empty())
  {
    const ImVec4 box_color =
      UIStyle.IsDarkTheme ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.05f : 0.025f) : ImVec4(0.0f, 0.0f, 0.0f, 0.075f);

    ImGui::RenderFrame(bb.value_bb.Min, bb.value_bb.Max, ImGui::GetColorU32(box_color), false,
                       LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));

    RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight,
                              ImVec2(bb.value_bb.Min.x + box_padding_x, bb.value_bb.Min.y),
                              ImVec2(bb.value_bb.Max.x - box_padding_x, bb.value_bb.Max.y), ImGui::GetColorU32(color),
                              display_value, &bb.value_size, ImVec2(1.0f, 0.5f), bb.value_size.x, &bb.value_bb);
  }

  // Store bounding boxes on the dropdown dialog for position calculations when opening.
  if (pressed)
  {
    s_state.dropdown_anchor_value_bb = bb.value_bb;
    s_state.dropdown_anchor_frame_bb = bb.frame_bb;
  }

  return pressed;
}

void FullscreenUI::BeginHorizontalMenuButtons(u32 num_items, float max_item_width /* = 0.0f */,
                                              float x_padding /* = LAYOUT_MENU_BUTTON_Y_PADDING */,
                                              float y_padding /* = LAYOUT_MENU_BUTTON_Y_PADDING */,
                                              float x_spacing /* = LAYOUT_MENU_BUTTON_X_PADDING */,
                                              float x_margin /* = LAYOUT_MENU_WINDOW_X_PADDING */)
{
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, LayoutScale(x_padding, y_padding));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,
                      LayoutScale(UIStyle.MenuBorders ? LAYOUT_FRAME_BORDER_SIZE : 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(x_spacing, 0.0f));

  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const ImGuiStyle& style = ImGui::GetStyle();
  window->DC.LayoutType = ImGuiLayoutType_Horizontal;

  const float available_width = ImGui::GetContentRegionAvail().x;
  const float space_per_item = ImFloor(
    std::max((available_width - LayoutScale(x_margin) - (style.ItemSpacing.x * static_cast<float>(num_items - 1))) /
               static_cast<float>(num_items),
             0.0f));
  s_state.horizontal_menu_button_size = ImVec2(space_per_item, MenuButtonBounds::GetSingleLineHeight(y_padding));
  s_state.horizontal_menu_button_size.x =
    (max_item_width > 0.0f) ?
      std::min(s_state.horizontal_menu_button_size.x, LayoutScale(max_item_width) + (style.FramePadding.x * 2.0f)) :
      s_state.horizontal_menu_button_size.x;

  const float left_padding =
    ImFloor((available_width -
             (((s_state.horizontal_menu_button_size.x + style.ItemSpacing.x) * static_cast<float>(num_items)) -
              style.ItemSpacing.x)) *
            0.5f);
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + left_padding);

  BeginMenuButtonDrawSplit();
}

void FullscreenUI::EndHorizontalMenuButtons(float add_vertical_spacing /*= -1.0f*/)
{
  ImGui::PopStyleVar(4);
  ImGui::GetCurrentWindow()->DC.LayoutType = ImGuiLayoutType_Vertical;

  const float dummy_height = ImGui::GetCurrentWindowRead()->DC.CurrLineSize.y +
                             ((add_vertical_spacing > 0.0f) ? LayoutScale(add_vertical_spacing) : 0.0f);
  ImGui::ItemSize(ImVec2(0.0f, (dummy_height > 0.0f) ? dummy_height : ImGui::GetFontSize()));

  PostDrawMenuButtonFrame();
  EndMenuButtonDrawSplit();
}

bool FullscreenUI::HorizontalMenuButton(std::string_view title, bool enabled /* = true */,
                                        const ImVec2& text_align /* = LAYOUT_CENTER_ALIGN_TEXT */,
                                        ImGuiButtonFlags flags /*= 0 */)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const ImVec2 pos = window->DC.CursorPos;
  const ImVec2& size = s_state.horizontal_menu_button_size;

  ImRect bb(pos, pos + size);

  const ImGuiID id = window->GetID(IMSTR_START_END(title));
  ImGui::ItemSize(size);
  if (enabled)
  {
    if (!ImGui::ItemAdd(bb, id))
      return false;
  }
  else
  {
    if (ImGui::IsClippedEx(bb, id))
      return false;
  }

  // horizontal menu buttons always have frames
  const ImU32 frame_background = ImGui::GetColorU32(
    DarkerColor((window->Flags & ImGuiWindowFlags_Popup) ? UIStyle.PopupBackgroundColor : UIStyle.BackgroundColor));
  SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_BACKGROUND);
  ImGui::RenderFrame(bb.Min, bb.Max, frame_background, false, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
  SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);

  bool pressed;
  if (enabled)
  {
    bool hovered, held;
    pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, flags);
    hovered |= (GImGui->NavInitResult.ID == id);
    if (hovered)
      DrawMenuButtonFrame(bb.Min, bb.Max, held);
  }
  else
  {
    pressed = false;
  }

  const ImGuiStyle& style = ImGui::GetStyle();
  bb.Min += style.FramePadding;
  bb.Max -= style.FramePadding;

  const ImVec4& color = ImGui::GetStyle().Colors[enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled];
  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.Min, bb.Max,
                            ImGui::GetColorU32(color), title, nullptr, text_align, 0.0f, &bb);

  return pressed;
}

void FullscreenUI::BeginNavBar(float x_padding /*= LAYOUT_MENU_BUTTON_X_PADDING*/,
                               float y_padding /*= LAYOUT_MENU_BUTTON_Y_PADDING*/)
{
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, LayoutScale(x_padding, y_padding));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, LayoutScale(LAYOUT_FRAME_BORDER_SIZE));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(1.0f, 0.0f));
  PushPrimaryColor();
  BeginMenuButtonDrawSplit();
}

void FullscreenUI::EndNavBar()
{
  EndMenuButtonDrawSplit();
  PopPrimaryColor();
  ImGui::PopStyleVar(4);
}

void FullscreenUI::NavTitle(std::string_view title)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return;

  const ImVec2 text_size(UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight,
                                                     std::numeric_limits<float>::max(), 0.0f, IMSTR_START_END(title)));
  const ImVec2 pos(window->DC.CursorPos);
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 size = ImVec2(text_size.x, text_size.y + style.FramePadding.y * 2.0f);

  ImGui::ItemSize(
    ImVec2(size.x + style.FrameBorderSize + style.ItemSpacing.x, size.y + style.FrameBorderSize + style.ItemSpacing.y));
  ImGui::SameLine();

  ImRect bb(pos, pos + size);
  if (ImGui::IsClippedEx(bb, 0))
    return;

  bb.Min.y += style.FramePadding.y;
  bb.Max.y -= style.FramePadding.y;

  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.Min, bb.Max,
                            ImGui::GetColorU32(ImGuiCol_Text), title, &text_size, ImVec2(0.0f, 0.0f), 0.0f, &bb);
}

void FullscreenUI::RightAlignNavButtons(u32 num_items)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  const ImGuiStyle& style = ImGui::GetStyle();
  const float total_item_width = style.FramePadding.x * 2.0f + style.FrameBorderSize + style.ItemSpacing.x +
                                 LayoutScale(LAYOUT_LARGE_FONT_SIZE - 1.0f);
  const float margin = total_item_width * static_cast<float>(num_items);
  ImGui::SetCursorPosX(window->InnerClipRect.Max.x - margin - style.FramePadding.x);
}

void FullscreenUI::RightAlignNavButtons(float total_width)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  const ImGuiStyle& style = ImGui::GetStyle();

  ImGui::SetCursorPosX(window->InnerClipRect.Max.x - total_width - style.FramePadding.x);
}

bool FullscreenUI::NavButton(std::string_view title, bool is_active, bool enabled /* = true */,
                             bool show_active_indicator /* = false */)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const ImVec2 text_size(UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight,
                                                     std::numeric_limits<float>::max(), 0.0f, IMSTR_START_END(title)));
  const ImVec2 pos(window->DC.CursorPos);
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 size = ImVec2(LayoutScale(LAYOUT_LARGE_FONT_SIZE - 1.0f) + style.FramePadding.x * 2.0f,
                             text_size.y + style.FramePadding.y * 2.0f);

  ImGui::ItemSize(
    ImVec2(size.x + style.FrameBorderSize + style.ItemSpacing.x, size.y + style.FrameBorderSize + style.ItemSpacing.y));
  ImGui::SameLine();

  ImRect bb(pos, pos + size);
  const ImGuiID id = window->GetID(IMSTR_START_END(title));
  if (enabled)
  {
    // bit contradictory - we don't want this button to be used for *gamepad* navigation, since they're usually
    // activated with the bumpers and/or the back button.
    if (!ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_NoNav | ImGuiItemFlags_NoNavDefaultFocus))
      return false;
  }
  else
  {
    if (ImGui::IsClippedEx(bb, id))
      return false;
  }

  bool pressed;
  if (enabled)
  {
    bool hovered, held;
    pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, ImGuiButtonFlags_NoNavFocus);
    if (hovered || GImGui->NavInitResult.ID == id)
      DrawMenuButtonFrame(bb.Min, bb.Max, held);
  }
  else
  {
    pressed = false;
  }

  if (is_active && enabled && show_active_indicator)
  {
    const ImVec2 indicator_min = ImVec2(bb.Min.x + style.FramePadding.x, bb.Max.y - LayoutScale(4.0f));
    const ImVec2 indicator_max = ImVec2(bb.Max.x - style.FramePadding.x, indicator_min.y + LayoutScale(2.0f));
    ImGui::GetWindowDrawList()->AddRectFilled(indicator_min, indicator_max,
                                              ImGui::GetColorU32(UIStyle.SecondaryStrongColor), LayoutScale(1.0f));
  }

  bb.Min += style.FramePadding;
  bb.Max -= style.FramePadding;

  u32 color;
  if (enabled)
  {
    if (is_active)
      color = ImGui::GetColorU32(ImGuiCol_Text);
    else
      color = ImGui::GetColorU32(DarkerColor(GImGui->Style.Colors[ImGuiCol_Text], UIStyle.IsDarkTheme ? 0.6f : 1.7f));
  }
  else
  {
    color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  }

  RenderShadowedTextClipped(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.Min, bb.Max, color, title,
                            &text_size, ImVec2(0.0f, 0.0f), 0.0f, &bb);

  return pressed;
}

bool FullscreenUI::NavTab(std::string_view title, bool is_active, bool enabled, float width)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const ImVec2 text_size = UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight,
                                                       std::numeric_limits<float>::max(), 0.0f, IMSTR_START_END(title));

  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 pos = window->DC.CursorPos;
  const ImVec2 size = ImVec2(((width < 0.0f) ? text_size.x : width), text_size.y) + (style.FramePadding * 2.0f);

  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
  ImGui::ItemSize(size);
  ImGui::SameLine();
  ImGui::PopStyleVar();

  ImRect bb(pos, pos + size);
  const ImGuiID id = window->GetID(IMSTR_START_END(title));
  if (enabled)
  {
    // bit contradictory - we don't want this button to be used for *gamepad* navigation, since they're usually
    // activated with the bumpers and/or the back button.
    if (!ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_NoNav | ImGuiItemFlags_NoNavDefaultFocus))
      return false;
  }
  else
  {
    if (ImGui::IsClippedEx(bb, id))
      return false;
  }

  bool held;
  bool pressed;
  bool hovered;
  if (enabled)
  {
    pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, ImGuiButtonFlags_NoNavFocus);
    hovered = ((hovered && ShouldHighlightHoveredItem(held)) || GImGui->NavInitResult.ID == id);
  }
  else
  {
    pressed = false;
    held = false;
    hovered = false;
  }

  if (is_active || hovered)
  {
    const ImU32 col = hovered ? ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered, 1.0f) :
                                ImGui::GetColorU32(DarkerColor(style.Colors[ImGuiCol_ButtonHovered]));
    ImGui::RenderFrame(bb.Min, bb.Max, col, true, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
  }

  const ImVec2 pad(std::max((size.x - text_size.x) * 0.5f, 0.0f), std::max((size.y - text_size.y) * 0.5f, 0.0f));
  bb.Min += pad;
  bb.Max -= pad;

  RenderShadowedTextClipped(
    UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.Min, bb.Max,
    ImGui::GetColorU32(enabled ? (is_active ? ImGuiCol_Text : ImGuiCol_TextDisabled) : ImGuiCol_ButtonHovered), title,
    nullptr, ImVec2(0.0f, 0.0f), 0.0f, &bb);

  return pressed;
}

float FullscreenUI::GetPillIconWidth(float height)
{
  return ImFloor(height * 0.6f) + LayoutScale(LAYOUT_ITEM_X_SPACING);
}

bool FullscreenUI::PillButton(ImGuiID id, std::string_view label, float height, u32 bg_color, u32 text_color,
                              u32 border_color, bool* hovered, GPUTexture* icon /* = nullptr */)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const float font_size = UIStyle.MediumFontSize;
  const float icon_width = icon ? GetPillIconWidth(height) : 0.0f;
  const float icon_size = ImFloor(height * 0.6f);
  const ImVec2 size = MeasurePill(label, height, font_size, UIStyle.BoldFontWeight) + ImVec2(icon_width, 0.0f);
  const ImVec2 pos = window->DC.CursorPos;
  const ImRect bb(pos, pos + size);

  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
  ImGui::ItemSize(size);
  ImGui::SameLine();
  ImGui::PopStyleVar();

  // not used for gamepad navigation, these are switched with the bumpers/triggers
  if (!ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_NoNav | ImGuiItemFlags_NoNavDefaultFocus))
    return false;

  bool held;
  const bool pressed =
    ImGui::ButtonBehavior(bb, id, hovered, &held, ImGuiButtonFlags_NoFocus | ImGuiButtonFlags_NoNavFocus);
  *hovered = (*hovered && ShouldHighlightHoveredItem(held));
  if (*hovered && !(bg_color >> IM_COL32_A_SHIFT))
  {
    const ImVec4 hovered_bg = DarkerColor(UIStyle.SurfaceRaisedColor, 1.3f);
    bg_color = ImGui::GetColorU32(held ? DarkerColor(hovered_bg, 1.2f) : hovered_bg);
  }

  ImDrawList* const dl = window->DrawList;
  if (bg_color >> IM_COL32_A_SHIFT)
    dl->AddRectFilled(bb.Min, bb.Max, bg_color, height * 0.5f);
  if (border_color >> IM_COL32_A_SHIFT)
    dl->AddRect(bb.Min, bb.Max, border_color, height * 0.5f, LayoutScale(1.0f));

  const ImVec2 text_size = MeasureText(font_size, UIStyle.BoldFontWeight, label);
  const ImVec2 text_pos = pos + (size - text_size) * 0.5f + ImVec2(icon_width * 0.5f, 0.0f);
  if (icon)
  {
    const ImRect icon_bb = CenterImage(
      ImRectFromExtent(ImVec2(text_pos.x - icon_width, pos.y + (height - icon_size) * 0.5f), icon_size, icon_size),
      icon);
    dl->AddImage(icon, icon_bb.Min, icon_bb.Max);
  }
  dl->AddText(UIStyle.Font, font_size, UIStyle.BoldFontWeight, text_pos, text_color, IMSTR_START_END(label));
  return pressed;
}

float FullscreenUI::MeasureSegment(std::string_view label, bool has_icon /* = false */)
{
  const float height = LayoutScale(SEGMENTED_CONTROL_HEIGHT);
  return MeasurePill(label, height, UIStyle.MediumFontSize, UIStyle.BoldFontWeight).x +
         (has_icon ? GetPillIconWidth(height) : 0.0f);
}

ImVec2 FullscreenUI::GetSegmentedControlFrameSize(float segments_width)
{
  const float padding = LayoutScale(SEGMENTED_CONTROL_PADDING);
  return ImVec2(segments_width + padding * 2.0f, LayoutScale(SEGMENTED_CONTROL_HEIGHT) + padding * 2.0f);
}

void FullscreenUI::BeginSegmentedControl(std::string_view str_id)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const float padding = LayoutScale(SEGMENTED_CONTROL_PADDING);

  // segments go on top of the container, which can only be drawn once its width is known
  window->DrawList->ChannelsSplit(2);
  window->DrawList->ChannelsSetCurrent(1);

  ImGui::PushID(IMSTR_START_END(str_id));
  ImGui::BeginGroup();
  s_state.segmented_control_pos = window->DC.CursorPos;
  s_state.segmented_control_index = 0;
  ImGui::SetCursorScreenPos(window->DC.CursorPos + ImVec2(padding, padding));
}

bool FullscreenUI::Segment(std::string_view label, bool active, GPUTexture* icon /* = nullptr */)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  bool hovered;
  return (PillButton(window->GetID(static_cast<int>(s_state.segmented_control_index++)), label,
                     LayoutScale(SEGMENTED_CONTROL_HEIGHT),
                     active ? ImGui::GetColorU32(UIStyle.BackgroundTextColor) : 0,
                     ImGui::GetColorU32(active ? UIStyle.SurfaceColor : UIStyle.MutedTextColor), 0, &hovered, icon) &&
          !active);
}

void FullscreenUI::EndSegmentedControl()
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const float height = LayoutScale(SEGMENTED_CONTROL_HEIGHT);
  const float padding = LayoutScale(SEGMENTED_CONTROL_PADDING);

  // extend the group over the container's right and bottom padding
  ImGui::Dummy(ImVec2(padding, height + padding));
  ImGui::EndGroup();
  ImGui::SameLine();
  ImGui::PopID();

  window->DrawList->ChannelsSetCurrent(0);
  window->DrawList->AddRectFilled(s_state.segmented_control_pos, ImGui::GetItemRectMax(),
                                  ImGui::GetColorU32(UIStyle.SurfaceRaisedColor), height * 0.5f + padding);
  window->DrawList->ChannelsMerge();
}

bool FullscreenUI::BeginPageHeader(const char* name, const ImVec4& background, bool blur,
                                   float height /* = LAYOUT_PAGE_HEADER_HEIGHT */)
{
  const ImVec2 size = ImVec2(ImGui::GetIO().DisplaySize.x, LayoutScale(height));
  if (!BeginFullscreenWindow(
        ImVec2(), size, name, background, 0.0f, ImVec2(LAYOUT_PAGE_X_PADDING, 0.0f),
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoScrollWithMouse, blur))
  {
    return false;
  }

  // clicking the background focuses the window, but it isn't navigable, so give focus back to the page under it
  // unless one of our items is active (e.g. text input)
  if (ImGuiWindow* const window = ImGui::GetCurrentWindow();
      GImGui->NavWindow == window && GImGui->ActiveIdWindow != window)
  {
    ImGui::FocusTopMostWindowUnderOne(window, window, nullptr, ImGuiFocusRequestFlags_RestoreFocusedChild);
  }

  const ImVec2 pos = ImGui::GetWindowPos();
  ImGui::GetWindowDrawList()->AddLine(ImVec2(pos.x, pos.y + size.y - 1.0f), pos + size - ImVec2(0.0f, 1.0f),
                                      ImGui::GetColorU32(UIStyle.BorderColor), LayoutScale(1.0f));
  return true;
}

bool FullscreenUI::PageHeaderBackButton()
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const float size = LayoutScale(35.0f);
  const ImVec2 pos = ImVec2(window->DC.CursorPos.x, window->Pos.y + ImFloor((window->Size.y - size) * 0.5f));
  const ImRect bb(pos, pos + ImVec2(size, size));
  const ImGuiID id = window->GetID("back");
  ImGui::SetCursorScreenPos(pos);
  ImGui::ItemSize(bb.GetSize());
  if (!ImGui::ItemAdd(bb, id))
    return false;

  bool hovered, held;
  const bool pressed =
    ImGui::ButtonBehavior(bb, id, &hovered, &held, ImGuiButtonFlags_NoFocus | ImGuiButtonFlags_NoNavFocus);
  const ImVec4 hovered_bg = DarkerColor(UIStyle.SurfaceRaisedColor, 1.3f);
  const ImVec4 bg = held ? DarkerColor(hovered_bg, 1.2f) : (hovered ? hovered_bg : UIStyle.SurfaceRaisedColor);
  ImDrawList* const dl = window->DrawList;
  dl->AddCircleFilled(bb.GetCenter(), size * 0.5f, ImGui::GetColorU32(bg), 32);
  RenderShadowedTextClipped(dl, bb.Min, bb.Max, UIStyle.TitleText, ICON_FA_CHEVRON_LEFT, ImVec2(0.5f, 0.5f));

  ImGui::SameLine(0.0f, LayoutScale(14.0f));
  return pressed;
}

void FullscreenUI::PageHeaderTitle(std::string_view title, std::string_view breadcrumb /* = {} */)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  InlineRun run(LayoutScale(10.0f));
  run.Text({UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight, UIStyle.BackgroundTextColor}, title,
           InlineRun::Shrink);
  if (!breadcrumb.empty())
    run.Text(UIStyle.MutedText, breadcrumb, InlineRun::Shrink);
  run.Draw(window->DrawList,
           ImRect(window->DC.CursorPos.x, window->Pos.y, window->WorkRect.Max.x, window->Pos.y + window->Size.y));
  ImGui::ItemSize(ImVec2(run.GetWidth(), 0.0f));
  ImGui::SameLine(0.0f, LayoutScale(16.0f));
}

void FullscreenUI::EndPageHeader()
{
  EndFullscreenWindow();
}

bool FullscreenUI::BeginFloatingNavBar(float x, float y, float items_width,
                                       float font_size /* = UIStyle.LargeFontSize */, float anchor_x /* = 0.0f */,
                                       float anchor_y /* = 0.0f */,
                                       float x_padding /* = LAYOUT_MENU_BUTTON_X_PADDING */,
                                       float y_padding /* = LAYOUT_MENU_BUTTON_Y_PADDING */)
{
  if (ImGui::GetCurrentWindowRead()->SkipItems)
    return false;

  const ImVec2 padding = LayoutScale(x_padding, y_padding);
  const float width = (padding.x * 2.0f) + items_width;
  const float height = (padding.y * 2.0f) + font_size;

  const ImVec2 window_size = ImGui::GetWindowSize();
  ImVec2 local_pos = LayoutScale(x, y);
  if (anchor_x == -1.0f)
    local_pos.x -= width;
  else if (anchor_x == -0.5f)
    local_pos.x -= (width * 0.5f);
  else if (anchor_x == 0.5f)
    local_pos.x = (window_size.x * 0.5f) - (width * 0.5f) - local_pos.x;
  else if (anchor_x == 1.0f)
    local_pos.x = window_size.x - width - local_pos.x;
  if (anchor_y == -1.0f)
    local_pos.y -= height;
  else if (anchor_y == -0.5f)
    local_pos.y -= (height * 0.5f);
  else if (anchor_y == 0.5f)
    local_pos.y = (window_size.y * 0.5f) - (height * 0.5f) - local_pos.y;
  else if (anchor_y == 1.0f)
    local_pos.y = window_size.y - height - local_pos.y;

  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, LayoutScale(x_padding, y_padding));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(1.0f, 0.0f));
  PushPrimaryColor();

  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 nav_pos = ImGui::GetWindowPos() + local_pos;
  const ImVec2 nav_size = ImVec2(items_width, font_size + style.FramePadding.y * 2.0f);
  ImGui::GetWindowDrawList()->AddRectFilled(nav_pos, nav_pos + nav_size,
                                            ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundHighlight, 0.4f)),
                                            LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
  ImGui::SetCursorPos(local_pos);

  return true;
}

void FullscreenUI::EndFloatingNavBar()
{
  PopPrimaryColor();
  ImGui::PopStyleVar(4);
}

float FullscreenUI::CalcFloatingNavBarButtonWidth(std::string_view title, float icon_size /* = UIStyle.LargeFontSize */,
                                                  float font_size /* = UIStyle.LargeFontSize */,
                                                  float font_weight /* = UIStyle.BoldFontWeight */,
                                                  float x_padding /* = LAYOUT_MENU_BUTTON_X_PADDING */)
{
  float text_width;
  if (!title.empty())
  {
    const ImVec2 text_size = UIStyle.Font->CalcTextSizeA(font_size, font_weight, std::numeric_limits<float>::max(),
                                                         0.0f, IMSTR_START_END(title));
    text_width = text_size.x;

    if (icon_size > 0.0f)
    {
      text_width +=
        (UIStyle.Font->CalcTextSizeA(font_size, font_weight, std::numeric_limits<float>::max(), 0.0f, " ").x * 2.0f);
    }
  }
  else
  {
    text_width = 0.0f;
  }

  return icon_size + text_width + (LayoutScale(x_padding) * 2.0f) + /* spacing */ LayoutScale(1.0f);
}

bool FullscreenUI::FloatingNavBarIcon(std::string_view title, ImTextureID image, bool is_active,
                                      float image_size /* = UIStyle.LargeFontSize */,
                                      float font_size /* = UIStyle.LargeFontSize */,
                                      float font_weight /* = UIStyle.BoldFontWeight */, bool enabled /* = true */,
                                      const ImVec2& uv0 /* = ImVec2(0.0f, 0.0f) */,
                                      const ImVec2& uv1 /* = ImVec2(1.0f, 1.0f) */)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const ImVec2 text_size = !title.empty() ?
                             UIStyle.Font->CalcTextSizeA(font_size, font_weight, std::numeric_limits<float>::max(),
                                                         0.0f, IMSTR_START_END(title)) :
                             ImVec2();
  const float text_space_size =
    (!title.empty() && image) ?
      (UIStyle.Font->CalcTextSizeA(font_size, font_weight, std::numeric_limits<float>::max(), 0.0f, " ").x * 2.0f) :
      0.0f;
  const ImVec2 pos(window->DC.CursorPos);
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 size = ImVec2(image_size + text_space_size + text_size.x + style.FramePadding.x * 2.0f,
                             text_size.y + style.FramePadding.y * 2.0f);

  ImGui::ItemSize(
    ImVec2(size.x + style.FrameBorderSize + style.ItemSpacing.x, size.y + style.FrameBorderSize + style.ItemSpacing.y));
  ImGui::SameLine();

  ImRect bb(pos, pos + size);
  const ImGuiID id = window->GetID(IMSTR_START_END(title));
  if (enabled)
  {
    // bit contradictory - we don't want this button to be used for *gamepad* navigation, since they're usually
    // activated with the bumpers and/or the back button.
    if (!ImGui::ItemAdd(bb, id, nullptr, ImGuiItemFlags_NoNav | ImGuiItemFlags_NoNavDefaultFocus))
      return false;
  }
  else
  {
    if (ImGui::IsClippedEx(bb, id))
      return false;
  }

  bool held;
  bool pressed;
  bool hovered;
  if (enabled)
  {
    pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, ImGuiButtonFlags_NoNavFocus);
    hovered = ((hovered && ShouldHighlightHoveredItem(held)) || GImGui->NavInitResult.ID == id);
    if (hovered || is_active)
    {
      // Intentionally no animation here.
      ImU32 col;
      if (is_active)
      {
        if (hovered && !held)
          col = ImGui::GetColorU32(UIStyle.IsDarkTheme ?
                                     DarkerColor(UIStyle.SecondaryColor, 1.2f) :
                                     ImLerp(UIStyle.SecondaryColor, UIStyle.PopupBackgroundColor, 0.25f));
        else
          col = ImGui::GetColorU32(UIStyle.SecondaryColor);
      }
      else
      {
        col = ImGui::GetColorU32((hovered && !held) ? ImGuiCol_ButtonHovered : ImGuiCol_ButtonActive, 1.0f);
      }

      ImGui::RenderFrame(bb.Min, bb.Max, col, false, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));
    }
  }
  else
  {
    pressed = false;
    held = false;
    hovered = false;
  }

  bb.Min += style.FramePadding;
  bb.Max -= style.FramePadding;

  if (image)
  {
    const ImVec2& image_min = bb.Min;
    const ImVec2 image_max = image_min + ImVec2(image_size, image_size);
    ImGui::GetWindowDrawList()->AddImage(image, image_min, image_max, uv0, uv1,
                                         enabled ? IM_COL32_WHITE : ImGui::GetColorU32(ImGuiCol_TextDisabled));
    bb.Min.x = image_max.x + text_space_size;
  }

  RenderShadowedTextClipped(UIStyle.Font, font_size, font_weight, bb.Min, bb.Max,
                            enabled ?
                              ImGui::GetColorU32(is_active ? UIStyle.SecondaryTextColor : UIStyle.PrimaryTextColor) :
                              ImGui::GetColorU32(ImGuiCol_TextDisabled),
                            title, &text_size, ImVec2(0.0f, 0.0f), 0.0f, &bb);

  return pressed;
}

bool FullscreenUI::BeginHorizontalMenu(const char* name, const ImVec2& position, const ImVec2& size,
                                       const ImVec4& bg_color, u32 num_items)
{
  const float item_padding = LayoutScale(LAYOUT_HORIZONTAL_MENU_PADDING);
  const float item_width = LayoutScale(LAYOUT_HORIZONTAL_MENU_ITEM_WIDTH);
  const float item_spacing = LayoutScale(40.0f);
  const float menu_width = static_cast<float>(num_items) * (item_width + item_spacing) - item_spacing;
  const float menu_height = LayoutScale(LAYOUT_HORIZONTAL_MENU_HEIGHT);

  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(item_padding, item_padding));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,
                      LayoutScale(UIStyle.MenuBorders ? LAYOUT_FRAME_BORDER_SIZE : 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(item_spacing, 0.0f));

  // EndHorizontalMenu() is always called, so the split must be started even when hidden.
  if (!BeginFullscreenWindow(position, size, name, bg_color, 0.0f, ImVec2()))
  {
    BeginMenuButtonDrawSplit();
    return false;
  }

  ImGui::SetCursorPos(ImFloor(ImVec2((size.x - menu_width) * 0.5f, (size.y - menu_height) * 0.5f)));

  BeginMenuButtonDrawSplit();
  return true;
}

void FullscreenUI::EndHorizontalMenu()
{
  PostDrawMenuButtonFrame();
  EndMenuButtonDrawSplit();

  ImGui::PopStyleVar(4);
  EndFullscreenWindow(true, true);
}

bool FullscreenUI::HorizontalMenuItem(GPUTexture* icon, std::string_view title, std::string_view description, u32 color)
{
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  if (window->SkipItems)
    return false;

  const ImVec2 pos = window->DC.CursorPos;
  const ImVec2 size = LayoutScale(LAYOUT_HORIZONTAL_MENU_ITEM_WIDTH, LAYOUT_HORIZONTAL_MENU_HEIGHT);
  ImRect bb = ImRect(pos, pos + size);

  const ImGuiID id = window->GetID(IMSTR_START_END(title));
  ImGui::ItemSize(size);
  if (!ImGui::ItemAdd(bb, id))
    return false;

  bool held;
  bool hovered;
  const bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held, 0);
  const bool focused = (hovered || GImGui->NavInitResult.ID == id);
  if (focused)
    DrawMenuButtonFrame(bb.Min, bb.Max, held);

  const ImGuiStyle& style = ImGui::GetStyle();
  bb.Min += style.FramePadding;
  bb.Max -= style.FramePadding;

  const float avail_width = bb.Max.x - bb.Min.x;
  const float icon_size = LayoutScale(LAYOUT_HORIZONTAL_MENU_ITEM_IMAGE_SIZE);
  const ImVec2 icon_pos = bb.Min + ImVec2((avail_width - icon_size) * 0.5f, 0.0f);
  const ImRect icon_box = CenterImage(ImRect(icon_pos, icon_pos + ImVec2(icon_size, icon_size)), icon);

  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddImage(reinterpret_cast<ImTextureID>(icon), icon_box.Min, icon_box.Max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
               color);

  ImFont* const title_font = UIStyle.Font;
  const float title_font_size = UIStyle.LargeFontSize;
  const float title_font_weight = UIStyle.BoldFontWeight;
  const ImVec2 title_size = title_font->CalcTextSizeA(
    title_font_size, title_font_weight, std::numeric_limits<float>::max(), avail_width, IMSTR_START_END(title));
  const ImVec2 title_pos =
    ImVec2(bb.Min.x + (avail_width - title_size.x) * 0.5f, icon_pos.y + icon_size + LayoutScale(18.0f));
  const ImRect title_bb = ImRect(title_pos, title_pos + title_size);

  RenderShadowedTextClipped(title_font, title_font_size, title_font_weight, title_bb.Min, title_bb.Max,
                            ImGui::GetColorU32(ImGui::GetStyle().Colors[ImGuiCol_Text]), title, &title_size,
                            ImVec2(0.0f, 0.0f), avail_width, &title_bb);

  if (!description.empty())
  {
    ImFont* const desc_font = UIStyle.Font;
    const float desc_font_size = UIStyle.MediumFontSize;
    const float desc_font_weight = UIStyle.NormalFontWeight;
    const ImRect desc_bb = ImRect(ImVec2(bb.Min.x, title_bb.Max.y + LayoutScale(10.0f)), bb.Max);
    RenderMultiLineShadowedTextClipped(dl, desc_font, desc_font_size, desc_font_weight, desc_bb.Min, desc_bb.Max,
                                       ImGui::GetColorU32(DarkerColor(ImGui::GetStyle().Colors[ImGuiCol_Text])),
                                       description, ImVec2(0.5f, 0.0f), avail_width, &desc_bb);
  }

  ImGui::SameLine();

  return pressed;
}

bool FullscreenUI::BeginSplitWindow(const ImVec2& position, const ImVec2& size, const char* name,
                                    const ImVec4& background /*= UIStyle.BackgroundColor*/, float rounding /*= 0.0f*/,
                                    const ImVec2& padding /*= ImVec2()*/, ImGuiWindowFlags flags /*= 0*/)
{
  const bool ret = BeginFullscreenWindow(position, size, name, background, rounding, padding, flags);
  BeginInnerSplitWindow();
  return ret;
}

void FullscreenUI::EndSplitWindow()
{
  EndInnerSplitWindow();
  EndFullscreenWindow();
}

void FullscreenUI::BeginInnerSplitWindow()
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  window->DC.LayoutType = ImGuiLayoutType_Horizontal;

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);

  if (!ImGui::IsPopupOpen(0u, ImGuiPopupFlags_AnyPopup))
  {
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true))
    {
      s_state.split_window_focus_change = SplitWindowFocusChange::FocusSidebar;
      QueueResetFocus(FocusResetType::SplitWindowChanged);
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) || ImGui::IsKeyPressed(ImGuiKey_RightArrow, true))
    {
      s_state.split_window_focus_change = SplitWindowFocusChange::FocusContent;
      QueueResetFocus(FocusResetType::SplitWindowChanged);
    }
  }
}

void FullscreenUI::EndInnerSplitWindow()
{
  ImGui::PopStyleVar(4);
}

bool FullscreenUI::BeginSplitWindowSidebar(float sidebar_width /*= 0.2f*/)
{
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                      LayoutScale(LAYOUT_MENU_WINDOW_X_PADDING, LAYOUT_MENU_WINDOW_Y_PADDING));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(LAYOUT_ITEM_X_SPACING, LAYOUT_ITEM_Y_SPACING));
  ImGui::PushStyleColor(ImGuiCol_ChildBg,
                        ModAlpha(DarkerColor(ImGui::GetStyle().Colors[ImGuiCol_WindowBg], 1.75f), 0.25f));

  if (IsFocusResetFromWindowChange())
    ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));

  const float sidebar_width_px = ImFloor(ImGui::GetCurrentWindowRead()->WorkRect.GetWidth() * sidebar_width);
  if (!ImGui::BeginChild("sidebar", ImVec2(sidebar_width_px, 0.0f),
                         ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NoNavCancel))
  {
    // EndSplitWindowSidebar() is always called, and pops the menu button state.
    BeginMenuButtons();
    return false;
  }

  if (ImGui::IsWindowFocused())
  {
    // cancel any pending focus change
    if (s_state.split_window_focus_change == SplitWindowFocusChange::FocusSidebar)
    {
      // don't eat the right keypress
      s_state.split_window_focus_change = SplitWindowFocusChange::None;
      CancelResetFocus();
    }
  }

  BeginMenuButtons();

  // todo: do we need to move this down if our first item is a heading?
  if (s_state.split_window_focus_change == SplitWindowFocusChange::FocusSidebar)
    ResetFocusHere();
  if (ImGui::IsWindowFocused() && GImGui->NavId == 0)
    ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);

  return true;
}

void FullscreenUI::EndSplitWindowSidebar()
{
  EndMenuButtons();

  ImGui::GetWindowDrawList()->ChannelsMerge();
  ImGui::PopStyleColor(1);
  ImGui::PopStyleVar(2);

  SetWindowNavWrapping(false, true);

  ImGui::EndChild();
}

bool FullscreenUI::SplitWindowSidebarItem(std::string_view title, bool active /*= false*/, bool enabled /*= true*/)
{
  if (active)
  {
    SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_BACKGROUND);

    const MenuButtonBounds bb(title, std::string_view(), std::string_view());
    ImGui::GetWindowDrawList()->AddRectFilled(
      bb.frame_bb.Min, bb.frame_bb.Max, ImGui::GetColorU32(DarkerColor(GImGui->Style.Colors[ImGuiCol_WindowBg], 0.6f)),
      LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));

    SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
  }

  return MenuButtonWithoutSummary(title, enabled);
}

void FullscreenUI::SplitWindowSidebarSeparator()
{
  const float line_width = MenuButtonBounds::CalcAvailWidth();

  const float line_thickness = LayoutScale(1.0f);
  const float line_padding = LayoutScale(2.0f);

  const ImVec2 line_start =
    ImGui::GetCurrentWindowRead()->DC.CursorPos + ImVec2(ImGui::GetStyle().FramePadding.x, line_padding);
  const ImVec2 line_end = ImVec2(line_start.x + line_width, line_start.y);
  const u32 color = ImGui::GetColorU32(ImGuiCol_TextDisabled);

  ImGui::GetWindowDrawList()->AddLine(line_start, line_end, color, line_thickness);

  ImGui::Dummy(ImVec2(0.0f, line_padding * 2.0f + line_thickness));
}

bool FullscreenUI::SplitWindowSidebarItem(std::string_view title, std::string_view summary, bool active /*= false*/,
                                          bool enabled /*= true*/)
{
  if (active)
  {
    SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_BACKGROUND);

    const MenuButtonBounds bb(title, std::string_view(), summary);
    ImGui::GetWindowDrawList()->AddRectFilled(
      bb.frame_bb.Min, bb.frame_bb.Max, ImGui::GetColorU32(DarkerColor(GImGui->Style.Colors[ImGuiCol_WindowBg], 0.6f)),
      LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));

    SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
  }

  return MenuButton(title, summary, enabled);
}

bool FullscreenUI::BeginSplitWindowContent(bool background)
{
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                      LayoutScale(LAYOUT_MENU_WINDOW_X_PADDING, LAYOUT_MENU_WINDOW_Y_PADDING));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, LayoutScale(LAYOUT_ITEM_X_SPACING, LAYOUT_ITEM_Y_SPACING));
  ImGui::PushStyleColor(ImGuiCol_ChildBg,
                        ModAlpha(DarkerColor(ImGui::GetStyle().Colors[ImGuiCol_WindowBg], 1.5f), 0.25f));

  if (IsFocusResetFromWindowChange() || s_state.split_window_focus_change == SplitWindowFocusChange::FocusContent)
    ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));

  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const float content_width = window->WorkRect.Max.x - window->DC.CursorPos.x;

  const bool ret = ImGui::BeginChild("content", ImVec2(content_width, 0.0f),
                                     ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NoNavCancel,
                                     background ? 0 : ImGuiWindowFlags_NoBackground);

  if (ImGui::IsWindowFocused())
  {
    // cancel any pending focus change
    if (s_state.split_window_focus_change == SplitWindowFocusChange::FocusContent)
    {
      // don't eat the right keypress
      s_state.split_window_focus_change = SplitWindowFocusChange::None;
      CancelResetFocus();
    }
  }
  else
  {
    if (s_state.split_window_focus_change == SplitWindowFocusChange::FocusContent)
      ResetFocusHere();
  }

  return ret;
}

void FullscreenUI::ResetSplitWindowContentFocusHere()
{
  if (s_state.split_window_focus_change == SplitWindowFocusChange::FocusSidebar ||
      (s_state.split_window_focus_change == SplitWindowFocusChange::None && IsFocusResetQueued()))
  {
    ResetFocusHere();
  }

  if (ImGui::IsWindowFocused() && GImGui->NavId == 0)
    ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);
}

void FullscreenUI::EndSplitWindowContent()
{
  ImGui::PopStyleColor(1);
  ImGui::PopStyleVar(2);

  SetWindowNavWrapping(false, true);

  ImGui::EndChild();
}

bool FullscreenUI::WasSplitWindowChanged()
{
  return (s_state.split_window_focus_change != SplitWindowFocusChange::None);
}

void FullscreenUI::FocusSplitWindowContent()
{
  s_state.split_window_focus_change = SplitWindowFocusChange::FocusContent;
  QueueResetFocus(FocusResetType::SplitContentChanged);
}

bool FullscreenUI::SplitWindowIsNavWindow()
{
  const ImGuiWindow* const nav_window = GImGui->NavWindow;
  const ImGuiWindow* const current_window = ImGui::GetCurrentWindowRead();
  return (nav_window && (nav_window == current_window || nav_window->ParentWindow == current_window));
}

bool FullscreenUI::InputTextWithIcon(const char* str_id, std::string_view icon, const char* hint, char* buf,
                                     size_t buf_size, float width, float font_size, float font_weight,
                                     ImGuiInputTextFlags flags /* = 0 */,
                                     ImGuiInputTextCallback callback /* = nullptr */, void* user_data /* = nullptr */)
{
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 icon_size =
    UIStyle.Font->CalcTextSizeA(font_size, font_weight, std::numeric_limits<float>::max(), 0.0f, IMSTR_START_END(icon));
  const float& icon_spacing = ImCeil(font_size * 0.5f);

  const ImVec2 box_min = ImGui::GetCursorScreenPos();
  const ImVec2 box_max = box_min + ImVec2(width, font_size + style.FramePadding.y * 2.0f);

  ImGuiWindow* const win = ImGui::GetCurrentWindow();
  ImDrawList* const dl = win->DrawList;
  const bool is_active = (GImGui->NavId == win->GetID(str_id));
  const u32 color = ImGui::GetColorU32(style.Colors[is_active ? ImGuiCol_ButtonHovered : ImGuiCol_Button]);
  DrawMenuButtonFrameAtOnCurrentLayer(box_min, box_max, color, is_active, false);

  dl->AddText(UIStyle.Font, font_size, font_weight, box_min + style.FramePadding, ImGui::GetColorU32(ImGuiCol_Text),
              IMSTR_START_END(icon));

  ImGui::SetCursorScreenPos(ImVec2(box_min.x + style.FramePadding.x + icon_size.x + icon_spacing, box_min.y));
  ImGui::SetNextItemWidth(width - style.FramePadding.x * 2.0f - icon_size.x - icon_spacing);

  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, style.FramePadding.y));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
  ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
  ImGui::PushFont(UIStyle.Font, font_size, font_weight);

  const bool result = ImGui::InputTextWithHint(str_id, hint, buf, buf_size, flags, callback, user_data);
  bool on_screen_keyboard_confirmed = false;
  if (!(flags & ImGuiInputTextFlags_ReadOnly))
    on_screen_keyboard_confirmed = HandleOnScreenKeyboard();

  ImGui::PopFont();
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(3);

  return (result || (on_screen_keyboard_confirmed && (flags & ImGuiInputTextFlags_EnterReturnsTrue)));
}

bool FullscreenUI::InputTextWithSuffix(const char* str_id, std::string_view suffix, char* buf, size_t buf_size,
                                       ImGuiInputTextFlags flags /* = 0 */,
                                       ImGuiInputTextCallback callback /* = nullptr */, void* user_data /* = nullptr */)
{
  ImGuiWindow* const window = ImGui::GetCurrentWindow();
  const ImGuiID id = window->GetID(str_id);
  const bool result = ImGui::InputText(str_id, buf, buf_size, flags, callback, user_data);

  if (suffix.empty())
    return result;

  const ImGuiStyle& style = ImGui::GetStyle();
  const float scroll_x =
    (GImGui->ActiveId == id && GImGui->InputTextState.ID == id) ? GImGui->InputTextState.Scroll.x : 0.0f;
  const ImVec2 suffix_pos =
    ImGui::GetItemRectMin() + style.FramePadding + ImVec2(ImGui::CalcTextSize(buf).x - scroll_x, 0.0f);

  ImDrawList* const draw_list = window->DrawList;
  draw_list->PushClipRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), true);
  draw_list->AddText(suffix_pos, ImGui::GetColorU32(ImGuiCol_Text), IMSTR_START_END(suffix));
  draw_list->PopClipRect();

  return result;
}

FullscreenUI::PopupDialog::PopupDialog() : m_serial(++s_state.last_dialog_serial)
{
}

FullscreenUI::PopupDialog::~PopupDialog() = default;

void FullscreenUI::PopupDialog::StartClose()
{
  if (!IsOpen() || m_state == State::Closing || m_state == State::ClosingTrigger)
    return;

  // Closing the ImGui popup would also close the popups of the dialogs above it, cancelling them. This happens when an
  // async task closes its dialog while another is open on top, so wait until they have gone, see BeginRender().
  m_close_when_top = !IsTopDialog(this);
  if (m_close_when_top)
    return;

  m_state = State::Closing;
  m_animation_time_remaining = UIStyle.Animations ? CLOSE_TIME : 0.0f;
}

void FullscreenUI::PopupDialog::ClearState()
{
  m_state = State::Inactive;
  m_title = {};
  m_close_when_top = false;
}

void FullscreenUI::PopupDialog::SetTitleAndOpen(std::string title, bool user_closeable /* = true */)
{
  DebugAssert(!title.empty());
  m_title = std::move(title);
  m_user_closeable = user_closeable;
  m_close_when_top = false;
  m_animation_time_remaining = UIStyle.Animations ? OPEN_TIME : 0.0f;

  if (m_state == State::Inactive)
  {
    // inactive -> active
    m_state = State::OpeningTrigger;
  }
  else
  {
    // we need to close under the old name, and reopen under the new
    m_state = State::Reopening;
  }
}

void FullscreenUI::PopupDialog::CloseImmediately()
{
  if (!IsOpen())
    return;

  if (!GImGui->BeginPopupStack.empty() && GImGui->BeginPopupStack.back().Window == ImGui::GetCurrentWindowRead())
  {
    ImGui::CloseCurrentPopup();
    ClearState();
    QueueResetFocus(FocusResetType::PopupClosed);
  }
  else
  {
    // have  to defer it
    m_state = State::ClosingTrigger;
  }
}

bool FullscreenUI::PopupDialog::BeginRender(float scaled_window_padding /* = LayoutScale(20.0f) */,
                                            float scaled_window_rounding /* = LayoutScale(20.0f) */,
                                            const ImVec2& scaled_window_size /* = ImVec2(0.0f, 0.0f) */,
                                            const ImVec2* position /* = nullptr */, const ImVec2* pivot /* = nullptr */)
{
  DebugAssert(IsOpen());

  if (m_close_when_top && IsTopDialog(this))
    StartClose();

  // ImGui identifies windows by name, so stacked dialogs with the same title would share a window and its IDs. Include
  // the stack depth in the name, since open dialogs are always at different depths. The depth rather than the serial,
  // so that dialogs opened one after another reuse their window, since ImGui never frees them.
  SmallString window_name;
  if (s_state.drawing_dialog_index != NO_DRAWING_DIALOG &&
      s_state.dialog_stack[s_state.drawing_dialog_index].get() == this)
  {
    window_name.format("{}##{}", m_title, s_state.drawing_dialog_index);
  }
  else
  {
    window_name = m_title;
  }

  // reopening is messy...
  if (m_state == State::Reopening) [[unlikely]]
  {
    // open under the new name, imgui will clear the old one for us
    m_state = State::OpeningTrigger;
  }

  if (m_state == State::OpeningTrigger)
  {
    // need to have the openpopup at the correct level
    m_state = State::Opening;
    ImGui::OpenPopup(window_name.c_str());
    QueueResetFocus(FocusResetType::PopupOpened);

    // hackity hack to disable imgui's background fade animation
    GImGui->DimBgRatio = UIStyle.Animations ? GImGui->DimBgRatio : 1.0f;
  }

  // check for animation completion
  ImVec2 pos_offset = ImVec2(0.0f, 0.0f);
  float alpha = 1.0f;
  if (m_state >= State::OpeningTrigger)
  {
    m_animation_time_remaining -= ImGui::GetIO().DeltaTime;
    if (m_animation_time_remaining <= 0.0f)
    {
      m_animation_time_remaining = 0.0f;
      if (m_state == State::Opening)
      {
        m_state = State::Open;
      }
      else
      {
        m_state = State::ClosingTrigger;
        alpha = 0.0f;
      }
    }
    else
    {
      // inhibit menu animation while opening, otherwise it jitters
      ResetMenuButtonFrame();

      if (m_state == State::Opening)
      {
        const float fract = m_animation_time_remaining / OPEN_TIME;
        alpha = 1.0f - fract;
        pos_offset.y = LayoutScale(50.0f) * Easing::InExpo(fract) * (m_reverse_animation ? -1.0f : 1.0f);
      }
      else
      {
        const float fract = m_animation_time_remaining / CLOSE_TIME;
        alpha = fract;
        pos_offset.y = LayoutScale(20.0f) * (1.0f - fract) * (m_reverse_animation ? -1.0f : 1.0f);
      }
    }
  }

  ImGui::PushFont(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, scaled_window_rounding);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled_window_padding, scaled_window_padding));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, LayoutScale(10.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                      LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING, LAYOUT_MENU_BUTTON_Y_PADDING));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_PopupBg, ModAlpha(UIStyle.PopupBackgroundColor, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Button, DarkerColor(UIStyle.PopupBackgroundColor, 1.2f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, DarkerColor(UIStyle.PopupHighlight, 1.2f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, UIStyle.PopupHighlight);
  ImGui::PushStyleColor(ImGuiCol_FrameBg, UIStyle.PopupFrameBackgroundColor);
  ImGui::PushStyleColor(ImGuiCol_TitleBg, UIStyle.PrimaryDarkColor);
  ImGui::PushStyleColor(ImGuiCol_TitleBgActive, UIStyle.PrimaryColor);
  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.PrimaryTextColor);

  if (position)
    ImGui::SetNextWindowPos(*position + pos_offset, ImGuiCond_Always, pivot ? *pivot : ImVec2(0.0f, 0.0f));
  else
    ImGui::SetNextWindowPos((ImGui::GetIO().DisplaySize - LayoutScale(0.0f, LAYOUT_FOOTER_HEIGHT)) * 0.5f + pos_offset,
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(scaled_window_size);

  // Based on BeginPopupModal(), because we need to control is_open smooth closing.
  const bool popup_open =
    ImGui::IsPopupOpen(ImGui::GetCurrentWindowRead()->GetID(IMSTR_START_END(window_name)), ImGuiPopupFlags_None);
  const bool has_title = !m_title.starts_with("##");
  const ImGuiWindowFlags window_flags = ImGuiWindowFlags_Popup | ImGuiWindowFlags_Modal | ImGuiWindowFlags_NoCollapse |
                                        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                        (has_title ? 0 : ImGuiWindowFlags_NoTitleBar) |
                                        // ignore input while fading out, a second activation would find the
                                        // dialog's callback already consumed
                                        ((m_state == State::Closing) ? ImGuiWindowFlags_NoInputs : 0);
  bool is_open = true;
  if (popup_open &&
      !ImGui::Begin(window_name.c_str(), (has_title && m_user_closeable) ? &is_open : nullptr, window_flags))
    is_open = false;

  if (popup_open && !is_open && m_state != State::ClosingTrigger)
  {
    StartClose();
  }
  else if (!popup_open || m_state == State::ClosingTrigger)
  {
    if (popup_open)
    {
      // hackity hack to disable imgui's background fade animation
      GImGui->DimBgRatio = UIStyle.Animations ? GImGui->DimBgRatio : 0.0f;
      ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }

    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(6);
    ImGui::PopFont();
    QueueResetFocus(FocusResetType::PopupClosed);

    // NoInputs while closing hides the nav cursor, which blocks activation until it's moved
    ForceKeyNavEnabled();
    return false;
  }

  // don't draw unreadable text
  ImGui::PopStyleColor(1);
  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.BackgroundTextColor);
  ImGui::PopFont();
  ImGui::PushFont(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.NormalFontWeight);

  if (IsTopDialog(this) && WantsToCloseMenu())
    StartClose();

  return true;
}

void FullscreenUI::PopupDialog::EndRender()
{
  // Draw the next dialog in the stack as a child popup of this one, otherwise opening it would close this one.
  // Closing this popup would also close the dialogs above it, so dialogs pushed while this one is closing are not drawn
  // until it has gone. This lets it finish its animation and deliver its callback (e.g. a cancelled confirmation that
  // resumes emulation) rather than being dropped, and a callback that closes its own dialog can still open another.
  if (IsInteractable() && s_state.drawing_dialog_index != NO_DRAWING_DIALOG &&
      s_state.dialog_stack[s_state.drawing_dialog_index].get() == this)
  {
    DrawDialogStack(s_state.drawing_dialog_index + 1);
  }

  ImGui::EndPopup();
  ImGui::PopStyleColor(8);
  ImGui::PopStyleVar(6);
  ImGui::PopFont();
}

FullscreenUI::FileSelectorDialog::FileSelectorDialog() = default;

FullscreenUI::FileSelectorDialog::~FileSelectorDialog() = default;

void FullscreenUI::FileSelectorDialog::Open(std::string_view title, FileSelectorCallback callback,
                                            FileSelectorFilters filters, std::string initial_directory)
{
  if (initial_directory.empty() || !FileSystem::DirectoryExists(initial_directory.c_str()))
    initial_directory = FileSystem::GetWorkingDirectory();

  SetTitleAndOpen(fmt::format("{}##file_selector_dialog", title));
  m_callback = std::move(callback);
  m_filters = std::move(filters);
  SetDirectory(std::move(initial_directory));
}

void FullscreenUI::FileSelectorDialog::ClearState()
{
  PopupDialog::ClearState();
  m_callback = {};
  m_filters = {};
  m_directory_changed = false;
}

FullscreenUI::FileSelectorDialog::Item::Item(std::string display_name_, std::string full_path_, bool is_file_)
  : display_name(std::move(display_name_)), full_path(std::move(full_path_)), is_file(is_file_)
{
}

void FullscreenUI::FileSelectorDialog::PopulateItems()
{
  m_items.clear();
  m_first_item_is_parent_directory = false;

  if (m_current_directory.empty())
  {
    for (std::string& root_path : FileSystem::GetRootDirectoryList())
    {
      std::string label = fmt::format(ICON_EMOJI_FILE_FOLDER " {}", root_path);
      m_items.emplace_back(std::move(label), std::move(root_path), false);
    }
  }
  else
  {
    FileSystem::FindResultsArray results;
    FileSystem::FindFiles(m_current_directory.c_str(), "*",
                          FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_FOLDERS | FILESYSTEM_FIND_HIDDEN_FILES |
                            FILESYSTEM_FIND_RELATIVE_PATHS | FILESYSTEM_FIND_SORT_BY_NAME,
                          &results);

    // Ensure we only go back to the root list once we've gone up from the root of that drive.
    std::string parent_path;
    std::string::size_type sep_pos = m_current_directory.rfind(FS_OSPATH_SEPARATOR_CHARACTER);
    if (sep_pos != std::string::npos && sep_pos != (m_current_directory.size() - 1))
    {
      parent_path = Path::Canonicalize(m_current_directory.substr(0, sep_pos));

      // Ensure that the root directory has a trailing backslash.
      if (parent_path.find(FS_OSPATH_SEPARATOR_CHARACTER) == std::string::npos)
        parent_path.push_back(FS_OSPATH_SEPARATOR_CHARACTER);
    }

    m_items.emplace_back(fmt::format(ICON_EMOJI_ARROW_UP " {}", FSUI_VSTR("Parent Directory")), std::move(parent_path),
                         false);
    m_first_item_is_parent_directory = true;

    for (const FILESYSTEM_FIND_DATA& fd : results)
    {
      std::string full_path = Path::Combine(m_current_directory, fd.FileName);

      if (fd.Attributes & FILESYSTEM_FILE_ATTRIBUTE_DIRECTORY)
      {
        std::string title = fmt::format(ICON_EMOJI_FILE_FOLDER " {}", fd.FileName);
        m_items.emplace_back(std::move(title), std::move(full_path), false);
      }
      else
      {
        if (!m_filters.empty() && std::none_of(m_filters.begin(), m_filters.end(), [&fd](const std::string& filter) {
              return StringUtil::WildcardMatch(fd.FileName.c_str(), filter.c_str(), false);
            }))
        {
          continue;
        }

        std::string title = fmt::format(ICON_EMOJI_PAGE_FACING_UP " {}", fd.FileName);
        m_items.emplace_back(std::move(title), std::move(full_path), true);
      }
    }
  }
}

void FullscreenUI::FileSelectorDialog::SetDirectory(std::string dir)
{
  // Ensure at least one slash always exists.
  while (!dir.empty() && dir.back() == FS_OSPATH_SEPARATOR_CHARACTER &&
         dir.find(FS_OSPATH_SEPARATOR_CHARACTER) != (dir.size() - 1))
  {
    dir.pop_back();
  }

  m_current_directory = std::move(dir);
  m_directory_changed = true;
  PopulateItems();
}

void FullscreenUI::FileSelectorDialog::Draw()
{
  if (!IsOpen())
    return;

  if (!BeginRender(LayoutScale(10.0f), LayoutScale(20.0f), LayoutScale(1000.0f, 650.0f)))
  {
    FileSelectorCallback callback = std::move(m_callback);
    ClearState();
    if (callback)
      callback(std::string());
    return;
  }

  if (m_directory_changed)
  {
    m_directory_changed = false;
    ImGui::SetScrollY(0.0f);
    QueueResetFocus(FocusResetType::Other);
  }

  ResetFocusHere();
  BeginMenuButtons();

  Item* selected = nullptr;

  if (!m_current_directory.empty())
    MenuButtonWithoutSummary(SmallString::from_format(ICON_FA_FOLDER_OPEN " {}", m_current_directory), false);

  for (Item& item : m_items)
  {
    if (MenuButtonWithoutSummary(item.display_name))
      selected = &item;
  }

  EndMenuButtons();

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_XBOX_DPAD_UP_DOWN, FSUI_VSTR("Change Selection")),
                                       std::make_pair(ICON_PF_BUTTON_Y, FSUI_VSTR("Parent Directory")),
                                       std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Cancel"))});
  }
  else
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_ARROW_UP ICON_PF_ARROW_DOWN, FSUI_VSTR("Change Selection")),
                 std::make_pair(ICON_PF_BACKSPACE, FSUI_VSTR("Parent Directory")),
                 std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")), std::make_pair(ICON_PF_ESC, FSUI_VSTR("Cancel"))});
  }

  EndRender();

  if (selected)
  {
    if (selected->is_file)
    {
      std::string path = std::exchange(selected->full_path, std::string());
      FileSelectorCallback callback = std::exchange(m_callback, FileSelectorCallback());
      StartClose();
      callback(std::move(path));
    }
    else
    {
      BeginTransition(DEFAULT_TRANSITION_TIME,
                      [this, dir = std::move(selected->full_path)]() mutable { SetDirectory(std::move(dir)); });
    }
  }
  else
  {
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false) || ImGui::IsKeyPressed(ImGuiKey_NavGamepadContextMenu, false))
    {
      if (!m_items.empty() && m_first_item_is_parent_directory)
      {
        BeginTransition(DEFAULT_TRANSITION_TIME,
                        [this, dir = std::move(m_items.front().full_path)]() mutable { SetDirectory(std::move(dir)); });
      }
    }
  }
}

void FullscreenUI::OpenFileSelector(std::string_view title, FileSelectorFilters filters, std::string initial_directory,
                                    FileSelectorCallback callback)
{
  PushDialog<FileSelectorDialog>()->Open(title, std::move(callback), std::move(filters), std::move(initial_directory));
}

FullscreenUI::DirectorySelectorDialog::DirectorySelectorDialog() = default;

FullscreenUI::DirectorySelectorDialog::~DirectorySelectorDialog() = default;

void FullscreenUI::DirectorySelectorDialog::Open(std::string_view title, DirectorySelectorCallback callback,
                                                 std::string initial_directory, std::string default_directory)
{
  if (initial_directory.empty() || !FileSystem::DirectoryExists(initial_directory.c_str()))
    initial_directory = FileSystem::GetWorkingDirectory();

  SetTitleAndOpen(fmt::format("{}##file_selector_dialog", title));
  m_default_directory = std::move(default_directory);
  m_callback = std::move(callback);
  SetDirectory(std::move(initial_directory));
}

void FullscreenUI::DirectorySelectorDialog::ClearState()
{
  PopupDialog::ClearState();
  m_callback = {};
  m_default_directory = {};
  m_directory_changed = false;
}

FullscreenUI::DirectorySelectorDialog::Item::Item(std::string display_name_, std::string full_path_, bool is_file_)
  : display_name(std::move(display_name_)), full_path(std::move(full_path_)), is_file(is_file_)
{
}

void FullscreenUI::DirectorySelectorDialog::PopulateItems()
{
  m_items.clear();
  m_first_item_is_parent_directory = false;

  if (m_current_directory.empty())
  {
    for (std::string& root_path : FileSystem::GetRootDirectoryList())
    {
      std::string label = fmt::format(ICON_EMOJI_FILE_FOLDER " {}", root_path);
      m_items.emplace_back(std::move(label), std::move(root_path), false);
    }
  }
  else
  {
    FileSystem::FindResultsArray results;
    FileSystem::FindFiles(m_current_directory.c_str(), "*",
                          FILESYSTEM_FIND_FOLDERS | FILESYSTEM_FIND_HIDDEN_FILES | FILESYSTEM_FIND_RELATIVE_PATHS |
                            FILESYSTEM_FIND_SORT_BY_NAME,
                          &results);

    // Ensure we only go back to the root list once we've gone up from the root of that drive.
    std::string parent_path;
    std::string::size_type sep_pos = m_current_directory.rfind(FS_OSPATH_SEPARATOR_CHARACTER);
    if (sep_pos != std::string::npos && sep_pos != (m_current_directory.size() - 1))
    {
      parent_path = Path::Canonicalize(m_current_directory.substr(0, sep_pos));

      // Ensure that the root directory has a trailing backslash.
      if (parent_path.find(FS_OSPATH_SEPARATOR_CHARACTER) == std::string::npos)
        parent_path.push_back(FS_OSPATH_SEPARATOR_CHARACTER);
    }

    m_items.emplace_back(fmt::format(ICON_EMOJI_ARROW_UP " {}", FSUI_VSTR("Parent Directory")), std::move(parent_path),
                         false);
    m_first_item_is_parent_directory = true;

    for (const FILESYSTEM_FIND_DATA& fd : results)
    {
      std::string full_path = Path::Combine(m_current_directory, fd.FileName);
      std::string title = fmt::format(ICON_EMOJI_FILE_FOLDER " {}", fd.FileName);
      m_items.emplace_back(std::move(title), std::move(full_path), false);
    }
  }
}

void FullscreenUI::DirectorySelectorDialog::SetDirectory(std::string dir)
{
  // Ensure at least one slash always exists.
  while (!dir.empty() && dir.back() == FS_OSPATH_SEPARATOR_CHARACTER &&
         dir.find(FS_OSPATH_SEPARATOR_CHARACTER) != (dir.size() - 1))
  {
    dir.pop_back();
  }

  m_current_directory = std::move(dir);
  m_directory_changed = true;
  PopulateItems();
}

void FullscreenUI::DirectorySelectorDialog::Draw()
{
  if (!IsOpen())
    return;

  if (!BeginRender(LayoutScale(10.0f), LayoutScale(20.0f), LayoutScale(1000.0f, 650.0f)))
  {
    DirectorySelectorCallback callback = std::move(m_callback);
    ClearState();
    if (callback)
      callback(std::string());
    return;
  }

  if (m_directory_changed)
  {
    m_directory_changed = false;
    ImGui::SetScrollY(0.0f);
    QueueResetFocus(FocusResetType::Other);
  }

  ResetFocusHere();
  BeginMenuButtons();

  Item* selected = nullptr;
  std::string selected_directory;

  if (!m_current_directory.empty())
  {
    MenuButtonWithoutSummary(SmallString::from_format(ICON_FA_FOLDER_OPEN " {}", m_current_directory), false);

    if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_EMOJI_CHECKMARK_BUTTON, "Use This Directory")))
      selected_directory = m_current_directory;
  }

  if (!m_default_directory.empty())
  {
    if (MenuButtonWithoutSummary(FSUI_ICONVSTR(ICON_EMOJI_REFRESH, "Reset To Default")))
      selected_directory = m_default_directory;
  }

  bool needs_separator =
    (!m_current_directory.empty() || !m_default_directory.empty() || m_first_item_is_parent_directory);
  for (size_t i = 0; i < m_items.size(); i++)
  {
    if (needs_separator && (i > 0 || !m_first_item_is_parent_directory))
    {
      needs_separator = false;
      MenuSeparator();
    }

    Item& item = m_items[i];
    if (MenuButtonWithoutSummary(item.display_name))
      selected = &item;
  }

  EndMenuButtons();

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_XBOX_DPAD_UP_DOWN, FSUI_VSTR("Change Selection")),
                                       std::make_pair(ICON_PF_BUTTON_Y, FSUI_VSTR("Parent Directory")),
                                       std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Cancel"))});
  }
  else
  {
    SetFullscreenFooterText(
      std::array{std::make_pair(ICON_PF_ARROW_UP ICON_PF_ARROW_DOWN, FSUI_VSTR("Change Selection")),
                 std::make_pair(ICON_PF_BACKSPACE, FSUI_VSTR("Parent Directory")),
                 std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")), std::make_pair(ICON_PF_ESC, FSUI_VSTR("Cancel"))});
  }

  EndRender();

  if (selected)
  {
    BeginTransition(DEFAULT_TRANSITION_TIME,
                    [this, dir = std::move(selected->full_path)]() mutable { SetDirectory(std::move(dir)); });
  }
  else if (!selected_directory.empty())
  {
    DirectorySelectorCallback callback = std::exchange(m_callback, DirectorySelectorCallback());
    StartClose();
    callback(std::move(selected_directory));
  }
  else
  {
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false) || ImGui::IsKeyPressed(ImGuiKey_NavGamepadContextMenu, false))
    {
      if (!m_items.empty() && m_first_item_is_parent_directory)
      {
        BeginTransition(DEFAULT_TRANSITION_TIME,
                        [this, dir = std::move(m_items.front().full_path)]() mutable { SetDirectory(std::move(dir)); });
      }
    }
  }
}

void FullscreenUI::OpenDirectorySelector(std::string_view title, std::string initial_directory,
                                         std::string default_directory, DirectorySelectorCallback callback)
{
  PushDialog<DirectorySelectorDialog>()->Open(title, std::move(callback), std::move(initial_directory),
                                              std::move(default_directory));
}

FullscreenUI::ChoiceDialog::ChoiceDialog() = default;

FullscreenUI::ChoiceDialog::~ChoiceDialog() = default;

void FullscreenUI::ChoiceDialog::Open(std::string_view title, ChoiceDialogOptions options,
                                      ChoiceDialogCallback callback, bool checkable)
{
  SetTitleAndOpen(fmt::format("{}##choice_dialog", title));
  m_options = std::move(options);
  m_callback = std::move(callback);
  m_checkable = checkable;
}

void FullscreenUI::ChoiceDialog::ClearState()
{
  PopupDialog::ClearState();
  m_options = {};
  m_callback = {};
  m_checkable = false;
}

void FullscreenUI::ChoiceDialog::Draw()
{
  if (!IsOpen())
    return;

  const float width = LayoutScale(600.0f);
  const float window_y_padding = LayoutScale(10.0f);
  const float title_height = UIStyle.LargeFontSize + (LayoutScale(LAYOUT_MENU_BUTTON_Y_PADDING) * 2.0f);

  // assume single item line height for precalculation
  const float item_spacing = LayoutScale(LAYOUT_MENU_BUTTON_SPACING);
  const float item_height = MenuButtonBounds::GetSingleLineHeight() + item_spacing;
  const float height = title_height +
                       ((item_height * static_cast<float>(std::min<size_t>(9, m_options.size()))) - item_spacing) +
                       (window_y_padding * 2.0f);

  if (!BeginRender(window_y_padding, LayoutScale(20.0f), ImVec2(width, height)))
  {
    ChoiceDialogCallback callback = std::move(m_callback);
    ClearState();
    if (callback)
      callback(-1, std::string(), false);
    return;
  }

  s32 choice = -1;

  if (m_checkable)
  {
    BeginMenuButtons();
    ResetFocusHere();

    for (s32 i = 0; i < static_cast<s32>(m_options.size()); i++)
    {
      auto& option = m_options[i];

      const SmallString title =
        SmallString::from_format("{0} {1}", option.second ? ICON_FA_SQUARE_CHECK : ICON_FA_SQUARE, option.first);
      bool visible;
      if (MenuButtonWithVisibilityQuery(TinyString::from_format("item{}", i), title, {}, {}, &visible))
      {
        choice = i;
        option.second = !option.second;
      }
    }

    EndMenuButtons();
  }
  else
  {
    // frame padding is needed for MenuButtonBounds()
    BeginMenuButtons(0, 0.0f, LAYOUT_MENU_BUTTON_X_PADDING, LAYOUT_MENU_BUTTON_Y_PADDING, 0.0f,
                     LAYOUT_MENU_BUTTON_SPACING);

    ResetFocusHere();

    const bool appearing = ImGui::IsWindowAppearing();

    for (s32 i = 0; i < static_cast<s32>(m_options.size()); i++)
    {
      auto& option = m_options[i];

      if (option.second)
      {
        SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_BACKGROUND);

        const MenuButtonBounds bb(option.first, ImVec2(), {});
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::RenderFrame(pos, pos + bb.frame_bb.GetSize(),
                           ImGui::GetColorU32(DarkerColor(UIStyle.PopupBackgroundColor, 0.6f)), false,
                           LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));

        SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
      }

      bool visible;
      if (MenuButtonWithVisibilityQuery(TinyString::from_format("item{}", i), option.first, {},
                                        option.second ? ICON_FA_CHECK ""sv : std::string_view(), &visible))
      {
        choice = i;
        for (s32 j = 0; j < static_cast<s32>(m_options.size()); j++)
          m_options[j].second = (j == i);
      }

      if (option.second && appearing)
      {
        ImGui::SetItemDefaultFocus();
        ImGui::SetScrollHereY(0.5f);
      }
    }

    EndMenuButtons();
  }

  SetStandardSelectionFooterText(false);

  EndRender();

  if (choice >= 0)
  {
    // immediately close dialog when selecting, save the callback doing it. have to take a copy in this instance,
    // because the callback may open another dialog, and we don't want to close that one. checkable dialogs stay
    // open, so the callback has to be kept for the next toggle.
    const auto selected = m_options[choice];
    ChoiceDialogCallback callback = std::exchange(m_callback, ChoiceDialogCallback());
    if (!m_checkable)
      StartClose();
    callback(choice, selected.first, selected.second);
    if (m_checkable && !m_callback)
      m_callback = std::move(callback);
  }
}

void FullscreenUI::OpenChoiceDialog(std::string_view title, bool checkable, ChoiceDialogOptions options,
                                    ChoiceDialogCallback callback)
{
  PushDialog<ChoiceDialog>()->Open(title, std::move(options), std::move(callback), checkable);
}

FullscreenUI::DropdownDialog::DropdownDialog() = default;

FullscreenUI::DropdownDialog::~DropdownDialog() = default;

std::string_view FullscreenUI::DropdownDialog::GetHiddenTitle() const
{
  const size_t chop_length = 18; // length of "##dropdown_dialog_"
  if (m_title.length() < chop_length) [[unlikely]]
    return {};

  return std::string_view(m_title).substr(chop_length);
}

void FullscreenUI::DropdownDialog::Open(std::string_view hidden_title, DropdownDialogOptions options,
                                        DropdownDialogCallback callback, float min_width)
{
  m_options = std::move(options);
  m_callback = std::move(callback);

  // Measure the widest option label to determine popup width.
  const float box_padding_x = LayoutScale(20.0f);
  const float item_x_padding = LayoutScale(LAYOUT_MENU_BUTTON_X_PADDING);
  float max_label_width = 0.0f;
  for (const auto& [option, checked] : m_options)
  {
    const float label_width =
      UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f, IMSTR_START_END(option))
        .x;
    if (checked)
    {
      const float check_icon_width =
        UIStyle.Font->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f, ICON_FA_CHECK).x;
      const float value_gap = LayoutScale(16.0f);
      max_label_width = std::max(max_label_width, label_width + value_gap + check_icon_width);
    }
    else
    {
      max_label_width = std::max(max_label_width, label_width);
    }
  }

  const ImVec2 display_size = ImGui::GetIO().DisplaySize;
  const float content_width = max_label_width + (item_x_padding * 2.0f) + (box_padding_x * 2.0f);
  const float max_width = display_size.x * 0.5f;
  const float popup_width = std::min(
    std::max({content_width, LayoutScale(min_width), m_value_bb.GetWidth() + (box_padding_x * 2.0f)}), max_width);

  const float item_spacing = LayoutScale(LAYOUT_MENU_BUTTON_SPACING);
  const float item_height = MenuButtonBounds::GetSingleLineHeight() + item_spacing;
  const float popup_padding = LayoutScale(10.0f);
  const u32 num_items = static_cast<u32>(m_options.size());
  const float max_height = display_size.y * 0.5f;
  const float popup_height =
    std::min((item_height * static_cast<float>(std::min<u32>(num_items, 9))) - item_spacing + (popup_padding * 2.0f),
             max_height);

  m_popup_size = ImVec2(popup_width, popup_height);

  // Clamp horizontal position so the popup stays on screen with edge padding.
  const float screen_margin = LayoutScale(30.0f);
  float pos_x = m_value_bb.Min.x - box_padding_x;
  if (pos_x + popup_width > display_size.x - screen_margin)
    pos_x = display_size.x - popup_width - screen_margin;
  pos_x = std::max(pos_x, screen_margin);

  // Position popup on top of the triggering menu button; flip above if insufficient space below.
  const float space_below = display_size.y - LayoutScale(LAYOUT_FOOTER_HEIGHT) - m_frame_bb.Min.y;
  if (space_below >= popup_height)
  {
    m_anchor_pos = ImVec2(pos_x, m_frame_bb.Min.y);
    m_anchor_pivot = ImVec2(0.0f, 0.0f);
    m_reverse_animation = true;
  }
  else
  {
    m_anchor_pos = ImVec2(pos_x, m_frame_bb.Max.y);
    m_anchor_pivot = ImVec2(0.0f, 1.0f);
    m_reverse_animation = false;
  }

  SetTitleAndOpen(fmt::format("##dropdown_dialog_{}", hidden_title));
}

void FullscreenUI::DropdownDialog::ClearState()
{
  PopupDialog::ClearState();
  m_options = {};
  m_callback = {};
  m_value_bb = ImRect();
  m_frame_bb = ImRect();
  m_anchor_pos = ImVec2(0.0f, 0.0f);
  m_anchor_pivot = ImVec2(0.0f, 0.0f);
  m_popup_size = ImVec2(0.0f, 0.0f);
}

void FullscreenUI::DropdownDialog::SetAnchorBounds(const ImRect& value_bb, const ImRect& frame_bb)
{
  m_value_bb = value_bb;
  m_frame_bb = frame_bb;
}

void FullscreenUI::DropdownDialog::Draw()
{
  if (!IsOpen())
    return;

  const float window_y_padding = LayoutScale(10.0f);

  if (!BeginRender(window_y_padding, LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING), m_popup_size, &m_anchor_pos,
                   &m_anchor_pivot))
  {
    DropdownDialogCallback callback = std::move(m_callback);
    ClearState();
    if (callback)
      callback(-1, std::string());
    return;
  }

  s32 choice = -1;

  BeginMenuButtons(0, 0.0f, LAYOUT_MENU_BUTTON_X_PADDING, LAYOUT_MENU_BUTTON_Y_PADDING, 0.0f,
                   LAYOUT_MENU_BUTTON_SPACING);
  ResetFocusHere();

  const bool appearing = ImGui::IsWindowAppearing();

  for (s32 i = 0; i < static_cast<s32>(m_options.size()); i++)
  {
    auto& option = m_options[i];

    if (option.second)
    {
      SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_BACKGROUND);

      const MenuButtonBounds bb(option.first, ImVec2(), {});
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      ImGui::RenderFrame(pos, pos + bb.frame_bb.GetSize(),
                         ImGui::GetColorU32(DarkerColor(UIStyle.PopupBackgroundColor, 0.6f)), false,
                         LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));

      SetMenuButtonSplitLayer(MENU_BUTTON_SPLIT_LAYER_FOREGROUND);
    }

    bool visible;
    if (MenuButtonWithVisibilityQuery(TinyString::from_format("item{}", i), option.first, {},
                                      option.second ? ICON_FA_CHECK ""sv : std::string_view(), &visible))
    {
      choice = i;
      for (s32 j = 0; j < static_cast<s32>(m_options.size()); j++)
        m_options[j].second = (j == i);
    }

    if (option.second && appearing)
    {
      ImGui::SetItemDefaultFocus();
      ImGui::SetScrollHereY(0.5f);
    }
  }

  EndMenuButtons();
  SetStandardSelectionFooterText(false);
  EndRender();

  if (choice >= 0)
  {
    const auto selected = m_options[choice];
    DropdownDialogCallback callback = std::exchange(m_callback, DropdownDialogCallback());
    StartClose();
    callback(choice, selected.first);
  }
}

void FullscreenUI::OpenDropdownDialog(std::string_view hidden_title, DropdownDialogOptions options,
                                      DropdownDialogCallback callback, float min_width /* = 0.0f */)
{
  DropdownDialog* const dialog = PushDialog<DropdownDialog>();
  dialog->SetAnchorBounds(s_state.dropdown_anchor_value_bb, s_state.dropdown_anchor_frame_bb);
  dialog->Open(hidden_title, std::move(options), std::move(callback), min_width);
  s_state.dropdown_dialog_serial = dialog->GetSerial();
}

void FullscreenUI::OpenInputStringDialog(std::string_view title, std::string message, std::string caption,
                                         std::string ok_button_text, std::string initial_value,
                                         InputStringDialogCallback callback)
{
  PushDialog<InputStringDialog>()->Open(title, std::move(message), std::move(caption), std::move(ok_button_text),
                                        std::move(initial_value), std::move(callback));
  QueueResetFocus(FocusResetType::PopupOpened);
}

FullscreenUI::InputStringDialog::InputStringDialog() = default;

FullscreenUI::InputStringDialog::~InputStringDialog() = default;

void FullscreenUI::InputStringDialog::Open(std::string_view title, std::string message, std::string caption,
                                           std::string ok_button_text, std::string initial_value,
                                           InputStringDialogCallback callback)
{
  SetTitleAndOpen(fmt::format("{}##input_string_dialog", title));
  m_message = std::move(message);
  m_caption = std::move(caption);
  m_ok_text = std::move(ok_button_text);
  m_text = std::move(initial_value);
  m_callback = std::move(callback);
}

void FullscreenUI::InputStringDialog::ClearState()
{
  PopupDialog::ClearState();
  m_message = {};
  m_caption = {};
  m_ok_text = {};
  m_text = {};
  m_callback = {};
}

void FullscreenUI::InputStringDialog::Draw()
{
  if (!IsOpen())
    return;

  if (!BeginRender(LayoutScale(20.0f), LayoutScale(20.0f), LayoutScale(700.0f, 0.0f)))
  {
    InputStringDialogCallback cb = std::move(m_callback);
    ClearState();
    if (cb)
      cb(std::string());
    return;
  }

  ResetFocusHere();
  ImGui::TextWrapped("%s", m_message.c_str());

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  if (!m_caption.empty())
  {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(IMSTR_START_END(m_caption));
    ImGui::SameLine(0.0f, LayoutScale(10.0f));
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
  }
  else
  {
    ImGui::SetNextItemWidth(ImGui::GetCurrentWindow()->WorkRect.GetWidth());
  }
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));
  ImGui::InputText("##input", &m_text);
  HandleOnScreenKeyboard();
  ImGui::PopStyleVar();

  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(10.0f));

  const bool ok_enabled = !m_text.empty();

  BeginHorizontalMenuButtons(2, 200.0f);

  if (HorizontalMenuButton(m_ok_text, ok_enabled) && ok_enabled)
  {
    // have to move out in case they open another dialog in the callback
    InputStringDialogCallback cb = std::exchange(m_callback, InputStringDialogCallback());
    std::string text = std::exchange(m_text, std::string());
    StartClose();
    cb(std::move(text));
  }

  if (HorizontalMenuButton(FSUI_ICONVSTR(ICON_FA_XMARK, "Cancel")))
    StartClose();

  EndHorizontalMenuButtons();

  if (IsGamepadInputSource())
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_KEYBOARD, FSUI_VSTR("Enter Value")),
                                       std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Cancel"))});
  }
  else
  {
    SetFullscreenFooterText(std::array{std::make_pair(ICON_PF_KEYBOARD, FSUI_VSTR("Enter Value")),
                                       std::make_pair(ICON_PF_ENTER, FSUI_VSTR("Select")),
                                       std::make_pair(ICON_PF_ESC, FSUI_VSTR("Cancel"))});
  }

  EndRender();
}

FullscreenUI::MessageDialog::MessageDialog() = default;

FullscreenUI::MessageDialog::~MessageDialog() = default;

void FullscreenUI::MessageDialog::Open(std::string icon, std::string_view title, std::string message,
                                       CallbackVariant callback, std::string first_button_text,
                                       std::string second_button_text, std::string third_button_text)
{
  SetTitleAndOpen(fmt::format("{}##message_dialog", title));
  m_icon = std::move(icon);
  m_message = std::move(message);
  m_callback = std::move(callback);
  m_buttons[0] = std::move(first_button_text);
  m_buttons[1] = std::move(second_button_text);
  m_buttons[2] = std::move(third_button_text);
}

void FullscreenUI::MessageDialog::ClearState()
{
  PopupDialog::ClearState();
  m_message = {};
  m_buttons = {};
  m_callback = {};
}

void FullscreenUI::MessageDialog::Draw()
{
  if (!IsOpen())
    return;

  if (!BeginRender(LayoutScale(20.0f), LayoutScale(20.0f), LayoutScale(700.0f, 0.0f)))
  {
    CallbackVariant cb = std::move(m_callback);
    ClearState();
    InvokeCallback(cb, std::nullopt);
    return;
  }

  std::optional<s32> result;

  if (!m_icon.empty())
  {
    const ImVec2 icon_size = LayoutScale(52.0f, 52.0f);
    if (Path::IsAbsolute(m_icon))
    {
      ImGui::Image(GetCachedTexture(m_icon, icon_size), icon_size);
    }
    else
    {
      ImGui::PushFont(nullptr, LayoutScale(52.0f), 0.0f);
      ImGui::TextUnformatted(IMSTR_START_END(m_icon));
      ImGui::PopFont();
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + LayoutScale(10.0f));
  }

  ImGui::TextWrapped("%s", m_message.c_str());
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + LayoutScale(25.0f));

  ResetFocusHere();

  // use vertical buttons for long text
  if (!m_buttons[0].empty() && StringUtil::GetUTF8CharacterCount(m_buttons[0]) >= 15)
  {
    BeginMenuButtons();

    for (s32 button_index = 0; button_index < static_cast<s32>(m_buttons.size()); button_index++)
    {
      if (!m_buttons[button_index].empty() &&
          MenuButtonWithoutSummary(m_buttons[button_index], true, LAYOUT_CENTER_ALIGN_TEXT))
      {
        result = button_index;
      }
    }
    EndMenuButtons();
  }
  else
  {
    BeginHorizontalMenuButtons(
      static_cast<u32>(std::ranges::count_if(m_buttons, [](const std::string& str) { return !str.empty(); })), 200.0f);

    for (s32 button_index = 0; button_index < static_cast<s32>(m_buttons.size()); button_index++)
    {
      if (!m_buttons[button_index].empty() &&
          HorizontalMenuButton(m_buttons[button_index], true, LAYOUT_CENTER_ALIGN_TEXT))
      {
        result = button_index;
      }
    }

    EndHorizontalMenuButtons();
  }

  SetStandardSelectionFooterText(false);

  EndRender();

  if (result.has_value())
  {
    // have to move out in case they open another dialog in the callback
    StartClose();
    CallbackVariant cb = std::exchange(m_callback, CallbackVariant());
    InvokeCallback(cb, result);
  }
}

void FullscreenUI::MessageDialog::InvokeCallback(CallbackVariant& cb, std::optional<s32> choice)
{
  if (std::holds_alternative<InfoMessageDialogCallback>(cb))
  {
    InfoMessageDialogCallback& func = std::get<InfoMessageDialogCallback>(cb);
    if (func)
      func();
  }
  else if (std::holds_alternative<ConfirmMessageDialogCallback>(cb))
  {
    ConfirmMessageDialogCallback& func = std::get<ConfirmMessageDialogCallback>(cb);
    if (func)
      func(choice.value_or(1) == 0);
  }
}

void FullscreenUI::OpenConfirmMessageDialog(std::string icon, std::string_view title, std::string message,
                                            ConfirmMessageDialogCallback callback, std::string yes_button_text,
                                            std::string no_button_text)
{
  PushDialog<MessageDialog>()->Open(std::move(icon), std::move(title), std::move(message), std::move(callback),
                                    std::move(yes_button_text), std::move(no_button_text), std::string());
}

void FullscreenUI::OpenInfoMessageDialog(std::string icon, std::string_view title, std::string message,
                                         InfoMessageDialogCallback callback, std::string button_text)
{
  PushDialog<MessageDialog>()->Open(std::move(icon), std::move(title), std::move(message), std::move(callback),
                                    std::move(button_text), std::string(), std::string());
}

void FullscreenUI::OpenMessageDialog(std::string icon, std::string_view title, std::string message,
                                     MessageDialogCallback callback, std::string first_button_text,
                                     std::string second_button_text, std::string third_button_text)
{
  PushDialog<MessageDialog>()->Open(std::move(icon), std::move(title), std::move(message), std::move(callback),
                                    std::move(first_button_text), std::move(second_button_text),
                                    std::move(third_button_text));
}

FullscreenUI::ProgressDialog::ProgressDialog() = default;
FullscreenUI::ProgressDialog::~ProgressDialog()
{
  // Closing the dialog by any means, e.g. the close button or back, cancels the worker. Otherwise only the cancel
  // button would, and the task would carry on in the background with no UI. When the worker finishes normally, it has
  // already destroyed its callback, so this has no effect.
  if (m_shared_state)
    m_shared_state->cancelled.store(true, std::memory_order_release);
}

void FullscreenUI::ProgressDialog::Draw()
{
  if (!IsOpen())
    return;

  const float window_padding = LayoutScale(20.0f);

  if (!BeginRender(window_padding, window_padding, ImVec2(m_width, 0.0f)))
  {
    m_status_text = {};
    m_last_frac = 0.0f;
    m_animation_start_frac = 0.0f;
    m_animation_target_frac = 0.0f;
    m_animation_time = 0.0f;
    ClearState();
    return;
  }

  const float spacing = LayoutScale(5.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, LayoutScale(6.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, spacing));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, DarkerColor(UIStyle.PopupBackgroundColor));
  ImGui::PushStyleColor(ImGuiCol_Text, UIStyle.BackgroundTextColor);
  ImGui::PushStyleColor(ImGuiCol_PlotHistogram, UIStyle.SecondaryColor);

  const bool has_progress = (m_progress_range > 0);
  const float content_width = ImGui::GetContentRegionAvail().x;
  float wrap_width = content_width;
  if (has_progress)
  {
    // reserve space for text
    TinyString text;
    text.format("{}/{}", m_progress_value, m_progress_range);

    const ImVec2 text_width = UIStyle.Font->CalcTextSizeA(UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight, FLT_MAX,
                                                          0.0f, IMSTR_START_END(text));
    const ImVec2 screen_pos = ImGui::GetCursorScreenPos();
    const ImVec2 text_pos = ImVec2(screen_pos.x + wrap_width - text_width.x, screen_pos.y);
    ImGui::GetWindowDrawList()->AddText(UIStyle.Font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight, text_pos,
                                        ImGui::GetColorU32(ImGuiCol_Text), IMSTR_START_END(text));
    wrap_width -= text_width.x + LayoutScale(15.0f);
  }

  if (!m_status_text.empty())
  {
    ImGui::PushFont(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.NormalFontWeight);
    FullscreenUI::TextAlignedMultiLine(0.0f, IMSTR_START_END(m_status_text), wrap_width);
    ImGui::PopFont();
  }
  else if (has_progress)
  {
    // reserve space for the missing status text
    ImGui::Dummy(ImVec2(0.0f, UIStyle.LargeFontSize + spacing));
  }

  const float bar_height = LayoutScale(20.0f);

  float frac;
  if (has_progress)
  {
    const float max_frac = (static_cast<float>(m_progress_value) / static_cast<float>(m_progress_range));
    if (max_frac != m_animation_target_frac)
    {
      if (max_frac > m_last_frac)
      {
        m_animation_start_frac = m_last_frac;
        m_animation_target_frac = max_frac;
        m_animation_time = 0.0f;
      }
      else
      {
        m_last_frac = max_frac;
        m_animation_start_frac = max_frac;
        m_animation_target_frac = max_frac;
        m_animation_time = 0.0f;
      }
    }

    if (m_last_frac != m_animation_target_frac)
    {
      m_animation_time = std::min(m_animation_time + ImGui::GetIO().DeltaTime, PROGRESS_BAR_ANIMATION_TIME);
      if (m_animation_time == PROGRESS_BAR_ANIMATION_TIME)
      {
        m_last_frac = m_animation_target_frac;
      }
      else
      {
        const float animation_frac = Easing::OutExpo(m_animation_time / PROGRESS_BAR_ANIMATION_TIME);
        m_last_frac = m_animation_start_frac + ((m_animation_target_frac - m_animation_start_frac) * animation_frac);
      }
    }
    frac = m_last_frac;
  }
  else
  {
    frac = static_cast<float>(-ImGui::GetTime());
  }
  ImGui::ProgressBar(frac, ImVec2(content_width, bar_height), "");

  ImGui::Dummy(ImVec2(0.0f, LayoutScale(5.0f)));

  ImGui::PopStyleColor(3);
  ImGui::PopStyleVar(2);

  if (m_cancellable)
  {
    BeginHorizontalMenuButtons(1, 150.0f);
    if (HorizontalMenuButton(FSUI_ICONSTR(ICON_FA_SQUARE_XMARK, "Cancel"),
                             !m_shared_state->cancelled.load(std::memory_order_relaxed)))
    {
      m_shared_state->cancelled.store(true, std::memory_order_release);
    }

    EndHorizontalMenuButtons();
  }

  EndRender();
}

std::unique_ptr<ProgressCallbackWithPrompt> FullscreenUI::ProgressDialog::Open(std::string title,
                                                                               float window_unscaled_width)
{
  SetTitleAndOpen(std::move(title));
  m_width = LayoutScale(window_unscaled_width);
  m_shared_state = std::make_shared<SharedState>();
  return std::make_unique<ProgressCallbackImpl>(GetSerial(), m_shared_state);
}

FullscreenUI::ProgressDialog::PromptReply::~PromptReply()
{
  if (!state)
    return;

  state->prompt_waiting.clear(std::memory_order_release);
  state->prompt_waiting.notify_one();
}

FullscreenUI::ProgressDialog::ProgressCallbackImpl::ProgressCallbackImpl(u32 dialog_serial,
                                                                         std::shared_ptr<SharedState> shared_state)
  : m_shared_state(std::move(shared_state)), m_dialog_serial(dialog_serial)
{
}

FullscreenUI::ProgressDialog::ProgressCallbackImpl::~ProgressCallbackImpl()
{
  const auto close_cb = [serial = m_dialog_serial]() {
    if (ProgressDialog* const dialog = FindDialog<ProgressDialog>(serial))
      dialog->StartClose();
  };
  if (VideoThread::IsOnThread())
  {
    close_cb();
    return;
  }

  Host::RunOnCoreThread([close_cb]() { VideoThread::RunOnThread(close_cb); });
}

void FullscreenUI::ProgressDialog::ProgressCallbackImpl::StateChanged(StateChange changed)
{
  if (changed & STATE_CHANGE_STATUS_TEXT)
  {
    Host::RunOnCoreThread(
      [serial = m_dialog_serial, text = m_status_text, range = m_progress_range, value = m_progress_value]() mutable {
        VideoThread::RunOnThread([serial, text = std::move(text), range, value]() mutable {
          ProgressDialog* const dialog = FindDialog<ProgressDialog>(serial);
          if (!dialog)
            return;

          dialog->m_progress_range = range;
          dialog->m_progress_value = value;
          dialog->m_status_text = std::move(text);
        });
      });
  }
  else if (changed & STATE_CHANGE_PROGRESS)
  {
    Host::RunOnCoreThread([serial = m_dialog_serial, range = m_progress_range, value = m_progress_value]() {
      VideoThread::RunOnThread([serial, range, value]() {
        ProgressDialog* const dialog = FindDialog<ProgressDialog>(serial);
        if (!dialog)
          return;

        dialog->m_progress_range = range;
        dialog->m_progress_value = value;
      });
    });
  }

  if (changed & STATE_CHANGE_CANCELLABLE)
  {
    Host::RunOnCoreThread([serial = m_dialog_serial, cancellable = m_cancellable]() {
      VideoThread::RunOnThread([serial, cancellable]() {
        if (ProgressDialog* const dialog = FindDialog<ProgressDialog>(serial))
          dialog->m_cancellable = cancellable;
      });
    });
  }
}

bool FullscreenUI::ProgressDialog::ProgressCallbackImpl::IsCancelled() const
{
  return m_shared_state->cancelled.load(std::memory_order_acquire);
}

std::string FullscreenUI::ProgressDialog::ProgressCallbackImpl::GetIconString(PromptIcon icon)
{
  switch (icon)
  {
    case PromptIcon::Error:
      return ICON_EMOJI_NO_ENTRY_SIGN;
    case PromptIcon::Warning:
      return ICON_EMOJI_WARNING;
    case PromptIcon::Question:
      return ICON_EMOJI_QUESTION_MARK;
    case PromptIcon::Information:
    default:
      return ICON_EMOJI_INFORMATION;
  }
}

void FullscreenUI::ProgressDialog::ProgressCallbackImpl::AlertPrompt(PromptIcon icon, std::string_view message)
{
  m_shared_state->prompt_waiting.test_and_set(std::memory_order_release);

  Host::RunOnCoreThread(
    [serial = m_dialog_serial, reply = PromptReply(m_shared_state), message = std::string(message), icon]() mutable {
      VideoThread::RunOnThread([serial, reply = std::move(reply), message = std::move(message), icon]() mutable {
        // reply is released when it goes out of scope, if the dialog has gone away
        ProgressDialog* const dialog = FindDialog<ProgressDialog>(serial);
        if (!dialog)
          return;

        // stacked on top of the progress dialog, which stays open underneath
        OpenInfoMessageDialog(GetIconString(icon), dialog->GetTitle(), std::move(message),
                              [reply = std::move(reply)]() {});
      });
    });

  m_shared_state->prompt_waiting.wait(true, std::memory_order_acquire);
}

bool FullscreenUI::ProgressDialog::ProgressCallbackImpl::ConfirmPrompt(PromptIcon icon, std::string_view message,
                                                                       std::string_view yes_text /* =  */,
                                                                       std::string_view no_text /* = */)
{
  m_shared_state->prompt_result.store(false, std::memory_order_relaxed);
  m_shared_state->prompt_waiting.test_and_set(std::memory_order_release);

  Host::RunOnCoreThread([serial = m_dialog_serial, reply = PromptReply(m_shared_state), message = std::string(message),
                         yes_text = std::string(yes_text), no_text = std::string(no_text), icon]() mutable {
    VideoThread::RunOnThread([serial, reply = std::move(reply), message = std::move(message),
                              yes_text = std::move(yes_text), no_text = std::move(no_text), icon]() mutable {
      ProgressDialog* const dialog = FindDialog<ProgressDialog>(serial);
      if (!dialog)
        return;

      if (yes_text.empty())
        yes_text = FSUI_ICONSTR(ICON_FA_CHECK, "Yes");
      if (no_text.empty())
        no_text = FSUI_ICONSTR(ICON_FA_XMARK, "No");

      OpenConfirmMessageDialog(GetIconString(icon), dialog->GetTitle(), std::move(message),
                               [reply = std::move(reply)](bool result) {
                                 reply.state->prompt_result.store(result, std::memory_order_relaxed);
                               });
    });
  });

  m_shared_state->prompt_waiting.wait(true, std::memory_order_acquire);
  return m_shared_state->prompt_result.load(std::memory_order_relaxed);
}

std::unique_ptr<ProgressCallbackWithPrompt> FullscreenUI::OpenModalProgressDialog(std::string title,
                                                                                  float window_unscaled_width)
{
  return PushDialog<ProgressDialog>()->Open(std::move(title), window_unscaled_width);
}

bool FullscreenUI::AreAnyWidgetsDialogOpen()
{
  return (s_state.on_screen_keyboard.open || s_state.fixed_popup_dialog.IsOpen() ||
          std::ranges::any_of(s_state.dialog_stack, [](const auto& dialog) { return dialog->IsOpen(); }));
}

bool FullscreenUI::AreAnyWidgetsDialogInteractable()
{
  return ((s_state.on_screen_keyboard.open && !s_state.on_screen_keyboard.closing) ||
          s_state.fixed_popup_dialog.IsInteractable() ||
          std::ranges::any_of(s_state.dialog_stack, [](const auto& dialog) { return dialog->IsInteractable(); }));
}

FullscreenUI::PopupDialog* FullscreenUI::PushDialog(std::unique_ptr<PopupDialog> dialog)
{
  return s_state.dialog_stack.emplace_back(std::move(dialog)).get();
}

FullscreenUI::PopupDialog* FullscreenUI::FindDialog(u32 serial)
{
  for (const std::unique_ptr<PopupDialog>& dialog : s_state.dialog_stack)
  {
    if (dialog->GetSerial() == serial)
      return dialog->IsOpen() ? dialog.get() : nullptr;
  }

  return nullptr;
}

void FullscreenUI::DrawDialogStack(size_t index)
{
  if (index >= s_state.dialog_stack.size())
    return;

  const size_t parent_index = std::exchange(s_state.drawing_dialog_index, index);
  s_state.dialog_stack[index]->Draw();
  s_state.drawing_dialog_index = parent_index;
}

bool FullscreenUI::IsTopDialog(const PopupDialog* dialog)
{
  // Dialogs that are not on the stack (e.g. fixed popups) are only on top when nothing is stacked.
  return (s_state.dialog_stack.empty() || s_state.dialog_stack.back().get() == dialog);
}

ImGuiID FullscreenUI::GetBackgroundProgressID(std::string_view str_id)
{
  return ImHashStr(str_id.data(), str_id.length());
}

void FullscreenUI::OpenBackgroundProgressDialog(std::string_view str_id, std::string message, s32 min, s32 max,
                                                s32 value)
{
  const ImGuiID id = GetBackgroundProgressID(str_id);

  std::unique_lock lock(s_state.shared_state_mutex);
  const bool was_active = AreAnyNotificationsActive();

#if defined(_DEBUG) || defined(_DEVEL)
  for (const BackgroundProgressDialogData& data : s_state.background_progress_dialogs)
  {
    DebugAssert(data.id != id);
  }
#endif

  BackgroundProgressDialogData data;
  data.id = id;
  data.message = std::move(message);
  data.min = min;
  data.max = max;
  data.value = value;
  s_state.background_progress_dialogs.push_back(std::move(data));

  if (!was_active)
    UpdateNotificationsRunIdle();
}

void FullscreenUI::UpdateBackgroundProgressDialog(std::string_view str_id, std::string message, s32 min, s32 max,
                                                  s32 value)
{
  const ImGuiID id = GetBackgroundProgressID(str_id);

  std::unique_lock lock(s_state.shared_state_mutex);

  for (BackgroundProgressDialogData& data : s_state.background_progress_dialogs)
  {
    if (data.id == id)
    {
      data.message = std::move(message);
      data.min = min;
      data.max = max;
      data.value = value;
      return;
    }
  }

  Panic("Updating unknown progress entry.");
}

void FullscreenUI::CloseBackgroundProgressDialog(std::string_view str_id)
{
  const ImGuiID id = GetBackgroundProgressID(str_id);

  const std::unique_lock lock(s_state.shared_state_mutex);

  for (auto it = s_state.background_progress_dialogs.begin(); it != s_state.background_progress_dialogs.end(); ++it)
  {
    if (it->id == id)
    {
      s_state.background_progress_dialogs.erase(it);
      return;
    }
  }

  Panic("Closing unknown progress entry.");
}

bool FullscreenUI::IsBackgroundProgressDialogOpen(std::string_view str_id)
{
  const ImGuiID id = GetBackgroundProgressID(str_id);

  std::unique_lock lock(s_state.shared_state_mutex);

  for (auto it = s_state.background_progress_dialogs.begin(); it != s_state.background_progress_dialogs.end(); ++it)
  {
    if (it->id == id)
      return true;
  }

  return false;
}

void FullscreenUI::DrawBackgroundProgressDialogs(float& current_y)
{
  if (s_state.background_progress_dialogs.empty())
    return;

  const float window_width = LayoutScale(500.0f);
  const float window_height = LayoutScale(75.0f);
  const float window_pos_x = (ImGui::GetIO().DisplaySize.x - window_width) * 0.5f;
  const float window_spacing = LayoutScale(10.0f);

  ImDrawList* const dl = ImGuiManager::GetOverlayDrawList();

  for (const BackgroundProgressDialogData& data : s_state.background_progress_dialogs)
  {
    const float window_pos_y = current_y - window_height;

    dl->AddRectFilled(ImVec2(window_pos_x, window_pos_y),
                      ImVec2(window_pos_x + window_width, window_pos_y + window_height),
                      IM_COL32(0x11, 0x11, 0x11, 200), LayoutScale(10.0f));

    ImVec2 pos(window_pos_x + LayoutScale(10.0f), window_pos_y + LayoutScale(10.0f));
    dl->AddText(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, pos, IM_COL32(255, 255, 255, 255),
                IMSTR_START_END(data.message), 0.0f);
    pos.y += UIStyle.MediumFontSize + LayoutScale(10.0f);

    const ImVec2 box_end(pos.x + window_width - LayoutScale(10.0f * 2.0f), pos.y + LayoutScale(25.0f));
    dl->AddRectFilled(pos, box_end, ImGui::GetColorU32(UIStyle.PrimaryDarkColor));

    if (data.min != data.max)
    {
      const float fraction = static_cast<float>(data.value - data.min) / static_cast<float>(data.max - data.min);
      dl->AddRectFilled(pos, ImVec2(pos.x + fraction * (box_end.x - pos.x), box_end.y),
                        ImGui::GetColorU32(UIStyle.SecondaryColor));

      TinyString text = TinyString::from_format("{}%", static_cast<int>(std::round(fraction * 100.0f)));
      const ImVec2 text_size = UIStyle.Font->CalcTextSizeA(UIStyle.MediumFontSize, UIStyle.NormalFontWeight, FLT_MAX,
                                                           0.0f, IMSTR_START_END(text));
      const ImVec2 text_pos(pos.x + ((box_end.x - pos.x) / 2.0f) - (text_size.x / 2.0f),
                            pos.y + ((box_end.y - pos.y) / 2.0f) - (text_size.y / 2.0f));
      dl->AddText(UIStyle.Font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight, text_pos,
                  ImGui::GetColorU32(UIStyle.PrimaryTextColor), IMSTR_START_END(text));
    }
    else
    {
      // indeterminate, so draw a scrolling bar
      const float bar_width = LayoutScale(30.0f);
      const float fraction = static_cast<float>(std::fmod(ImGui::GetTime(), 2.0) * 0.5);
      const ImVec2 bar_start(pos.x + ImLerp(0.0f, box_end.x - pos.x + bar_width, fraction) - bar_width, pos.y);
      const ImVec2 bar_end(std::min(bar_start.x + bar_width, box_end.x), pos.y + LayoutScale(25.0f));
      dl->AddRectFilled(ImClamp(bar_start, pos, box_end), ImClamp(bar_end, pos, box_end),
                        ImGui::GetColorU32(UIStyle.SecondaryColor));
    }

    current_y = current_y - window_height - window_spacing;
  }
}

FullscreenUI::BackgroundProgressCallback::BackgroundProgressCallback(std::string name)
  : ProgressCallback(), m_name(std::move(name))
{
  OpenBackgroundProgressDialog(m_name.c_str(), "", 0, 100, 0);
}

FullscreenUI::BackgroundProgressCallback::~BackgroundProgressCallback()
{
  CloseBackgroundProgressDialog(m_name.c_str());
}

void FullscreenUI::BackgroundProgressCallback::StateChanged(StateChange changed)
{
  const int percent =
    static_cast<int>((static_cast<float>(m_progress_value) / static_cast<float>(m_progress_range)) * 100.0f);
  if (percent == m_last_progress_percent && !(changed & STATE_CHANGE_STATUS_TEXT))
    return;

  m_last_progress_percent = percent;
  UpdateBackgroundProgressDialog(m_name, m_status_text, 0, 100, percent);
}

void FullscreenUI::BackgroundProgressCallback::SetCancelled()
{
  if (m_cancellable)
    m_cancelled = true;
}

void FullscreenUI::RenderLoadingScreen(std::string_view image, std::string_view title, std::string_view caption,
                                       s32 progress_min /*= -1*/, s32 progress_max /*= -1*/,
                                       s32 progress_value /*= -1*/)
{
  if (progress_min < progress_max)
  {
    UpdateLoadingScreenProgress(progress_min, progress_max, progress_value);
    INFO_LOG("{}: {}/{}", title, progress_value, progress_max);
  }

  if (!g_gpu_device || !g_gpu_device->HasMainSwapChain())
    return;

  // Use a separate draw list for the loading screen, that way we don't mess with the main ImGui state.
  // Otherwise window would get GC/reset, etc.
  const ImGuiIO& io = ImGui::GetIO();
  ImDrawList draw_list(ImGui::GetDrawListSharedData());
  draw_list._OwnerName = "##LoadingScreen";
  draw_list._ResetForNewFrame();
  draw_list.PushTexture(io.Fonts->TexRef);
  draw_list.PushClipRect(ImVec2(), io.DisplaySize, false);

  DrawLoadingScreen(&draw_list, image, title, caption, progress_min, progress_max, progress_value, false);

  ImDrawData draw_data;
  draw_data.Valid = true;
  draw_data.DisplaySize = io.DisplaySize;
  draw_data.FramebufferScale = io.DisplayFramebufferScale;
  draw_data.OwnerViewport = ImGui::GetMainViewport();
  draw_data.Textures = &io.Fonts->TexList;
  draw_data.AddDrawList(&draw_list);

  GPUSwapChain* const swap_chain = g_gpu_device->GetMainSwapChain();
  if (s_state.blur_active && !s_state.blur_valid)
  {
    GPUTexture* const blur_target = GetBlurRenderTexture(swap_chain);
    if (blur_target)
    {
      VideoPresenter::RenderDisplay(blur_target, swap_chain->GetSizeVec(), swap_chain->GetPostRotatedSizeVec(),
                                    swap_chain->GetPreRotation(), false, true);
      RenderBlur(swap_chain, blur_target);
    }
  }

  GPUPresentResult pres = g_gpu_device->BeginPresent(swap_chain);
  if (pres == GPUPresentResult::OK)
  {
    ImGuiManager::RenderDrawLists(&draw_data, swap_chain->GetWidth(), swap_chain->GetHeight(),
                                  swap_chain->GetPreRotation());
    pres = g_gpu_device->EndPresent(swap_chain, false);
  }
  if (pres == GPUPresentResult::SwapChainResized)
    VideoThread::MainSwapChainResized();
}

void FullscreenUI::UpdateLoadingScreenRunIdle()
{
  // early out if we're already on the GPU thread
  if (VideoThread::IsOnThread())
  {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::LoadingScreenActive, s_state.loading_screen_open);
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::NotificationsActive, AreAnyNotificationsActive());
    return;
  }

  // need to check it again once we're executing on the gpu thread, it could've changed since
  VideoThread::RunOnThread([]() {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::LoadingScreenActive, s_state.loading_screen_open);
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::NotificationsActive, AreAnyNotificationsActive());
  });
}

void FullscreenUI::OpenOrUpdateLoadingScreen(std::string_view image, std::string_view title,
                                             std::string_view caption /* =  */, s32 progress_min /* = -1 */,
                                             s32 progress_max /* = -1 */, s32 progress_value /* = -1 */)
{
  const std::unique_lock lock(s_state.shared_state_mutex);
  const bool was_loading_screen_open = std::exchange(s_state.loading_screen_open, true);

  if (!image.empty() && s_state.loading_screen_image != image)
    s_state.loading_screen_image = image;
  if (s_state.loading_screen_title != title)
    s_state.loading_screen_title = title;
  if (s_state.loading_screen_caption != caption)
    s_state.loading_screen_caption = caption;

  if (progress_min < progress_max)
  {
    UpdateLoadingScreenProgress(progress_min, progress_max, progress_value);

    if (s_state.loading_screen_caption.empty())
    {
      s_state.loading_screen_caption.clear();
      fmt::format_to(std::back_inserter(s_state.loading_screen_caption), FSUI_FSTR("{} of {}"), progress_value,
                     progress_max);
    }
  }

  if (!was_loading_screen_open)
    UpdateLoadingScreenRunIdle();
}

bool FullscreenUI::IsLoadingScreenOpen()
{
  return s_state.loading_screen_open;
}

void FullscreenUI::DrawLoadingScreen()
{
  if (!s_state.loading_screen_open)
    return;

  DrawLoadingScreen(ImGui::GetBackgroundDrawList(), s_state.loading_screen_image, s_state.loading_screen_title,
                    s_state.loading_screen_caption, s_state.loading_screen_min, s_state.loading_screen_max,
                    s_state.loading_screen_value, true);
}

void FullscreenUI::CloseLoadingScreen()
{
  const std::unique_lock lock(s_state.shared_state_mutex);
  if (!s_state.loading_screen_open)
    return;

  s_state.loading_screen_samples = {};
  s_state.loading_screen_valid_samples = 0;
  s_state.loading_screen_sample_index = 0;
  s_state.loading_screen_caption = {};
  s_state.loading_screen_title = {};
  s_state.loading_screen_image = {};
  s_state.loading_screen_min = 0;
  s_state.loading_screen_max = 0;
  s_state.loading_screen_value = 0;
  s_state.loading_screen_open = false;

  UpdateLoadingScreenRunIdle();
}

void FullscreenUI::UpdateLoadingScreenProgress(s32 progress_min, s32 progress_max, s32 progress_value)
{
  if (progress_min != s_state.loading_screen_min || progress_max != s_state.loading_screen_max ||
      progress_value < s_state.loading_screen_value)
  {
    // new range, toss time calculations
    s_state.loading_screen_min = progress_min;
    s_state.loading_screen_max = progress_max;
    s_state.loading_screen_value = progress_value;

    // reset estimation data
    s_state.loading_screen_samples[0] = std::make_pair(Timer::GetCurrentValue(), progress_value);
    s_state.loading_screen_sample_index = 0;
    s_state.loading_screen_valid_samples = 1;
    return;
  }

  // Only update if the value has changed
  if (s_state.loading_screen_value != progress_value)
  {
    s_state.loading_screen_value = progress_value;

    // Add new sample
    s_state.loading_screen_sample_index = (s_state.loading_screen_sample_index + 1) % LOADING_PROGRESS_SAMPLE_COUNT;
    s_state.loading_screen_samples[s_state.loading_screen_sample_index] =
      std::make_pair(Timer::GetCurrentValue(), progress_value);
    s_state.loading_screen_valid_samples =
      std::min(s_state.loading_screen_valid_samples + 1, static_cast<u32>(LOADING_PROGRESS_SAMPLE_COUNT));
  }
}

bool FullscreenUI::GetLoadingScreenTimeEstimate(SmallString& out_str)
{
  // Calculate average progress rate using all samples
  Timer::Value total_time_diff = 0;
  s32 total_progress_diff = 0;
  for (u32 i = 0; i < (s_state.loading_screen_valid_samples - 1); i++)
  {
    const u32 idx =
      (s_state.loading_screen_sample_index + LOADING_PROGRESS_SAMPLE_COUNT - i) % LOADING_PROGRESS_SAMPLE_COUNT;
    const u32 prev_idx = (idx == 0) ? (LOADING_PROGRESS_SAMPLE_COUNT - 1) : (idx - 1);
    total_time_diff += s_state.loading_screen_samples[idx].first - s_state.loading_screen_samples[prev_idx].first;
    total_progress_diff += s_state.loading_screen_samples[idx].second - s_state.loading_screen_samples[prev_idx].second;
  }

  if (total_progress_diff == 0)
    return false;

  // Calculate average progress rate per second
  const double progress_per_second =
    static_cast<double>(total_progress_diff) / Timer::ConvertValueToSeconds(total_time_diff);
  const s32 remaining_progress = s_state.loading_screen_max - s_state.loading_screen_value;
  const double remaining_seconds = std::max(remaining_progress / progress_per_second, 0.0);

  // Format the time string
  if (remaining_seconds < 60.0)
  {
    // lupdate isn't smart enough to find the next line...
    const int secs = static_cast<int>(remaining_seconds);
    out_str = TRANSLATE_PLURAL_SSTR("FullscreenUI", "%n seconds remaining", "Loading time", secs);
  }
  else
  {
    const int mins = static_cast<int>(remaining_seconds / 60.0);
    out_str = TRANSLATE_PLURAL_SSTR("FullscreenUI", "%n minutes remaining", "Loading time", mins);
  }

  return true;
}

void FullscreenUI::DrawLoadingScreen(ImDrawList* dl, std::string_view image, std::string_view title,
                                     std::string_view caption, s32 progress_min, s32 progress_max, s32 progress_value,
                                     bool is_persistent)
{
  const auto& io = ImGui::GetIO();
  const bool has_progress = (progress_min < progress_max);

  const float item_spacing = LayoutScale(10.0f);
  const float frame_rounding = LayoutScale(6.0f);
  const float bar_height = (has_progress || is_persistent) ? LayoutScale(10.0f) : 0.0f;
  const float content_width = LayoutScale(800.0f);
  const float progress_width = LayoutScale(450.0f);
  const float image_width = LayoutScale(260.0f);
  const float image_height = LayoutScale(260.0f);
  const float image_spacing = LayoutScale(20.0f);

  const float title_font_size = UIStyle.LargeFontSize;
  const float title_font_weight = UIStyle.BoldFontWeight;
  const ImVec2 title_size =
    UIStyle.Font->CalcTextSizeA(title_font_size, title_font_weight, FLT_MAX, content_width, IMSTR_START_END(title));
  const u32 title_color = ImGui::GetColorU32(UIStyle.BackgroundTextColor);

  const float caption_font_size = UIStyle.MediumLargeFontSize;
  const float caption_font_weight = UIStyle.NormalFontWeight;
  const ImVec2 caption_size = caption.empty() ?
                                ImVec2() :
                                UIStyle.Font->CalcTextSizeA(caption_font_size, caption_font_weight, FLT_MAX,
                                                            content_width, IMSTR_START_END(caption));
  const u32 caption_color = ImGui::GetColorU32(DarkerColor(UIStyle.BackgroundTextColor));

  const float estimate_font_size = UIStyle.MediumFontSize;
  const float estimate_font_weight = UIStyle.NormalFontWeight;
  const u32 estimate_color = ImGui::GetColorU32(DarkerColor(DarkerColor(UIStyle.BackgroundTextColor)));
  SmallString estimate;
  ImVec2 estimate_size;
  if (has_progress)
  {
    if (GetLoadingScreenTimeEstimate(estimate))
    {
      estimate_size = UIStyle.Font->CalcTextSizeA(estimate_font_size, estimate_font_weight, FLT_MAX, content_width,
                                                  IMSTR_START_END(estimate));
    }
  }

  const float total_height = image_height + image_spacing + title_size.y +
                             (bar_height > 0.0f ? (item_spacing + bar_height) : 0.0f) +
                             (!caption.empty() ? (item_spacing + caption_size.y) : 0.0f) +
                             (has_progress ? (item_spacing + estimate_font_size) : 0.0f);
  const ImVec2 image_pos =
    ImVec2(ImCeil((io.DisplaySize.x - image_width) * 0.5f), ImCeil(((io.DisplaySize.y - total_height) * 0.5f)));
  if (VideoPresenter::HasDisplayTexture())
  {
    if (UIStyle.BlurMenuBackground && BeginBlurBackground(dl, ImVec2(), io.DisplaySize))
    {
      dl->AddRectFilled(ImVec2(), io.DisplaySize, ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundColor, 1.0f)));
      EndBlurBackground(dl);
    }
    else
    {
      dl->AddRectFilled(ImVec2(), io.DisplaySize, ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundColor, 0.9f)));
    }
  }

  GPUTexture* tex = GetCachedTexture(image);
  if (tex)
  {
    const ImRect image_rect = CenterImage(ImRect(image_pos, image_pos + ImVec2(image_width, image_height)), tex);
    dl->AddImage(tex, image_rect.Min, image_rect.Max);
  }

  ImVec2 current_pos =
    ImVec2(ImCeil((io.DisplaySize.x - content_width) * 0.5f), image_pos.y + image_height + image_spacing);

  RenderMultiLineShadowedTextClipped(dl, UIStyle.Font, title_font_size, title_font_weight, current_pos,
                                     current_pos + ImVec2(content_width, title_size.y), title_color, title,
                                     ImVec2(0.5f, 0.0f), content_width);
  current_pos.y += title_size.y + item_spacing;

  if (bar_height > 0.0f)
  {
    const ImVec2 box_start = ImVec2(ImCeil((io.DisplaySize.x - progress_width) * 0.5f), current_pos.y);
    const ImVec2 box_end = box_start + ImVec2(progress_width, bar_height);
    dl->AddRectFilled(box_start, box_end, ImGui::GetColorU32(UIStyle.PopupFrameBackgroundColor), frame_rounding);

    if (has_progress)
    {
      const float fraction =
        static_cast<float>(progress_value - progress_min) / static_cast<float>(progress_max - progress_min);
      ImGui::RenderRectFilledInRangeH(dl, ImRect(box_start, box_end), ImGui::GetColorU32(UIStyle.SecondaryColor),
                                      box_start.x, box_start.x + (fraction * progress_width), frame_rounding);
    }
    else
    {
      // indeterminate, so draw a scrolling bar
      const float bar_width = LayoutScale(30.0f);
      const float fraction = static_cast<float>(std::fmod(ImGui::GetTime(), 2.0) * 0.5);
      const ImVec2 bar_start =
        ImVec2(box_start.x + ImLerp(0.0f, progress_width + bar_width, fraction) - bar_width, box_start.y);
      const ImVec2 bar_end = ImVec2(std::min(bar_start.x + bar_width, box_end.x), box_end.y);
      if ((bar_end.x - bar_start.x) > LayoutScale(1.0f))
      {
        dl->AddRectFilled(ImClamp(bar_start, box_start, box_end), ImClamp(bar_end, box_start, box_end),
                          ImGui::GetColorU32(UIStyle.SecondaryColor), frame_rounding);
      }
    }

    current_pos.y += bar_height + item_spacing;
  }

  if (!caption.empty())
  {
    RenderMultiLineShadowedTextClipped(dl, UIStyle.Font, caption_font_size, caption_font_weight, current_pos,
                                       current_pos + ImVec2(content_width, caption_size.y), caption_color, caption,
                                       ImVec2(0.5f, 0.0f), content_width);
    current_pos.y += caption_size.y + item_spacing;
  }

  if (!estimate.empty())
  {
    RenderMultiLineShadowedTextClipped(dl, UIStyle.Font, estimate_font_size, estimate_font_weight, current_pos,
                                       current_pos + ImVec2(content_width, estimate_size.y), estimate_color, estimate,
                                       ImVec2(0.5f, 0.0f), content_width);
  }
}

FullscreenUI::LoadingScreenProgressCallback::LoadingScreenProgressCallback()
  : ProgressCallback(), m_open_time(Timer::GetCurrentValue()), m_on_video_thread(VideoThread::IsOnThread())
{
  m_image = System::GetImageForLoadingScreen(m_on_video_thread ? VideoThread::GetGamePath() : System::GetGamePath());
}

FullscreenUI::LoadingScreenProgressCallback::LoadingScreenProgressCallback(std::string image_path)
  : ProgressCallback(), m_open_time(Timer::GetCurrentValue()), m_on_video_thread(VideoThread::IsOnThread()),
    m_image(std::move(image_path))
{
}

FullscreenUI::LoadingScreenProgressCallback::~LoadingScreenProgressCallback()
{
  Close();
}

void FullscreenUI::LoadingScreenProgressCallback::Close()
{
  // Did we activate?
  if (m_last_progress_percent < 0)
    return;

  if (!m_on_video_thread)
  {
    VideoThread::RunOnThread(&FullscreenUI::CloseLoadingScreen);
  }
  else
  {
    // since this was pushing frames, we need to restore the context. do that by pushing a frame ourselves
    VideoThread::PresentFrameAndRestoreContext();
  }

  m_last_progress_percent = -1;
}

void FullscreenUI::LoadingScreenProgressCallback::SetTitle(const std::string_view title)
{
  ProgressCallback::SetTitle(title);
  m_title = title;
  Redraw(true);
}

void FullscreenUI::LoadingScreenProgressCallback::StateChanged(StateChange changed)
{
  Redraw((changed & (STATE_CHANGE_STATUS_TEXT | STATE_CHANGE_CANCELLABLE)) != 0);
}

void FullscreenUI::LoadingScreenProgressCallback::Redraw(bool force)
{
  if (m_last_progress_percent < 0 &&
      Timer::ConvertValueToSeconds(Timer::GetCurrentValue() - m_open_time) < m_open_delay)
  {
    return;
  }

  const int percent =
    static_cast<int>((static_cast<float>(m_progress_value) / static_cast<float>(m_progress_range)) * 100.0f);
  DebugAssert(percent >= 0);
  if (percent == m_last_progress_percent && !force)
    return;

  if (m_on_video_thread)
  {
    FullscreenUI::RenderLoadingScreen(m_image, m_title, m_status_text, 0, static_cast<s32>(m_progress_range),
                                      static_cast<s32>(m_progress_value));
  }
  else
  {
    // activation? use default image if unspecified
    const std::string_view image = (m_image.empty() && m_last_progress_percent < 0 && !m_on_video_thread) ?
                                     std::string_view(ImGuiManager::LOGO_IMAGE_NAME) :
                                     std::string_view(m_image);
    FullscreenUI::OpenOrUpdateLoadingScreen(image, m_title, m_status_text, 0, static_cast<s32>(m_progress_range),
                                            static_cast<s32>(m_progress_value));
    m_image = {};
  }

  m_last_progress_percent = percent;
}

//////////////////////////////////////////////////////////////////////////
// Notifications
//////////////////////////////////////////////////////////////////////////

bool FullscreenUI::AreAnyNotificationsActive()
{
  return (!s_state.toast_title.empty() || !s_state.toast_message.empty() ||
          !s_state.background_progress_dialogs.empty() || s_state.loading_screen_open);
}

void FullscreenUI::UpdateNotificationsRunIdle()
{
  // early out if we're already on the GPU thread
  if (VideoThread::IsOnThread())
  {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::NotificationsActive, AreAnyNotificationsActive());
    return;
  }

  // need to check it again once we're executing on the gpu thread, it could've changed since
  VideoThread::RunOnThread([]() {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::NotificationsActive, AreAnyNotificationsActive());
  });
}

FullscreenUI::NotificationLayout::NotificationLayout(NotificationLocation location)
  : m_spacing(LayoutScale(10.0f)), m_location(location)
{
  const float screen_margin = ImGuiManager::GetScreenMargin();
  const float top_margin = ImFloor(0.1f * ImGui::GetIO().DisplaySize.y);
  CalcStartPosition(screen_margin, top_margin);
}

FullscreenUI::NotificationLayout::NotificationLayout(NotificationLocation location, float spacing, float screen_margin)
  : m_spacing(spacing), m_location(location)
{
  CalcStartPosition(screen_margin, screen_margin);
}

void FullscreenUI::NotificationLayout::CalcStartPosition(float screen_margin, float top_margin)
{
  const ImGuiIO& io = ImGui::GetIO();
  switch (m_location)
  {
    case NotificationLocation::TopLeft:
    {
      m_current_position.x = screen_margin;
      m_current_position.y = std::max(screen_margin, top_margin);
    }
    break;

    case NotificationLocation::TopCenter:
    {
      m_current_position.x = io.DisplaySize.x * 0.5f;
      m_current_position.y = screen_margin;
    }
    break;

    case NotificationLocation::TopRight:
    {
      m_current_position.x = io.DisplaySize.x - screen_margin;
      m_current_position.y = std::max(screen_margin, top_margin);
    }
    break;

    case NotificationLocation::BottomLeft:
    {
      m_current_position.x = screen_margin;
      m_current_position.y = io.DisplaySize.y - GetScreenBottomMargin();
    }
    break;

    case NotificationLocation::BottomCenter:
    {
      m_current_position.x = io.DisplaySize.x * 0.5f;
      m_current_position.y = io.DisplaySize.y - GetScreenBottomMargin();
    }
    break;

    case NotificationLocation::BottomRight:
    {
      m_current_position.x = io.DisplaySize.x - screen_margin;
      m_current_position.y = io.DisplaySize.y - GetScreenBottomMargin();
    }
    break;

      DefaultCaseIsUnreachable();
  }

  // don't draw over osd messages
  if (m_location == g_gpu_settings.display_osd_message_location)
  {
    const float osd_end = ImGuiManager::GetOSDMessageEndPosition();
    if (m_location >= NotificationLocation::BottomLeft)
      m_current_position.y = std::min(m_current_position.y, osd_end);
    else
      m_current_position.y = std::max(m_current_position.y, osd_end);
  }
}

bool FullscreenUI::NotificationLayout::IsVerticalAnimation() const
{
  return (m_location == NotificationLocation::TopCenter || m_location == NotificationLocation::BottomCenter);
}

ImVec2 FullscreenUI::NotificationLayout::GetFixedPosition(float width, float height)
{
  switch (m_location)
  {
    case NotificationLocation::TopLeft:
    {
      const ImVec2 pos = ImVec2(m_current_position.x, m_current_position.y);
      m_current_position.y += height + m_spacing;
      return pos;
    }

    case NotificationLocation::TopCenter:
    {
      const ImVec2 pos = ImVec2(ImFloor((ImGui::GetIO().DisplaySize.x - width) * 0.5f), m_current_position.y);
      m_current_position.y += height + m_spacing;
      return pos;
    }

    case NotificationLocation::TopRight:
    {
      const ImVec2 pos = ImVec2(m_current_position.x - width, m_current_position.y);
      m_current_position.y += height + m_spacing;
      return pos;
    }

    case NotificationLocation::BottomLeft:
    {
      const ImVec2 pos = ImVec2(m_current_position.x, m_current_position.y - height);
      m_current_position.y -= height + m_spacing;
      return pos;
    }

    case NotificationLocation::BottomCenter:
    {
      const ImVec2 pos = ImVec2(ImFloor((ImGui::GetIO().DisplaySize.x - width) * 0.5f), m_current_position.y - height);
      m_current_position.y -= height + m_spacing;
      return pos;
    }

    case NotificationLocation::BottomRight:
    {
      const ImVec2 pos = ImVec2(m_current_position.x - width, m_current_position.y - height);
      m_current_position.y -= height + m_spacing;
      return pos;
    }

      DefaultCaseIsUnreachable();
  }
}

std::pair<ImVec2, float> FullscreenUI::NotificationLayout::GetNextPosition(float width, float height, bool active,
                                                                           float anim_coeff, float width_coeff)
{
  switch (m_location)
  {
    case NotificationLocation::TopLeft:
    case NotificationLocation::BottomLeft:
    case NotificationLocation::TopRight:
    case NotificationLocation::BottomRight:
    {
      float opacity;
      ImVec2 pos;
      if (m_location == NotificationLocation::TopLeft || m_location == NotificationLocation::BottomLeft)
      {
        if (anim_coeff != 1.0f && g_gpu_settings.display_animate_messages)
        {
          if (active)
          {
            const float eased_pct = Easing::OutExpo(anim_coeff);
            pos.x = ImFloor(m_current_position.x - (width * width_coeff * (1.0f - eased_pct)));
            opacity = anim_coeff;
          }
          else
          {
            const float eased_pct = Easing::OutExpo(anim_coeff);
            pos.x = ImFloor(m_current_position.x - (width * width_coeff * (1.0f - eased_pct)));
            opacity = eased_pct;
          }
        }
        else
        {
          pos.x = m_current_position.x;
          opacity = 1.0f;
        }
      }
      else
      {
        pos.x = m_current_position.x - width;
        if (anim_coeff != 1.0f && g_gpu_settings.display_animate_messages)
        {
          if (active)
          {
            const float eased_pct = std::clamp(Easing::OutExpo(anim_coeff), 0.0f, 1.0f);
            pos.x = ImFloor(pos.x + (width * width_coeff * (1.0f - eased_pct)));
            opacity = anim_coeff;
          }
          else
          {
            const float eased_pct = std::clamp(Easing::InExpo(anim_coeff), 0.0f, 1.0f);
            pos.x = ImFloor(pos.x + (width * width_coeff * (1.0f - eased_pct)));
            opacity = eased_pct;
          }
        }
        else
        {
          opacity = 1.0f;
        }
      }

      if (m_location == NotificationLocation::TopLeft || m_location == NotificationLocation::TopRight)
      {
        pos.y = m_current_position.y;
        m_current_position.y = m_current_position.y + height + m_spacing;
      }
      else
      {
        pos.y = m_current_position.y - height;
        m_current_position.y = m_current_position.y - height - m_spacing;
      }

      return std::make_pair(pos, opacity);
    }

    case NotificationLocation::TopCenter:
    {
      float opacity;
      ImVec2 pos;

      pos.x = ImFloor((ImGui::GetIO().DisplaySize.x - width) * 0.5f);
      pos.y = m_current_position.y;
      if (anim_coeff != 1.0f && g_gpu_settings.display_animate_messages)
      {
        if (active)
        {
          const float eased_pct = std::clamp(Easing::OutExpo(anim_coeff), 0.0f, 1.0f);
          // pos.x = ImFloor(pos.x - (width * width_coeff * (1.0f - eased_pct)));
          pos.y = ImFloor(pos.y - (height * width_coeff * (1.0f - eased_pct)));
          opacity = anim_coeff;
        }
        else
        {
          const float eased_pct = std::clamp(Easing::InExpo(anim_coeff), 0.0f, 1.0f);
          // pos.x = ImFloor(pos.x + (width * width_coeff * (1.0f - eased_pct)));
          pos.y = ImFloor(pos.y - (height * width_coeff * (1.0f - eased_pct)));
          opacity = eased_pct;
        }
      }
      else
      {
        opacity = 1.0f;
      }

      m_current_position.y = m_current_position.y + height + m_spacing;

      return std::make_pair(pos, opacity);
    }

    case NotificationLocation::BottomCenter:
    {
      float opacity;
      ImVec2 pos;

      pos.x = ImFloor((ImGui::GetIO().DisplaySize.x - width) * 0.5f);
      pos.y = m_current_position.y - height;
      if (anim_coeff != 1.0f && g_gpu_settings.display_animate_messages)
      {
        if (active)
        {
          const float eased_pct = std::clamp(Easing::OutExpo(anim_coeff), 0.0f, 1.0f);
          // pos.x = ImFloor(pos.x - (width * width_coeff * (1.0f - eased_pct)));
          pos.y = ImFloor(pos.y + (height * width_coeff * (1.0f - eased_pct)));
          opacity = anim_coeff;
        }
        else
        {
          const float eased_pct = std::clamp(Easing::InExpo(anim_coeff), 0.0f, 1.0f);
          // pos.x = ImFloor(pos.x + (width * width_coeff * (1.0f - eased_pct)));
          pos.y = ImFloor(pos.y + (height * width_coeff * (1.0f - eased_pct)));
          opacity = eased_pct;
        }
      }
      else
      {
        opacity = 1.0f;
      }

      m_current_position.y = m_current_position.y - height - m_spacing;

      return std::make_pair(pos, opacity);
    }

      DefaultCaseIsUnreachable();
  }
}

std::pair<ImVec2, float> FullscreenUI::NotificationLayout::GetNextPosition(float width, float height, bool active,
                                                                           float time, float in_duration,
                                                                           float out_duration, float width_coeff)
{
  const float anim_coeff = active ? std::min(time / in_duration, 1.0f) : std::min(time / out_duration, 1.0f);
  return GetNextPosition(width, height, active, anim_coeff, width_coeff);
}

std::pair<ImVec2, float> FullscreenUI::NotificationLayout::GetNextPosition(float width, float height, float time_passed,
                                                                           float total_duration, float in_duration,
                                                                           float out_duration, float width_coeff)
{
  const bool active = (time_passed < (total_duration - out_duration));
  const float anim_coeff =
    active ? std::min(time_passed / in_duration, 1.0f) : std::max((total_duration - time_passed) / out_duration, 0.0f);
  return GetNextPosition(width, height, active, anim_coeff, width_coeff);
}

void FullscreenUI::ShowToast(OSDMessageType type, std::string title, std::string message)
{
  DebugAssert(VideoThread::IsOnThread());

  // Don't queue toasts if we're not initialized, since it'll never clear.
  if (!s_state.transition_blend_pipeline)
    return;

  const bool prev_had_notifications = AreAnyNotificationsActive();
  s_state.toast_title = std::move(title);
  s_state.toast_message = std::move(message);
  s_state.toast_start_time = Timer::GetCurrentValue();
  s_state.toast_duration = ImGuiManager::GetOSDMessageDuration(type);

  if (!prev_had_notifications)
    UpdateNotificationsRunIdle();
}

void FullscreenUI::DrawToast(float& current_y)
{
  if (s_state.toast_title.empty() && s_state.toast_message.empty())
    return;

  const float elapsed =
    static_cast<float>(Timer::ConvertValueToSeconds(Timer::GetCurrentValue() - s_state.toast_start_time));
  if (elapsed >= s_state.toast_duration)
  {
    s_state.toast_message = {};
    s_state.toast_title = {};
    s_state.toast_start_time = 0;
    s_state.toast_duration = 0.0f;
    return;
  }

  // fade out the last second
  const float alpha = std::min(std::min(elapsed * 4.0f, s_state.toast_duration - elapsed), 1.0f);

  const float max_width = LayoutScale(600.0f);

  ImFont* const title_font = UIStyle.Font;
  const float title_font_size = UIStyle.LargeFontSize;
  const float title_font_weight = UIStyle.BoldFontWeight;
  ImFont* message_font = UIStyle.Font;
  const float message_font_size = UIStyle.MediumFontSize;
  const float message_font_weight = UIStyle.NormalFontWeight;
  const float padding = LayoutScale(20.0f);
  const float total_padding = padding * 2.0f;
  const float spacing = s_state.toast_title.empty() ? 0.0f : LayoutScale(10.0f);
  const ImVec2 title_size = s_state.toast_title.empty() ?
                              ImVec2(0.0f, 0.0f) :
                              title_font->CalcTextSizeA(title_font_size, title_font_weight, FLT_MAX, max_width,
                                                        IMSTR_START_END(s_state.toast_title));
  const ImVec2 message_size = s_state.toast_message.empty() ?
                                ImVec2(0.0f, 0.0f) :
                                message_font->CalcTextSizeA(message_font_size, message_font_weight, FLT_MAX, max_width,
                                                            IMSTR_START_END(s_state.toast_message));
  const ImVec2 comb_size(std::max(title_size.x, message_size.x), title_size.y + spacing + message_size.y);

  const ImVec2 box_size(comb_size.x + total_padding, comb_size.y + total_padding);
  const ImVec2 box_pos((ImGui::GetIO().DisplaySize.x - box_size.x) * 0.5f, current_y - box_size.y);

  ImDrawList* const dl = ImGuiManager::GetOverlayDrawList();
  dl->AddRectFilled(box_pos, box_pos + box_size,
                    ImGui::GetColorU32(ModAlpha(UIStyle.ToastBackgroundColor, alpha * 0.95f)), padding);

  if (!s_state.toast_title.empty())
  {
    const u32 text_col = ImGui::GetColorU32(ModAlpha(UIStyle.ToastTextColor, alpha));
    const float offset = (comb_size.x - title_size.x) * 0.5f;
    const ImVec2 title_pos = box_pos + ImVec2(offset + padding, padding);
    const ImRect title_bb = ImRect(title_pos, title_pos + title_size);
    RenderShadowedTextClipped(dl, title_font, title_font_size, title_font_weight, title_bb.Min, title_bb.Max, text_col,
                              s_state.toast_title, &title_size, ImVec2(0.0f, 0.0f), max_width, &title_bb);
  }
  if (!s_state.toast_message.empty())
  {
    const u32 text_col = ImGui::GetColorU32(
      ModAlpha(s_state.toast_title.empty() ? UIStyle.ToastTextColor : DarkerColor(UIStyle.ToastTextColor), alpha));
    const float offset = (comb_size.x - message_size.x) * 0.5f;
    const ImVec2 message_pos = box_pos + ImVec2(offset + padding, padding + spacing + title_size.y);
    const ImRect message_bb = ImRect(message_pos, message_pos + message_size);
    RenderShadowedTextClipped(dl, message_font, message_font_size, message_font_weight, message_bb.Min, message_bb.Max,
                              text_col, s_state.toast_message, &message_size, ImVec2(0.0f, 0.0f), max_width,
                              &message_bb);
  }
}

std::span<const std::span<const FullscreenUI::OnScreenKeyboardKey>> FullscreenUI::GetOnScreenKeyboardRows()
{
  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_number_row = {{
    {nullptr, OnScreenKeyboardAction::Character, 1, '1'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '2'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '3'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '4'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '5'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '6'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '7'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '8'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '9'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '0'},
  }};

  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_qwerty_row = {{
    {nullptr, OnScreenKeyboardAction::Character, 1, 'q'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'w'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'e'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'r'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 't'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'y'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'u'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'i'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'o'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'p'},
  }};

  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_home_row = {{
    {nullptr, OnScreenKeyboardAction::Character, 1, 'a'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 's'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'd'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'f'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'g'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'h'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'j'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'k'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'l'},
    {ICON_FA_ARROW_TURN_DOWN, OnScreenKeyboardAction::NewLine, 1, 0},
  }};

  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_bottom_row = {{
    {ICON_FA_ARROW_UP_A_Z, OnScreenKeyboardAction::ToggleCase, 1, 0},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'z'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'x'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'c'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'v'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'b'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'n'},
    {nullptr, OnScreenKeyboardAction::Character, 1, 'm'},
    {nullptr, OnScreenKeyboardAction::Character, 1, ','},
    {ICON_FA_DELETE_LEFT, OnScreenKeyboardAction::Backspace, 1, 0},
  }};

  static constexpr const std::array<OnScreenKeyboardKey, 6> osk_alpha_controls = {{
    {"#+=", OnScreenKeyboardAction::TogglePage, 1, 0},
    {ICON_FA_CARET_LEFT, OnScreenKeyboardAction::CursorLeft, 1, 0},
    {ICON_FA_CARET_RIGHT, OnScreenKeyboardAction::CursorRight, 1, 0},
    {ICON_FA_GRIP_LINES, OnScreenKeyboardAction::Character, 4, ' '},
    {nullptr, OnScreenKeyboardAction::Character, 1, '.'},
    {ICON_FA_CHECK, OnScreenKeyboardAction::Confirm, 2, 0},
  }};

  static constexpr const std::array<const std::span<const OnScreenKeyboardKey>, 5> osk_alpha_rows = {{
    osk_number_row,
    osk_qwerty_row,
    osk_home_row,
    osk_bottom_row,
    osk_alpha_controls,
  }};

  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_symbol_row_1 = {{
    {nullptr, OnScreenKeyboardAction::Character, 1, '!'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '@'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '#'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '$'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '%'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '^'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '&'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '*'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '('},
    {nullptr, OnScreenKeyboardAction::Character, 1, ')'},
  }};

  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_symbol_row_2 = {{
    {nullptr, OnScreenKeyboardAction::Character, 1, '`'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '~'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '-'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '_'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '='},
    {nullptr, OnScreenKeyboardAction::Character, 1, '+'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '['},
    {nullptr, OnScreenKeyboardAction::Character, 1, ']'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '{'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '}'},
  }};
  static constexpr const std::array<OnScreenKeyboardKey, 10> osk_symbol_row_3 = {{
    {nullptr, OnScreenKeyboardAction::Character, 1, ';'},
    {nullptr, OnScreenKeyboardAction::Character, 1, ':'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '\''},
    {nullptr, OnScreenKeyboardAction::Character, 1, '"'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '<'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '>'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '/'},
    {nullptr, OnScreenKeyboardAction::Character, 1, '?'},
    {nullptr, OnScreenKeyboardAction::Character, 1, ','},
    {ICON_FA_DELETE_LEFT, OnScreenKeyboardAction::Backspace, 1, 0},
  }};

  static constexpr std::array<OnScreenKeyboardKey, 6> osk_symbol_controls = {{
    {"ABC", OnScreenKeyboardAction::TogglePage, 1, 0},
    {ICON_FA_CARET_LEFT, OnScreenKeyboardAction::CursorLeft, 1, 0},
    {ICON_FA_CARET_RIGHT, OnScreenKeyboardAction::CursorRight, 1, 0},
    {ICON_FA_GRIP_LINES, OnScreenKeyboardAction::Character, 4, ' '},
    {nullptr, OnScreenKeyboardAction::Character, 1, '.'},
    {ICON_FA_CHECK, OnScreenKeyboardAction::Confirm, 2, 0},
  }};

  static constexpr std::array<const std::span<const OnScreenKeyboardKey>, 5> s_osk_symbol_rows = {{
    osk_number_row,
    osk_symbol_row_1,
    osk_symbol_row_2,
    osk_symbol_row_3,
    osk_symbol_controls,
  }};

  static constexpr std::array<OnScreenKeyboardKey, 3> osk_keypad_row_1 = {{
    {"7", OnScreenKeyboardAction::Character, 2, '7'},
    {"8", OnScreenKeyboardAction::Character, 2, '8'},
    {"9", OnScreenKeyboardAction::Character, 2, '9'},
  }};

  static constexpr std::array<OnScreenKeyboardKey, 3> osk_keypad_row_2 = {{
    {"4", OnScreenKeyboardAction::Character, 2, '4'},
    {"5", OnScreenKeyboardAction::Character, 2, '5'},
    {"6", OnScreenKeyboardAction::Character, 2, '6'},
  }};

  static constexpr std::array<OnScreenKeyboardKey, 3> osk_keypad_row_3 = {{
    {"1", OnScreenKeyboardAction::Character, 2, '1'},
    {"2", OnScreenKeyboardAction::Character, 2, '2'},
    {"3", OnScreenKeyboardAction::Character, 2, '3'},
  }};

  static constexpr std::array<OnScreenKeyboardKey, 3> osk_keypad_row_4 = {{
    {"0", OnScreenKeyboardAction::Character, 2, '0'},
    {".", OnScreenKeyboardAction::Character, 2, '.'},
    {ICON_FA_DELETE_LEFT, OnScreenKeyboardAction::Backspace, 2, 0},
  }};

  static constexpr std::array<OnScreenKeyboardKey, 4> osk_keypad_confirm_row = {{
    {"-", OnScreenKeyboardAction::Character, 2, '-'},
    {ICON_FA_CARET_LEFT, OnScreenKeyboardAction::CursorLeft, 1, 0},
    {ICON_FA_CARET_RIGHT, OnScreenKeyboardAction::CursorRight, 1, 0},
    {ICON_FA_CHECK, OnScreenKeyboardAction::Confirm, 2, 0},
  }};

  static constexpr std::array<const std::span<const OnScreenKeyboardKey>, 5> s_osk_keypad_rows = {{
    osk_keypad_row_1,
    osk_keypad_row_2,
    osk_keypad_row_3,
    osk_keypad_row_4,
    osk_keypad_confirm_row,
  }};

  if (s_state.on_screen_keyboard.mode == OnScreenKeyboardMode::Numeric)
    return s_osk_keypad_rows;
  else if (s_state.on_screen_keyboard.symbols)
    return s_osk_symbol_rows;
  else
    return osk_alpha_rows;
}

bool FullscreenUI::IsOnScreenKeyboardKeyEnabled(const OnScreenKeyboardKey& key)
{
  using namespace FullscreenUI;

  if (key.action == OnScreenKeyboardAction::NewLine)
    return s_state.on_screen_keyboard.allow_newline;
  if (s_state.on_screen_keyboard.mode != OnScreenKeyboardMode::Numeric)
    return true;
  if (key.character == '.')
    return s_state.on_screen_keyboard.allow_decimal;
  if (key.character == '-')
    return s_state.on_screen_keyboard.allow_negative;
  return true;
}

void FullscreenUI::CloseOnScreenKeyboard(bool set_pending_confirmed)
{
  OnScreenKeyboardState& state = s_state.on_screen_keyboard;
  if (!state.open || state.closing)
    return;

  if (GImGui->ActiveId == state.target_id)
    ImGui::ClearActiveID();

  state.confirmed_id = set_pending_confirmed ? state.target_id : 0;
  state.animation_time_remaining = UIStyle.Animations ? ON_SCREEN_KEYBOARD_CLOSE_TIME : 0.0f;
  state.closing = true;
  if (state.animation_time_remaining <= 0.0f)
  {
    state.target_id = 0;
    state.open = false;
    state.closing = false;
  }

  QueueResetFocus(FocusResetType::PopupClosed);
  CancelPendingMenuClose();
  ForceKeyNavEnabled();
}

void FullscreenUI::UpdateOnScreenKeyboardInput()
{
  OnScreenKeyboardState& state = s_state.on_screen_keyboard;
  if (!state.open)
    return;

  const ImGuiID id = ImGui::GetID(ON_SCREEN_KEYBOARD_ID);

  // Lock keys to prevent other widgets from consuming the button presses
  for (const ImGuiKey key : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                             ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadFaceDown, ImGuiKey_GamepadFaceRight})
  {
    ImGui::SetKeyOwner(key, id, ImGuiInputFlags_LockThisFrame);
  }

  ImGuiContext& g = *GImGui;
  const bool move_left = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, ImGuiInputFlags_Repeat, id);
  const bool move_right = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, ImGuiInputFlags_Repeat, id);
  const bool move_up = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, ImGuiInputFlags_Repeat, id);
  const bool move_down = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, ImGuiInputFlags_Repeat, id);
  const bool activate = ImGui::IsKeyPressed(ImGuiKey_NavGamepadActivate, 0, id);
  const bool cancel = ImGui::IsKeyPressed(ImGuiKey_NavGamepadCancel, 0, id);

  // ImGui navigation is updated before widgets are submitted. Discard any move generated before we claimed the keys.
  g.NavMoveSubmitted = false;
  g.NavMoveDir = ImGuiDir_None;
  g.NavMoveFlags = ImGuiNavMoveFlags_None;
  g.NavMoveScrollFlags = ImGuiScrollFlags_None;
  g.NavMoveClipDir = ImGuiDir_None;
  g.NavActivateId = 0;
  g.NavActivateDownId = 0;
  g.NavActivatePressedId = 0;
  g.NavActivateFlags = ImGuiActivateFlags_None;
  CancelPendingMenuClose();

  if (state.closing)
    return;

  if (cancel)
  {
    EnqueueSoundEffect(SFX_NAV_BACK);
    CloseOnScreenKeyboard(false);
    return;
  }

  const auto rows = GetOnScreenKeyboardRows();

  bool moved = false;
  if (move_left || move_right)
  {
    const s8 direction = move_right ? 1 : -1;
    const std::span<const OnScreenKeyboardKey> row = rows[state.selected_row];
    do
    {
      state.selected_column += direction;
      if (state.selected_column < 0)
        state.selected_column = static_cast<s8>(row.size()) - 1;
      else if (state.selected_column >= static_cast<s8>(row.size()))
        state.selected_column = 0;
    } while (!IsOnScreenKeyboardKeyEnabled(row[state.selected_column]));
    moved = true;
  }
  else if (move_up || move_down)
  {
    // normalize the column to the count in the current row first
    const auto& prev_row = rows[state.selected_row];
    s8 normalized_column = 0;
    for (s8 i = 0; i < state.selected_column; i++)
      normalized_column += prev_row[i].width;

    const s8 direction = move_down ? 1 : -1;
    state.selected_row = (state.selected_row + direction + static_cast<s8>(rows.size())) % static_cast<s8>(rows.size());

    // and denormalize in the new row
    const auto& new_row = rows[state.selected_row];
    state.selected_column = 0;
    for (s8 i = 0; state.selected_column < static_cast<s8>(new_row.size() - 1); state.selected_column++)
    {
      // stop before the end of the current normalized width
      const s8 new_normalized_width = i + new_row[state.selected_column].width;
      if (new_normalized_width > normalized_column)
        break;
      i = new_normalized_width;
    }

    // ensure it's an enabled button
    for (u32 i = 0; i < new_row.size() && !IsOnScreenKeyboardKeyEnabled(new_row[state.selected_column]); i++)
    {
      state.selected_column += direction;
      if (state.selected_column < 0 || state.selected_column >= static_cast<s8>(new_row.size()))
        state.selected_column = (direction > 0) ? 0 : (static_cast<s8>(new_row.size()) - 1);
    }

    moved = true;
  }

  if (moved)
    EnqueueSoundEffect(SFX_NAV_MOVE);

  // shortcut keys
  ImGuiIO& io = ImGui::GetIO();
  bool shortcut_activated = false;
  if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadMenu, ImGuiInputFlags_Repeat, id))
  {
    io.AddKeyEvent(ImGuiKey_Backspace, true);
    io.AddKeyEvent(ImGuiKey_Backspace, false);
    shortcut_activated = true;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadContextMenu, 0, id))
  {
    state.uppercase = !state.uppercase;
    shortcut_activated = true;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadTweakSlow, 0, id))
  {
    io.AddKeyEvent(ImGuiKey_LeftArrow, true);
    io.AddKeyEvent(ImGuiKey_LeftArrow, false);
    shortcut_activated = true;
  }
  if (ImGui::IsKeyPressed(ImGuiKey_NavGamepadTweakFast, 0, id))
  {
    io.AddKeyEvent(ImGuiKey_RightArrow, true);
    io.AddKeyEvent(ImGuiKey_RightArrow, false);
    shortcut_activated = true;
  }
  if (shortcut_activated)
    EnqueueSoundEffect(SFX_NAV_ACTIVATE);

  if (!activate)
    return;

  ActivateOnScreenKeyboardKey(rows[state.selected_row][state.selected_column]);
}

void FullscreenUI::ActivateOnScreenKeyboardKey(const OnScreenKeyboardKey& key)
{
  if (!IsOnScreenKeyboardKeyEnabled(key))
    return;

  OnScreenKeyboardState& state = s_state.on_screen_keyboard;
  ImGuiIO& io = ImGui::GetIO();
  switch (key.action)
  {
    case OnScreenKeyboardAction::Character:
    {
      char character = key.character;
      if (state.uppercase && character >= 'a' && character <= 'z')
        character = static_cast<char>(character - ('a' - 'A'));

      io.AddInputCharacter(static_cast<unsigned int>(character));
    }
    break;

    case OnScreenKeyboardAction::ToggleCase:
      state.uppercase = !state.uppercase;
      break;

    case OnScreenKeyboardAction::TogglePage:
      state.symbols = !state.symbols;
      state.selected_column = 0;
      break;

    case OnScreenKeyboardAction::CursorLeft:
      io.AddKeyEvent(ImGuiKey_LeftArrow, true);
      io.AddKeyEvent(ImGuiKey_LeftArrow, false);
      break;

    case OnScreenKeyboardAction::CursorRight:
      io.AddKeyEvent(ImGuiKey_RightArrow, true);
      io.AddKeyEvent(ImGuiKey_RightArrow, false);
      break;

    case OnScreenKeyboardAction::Backspace:
      io.AddKeyEvent(ImGuiKey_Backspace, true);
      io.AddKeyEvent(ImGuiKey_Backspace, false);
      break;

    case OnScreenKeyboardAction::NewLine:
      io.AddKeyEvent(ImGuiKey_Enter, true);
      io.AddKeyEvent(ImGuiKey_Enter, false);
      break;

    case OnScreenKeyboardAction::Confirm:
      CloseOnScreenKeyboard(true);
      break;
  }

  EnqueueSoundEffect(SFX_NAV_ACTIVATE);
}

bool FullscreenUI::HandleOnScreenKeyboard(OnScreenKeyboardMode mode /* = OnScreenKeyboardMode::Alphanumeric */,
                                          bool allow_decimal /* = false */, bool allow_negative /* = false */,
                                          bool allow_newline /* = false */)
{
  const ImGuiID id = ImGui::GetItemID();
  OnScreenKeyboardState& state = s_state.on_screen_keyboard;
  if (state.open)
  {
    if (state.target_id != id)
      return false;

    if (!state.closing)
    {
      state.mode = mode;
      state.allow_decimal = allow_decimal;
      state.allow_negative = allow_negative;
      state.allow_newline = allow_newline;
      ImGui::KeepAliveID(id);

      // This is really horrible, but if we don't keep the text field as active, keys won't be directed to it.
      ImGui::SetActiveID(id, ImGui::GetCurrentWindowRead());
    }

    // Still open.
    DrawOnScreenKeyboard();
    return false;
  }

  // IsItemActivated() handles initial and programmatic activation, including ImGuiInputTextFlags_AlwaysActivate. The
  // explicit button check handles reactivating an input which is already active.
  ImGuiContext& g = *GImGui;
  const bool activated =
    ImGui::IsItemActivated() || ImGui::IsKeyPressed(ImGuiKey_NavGamepadActivate, ImGuiInputFlags_None);
  if (id == 0 || g.ActiveId != id || !IsGamepadInputSource() || !activated)
  {
    // Did we just confirm to close?
    const bool confirmed = (state.confirmed_id == id);
    state.confirmed_id = confirmed ? 0 : state.confirmed_id;
    return confirmed;
  }

  // Select the entirety of the current text input when opening.
  if (ImGuiInputTextState* input_state = ImGui::GetInputTextState(id))
    input_state->SelectAll();

  state.target_id = id;
  state.mode = mode;
  state.selected_row = 0;
  state.selected_column = 0;
  state.allow_decimal = allow_decimal;
  state.allow_negative = allow_negative;
  state.allow_newline = allow_newline;
  state.uppercase = false;
  state.symbols = false;
  state.animation_time_remaining = UIStyle.Animations ? ON_SCREEN_KEYBOARD_OPEN_TIME : 0.0f;
  state.open = true;
  state.closing = false;
  CancelPendingMenuClose();
  DrawOnScreenKeyboard();
  return false;
}

bool FullscreenUI::IsOnScreenKeyboardOpen()
{
  return s_state.on_screen_keyboard.open;
}

void FullscreenUI::DrawOnScreenKeyboard()
{
  OnScreenKeyboardState& state = s_state.on_screen_keyboard;

  ImGuiWindow* top_modal = ImGui::GetTopMostAndVisiblePopupModal();

  // When a modal exists, only submit the keyboard while that top-most modal is the current Begin() window.
  if (!state.closing && top_modal && ImGui::GetCurrentWindowRead() != top_modal)
    return;

  // The target must remain the active, submitted InputText. The keyboard window deliberately has no ImGui items.
  if (!state.closing && (GImGui->ActiveId != state.target_id || GImGui->ActiveIdIsAlive != state.target_id))
  {
    CloseOnScreenKeyboard(false);
    if (!state.open)
      return;
  }

  const ImGuiIO& io = ImGui::GetIO();

  float alpha = 1.0f;
  float position_offset = 0.0f;
  if (state.animation_time_remaining > 0.0f)
  {
    state.animation_time_remaining -= io.DeltaTime;
    if (state.animation_time_remaining <= 0.0f)
    {
      state.animation_time_remaining = 0.0f;
      if (state.closing)
      {
        state.target_id = 0;
        state.open = false;
        state.closing = false;
        return;
      }
    }
    else if (state.closing)
    {
      const float fract = state.animation_time_remaining / ON_SCREEN_KEYBOARD_CLOSE_TIME;
      alpha = fract;
      position_offset = ImCeil(LayoutScale(20.0f) * (1.0f - fract));
    }
    else
    {
      const float fract = Easing::InExpo(state.animation_time_remaining / ON_SCREEN_KEYBOARD_OPEN_TIME);
      alpha = 1.0f - fract;
      position_offset = ImCeil(LayoutScale(50.0f) * fract);
    }
  }

  const ImVec2 window_padding = LayoutScale(100.0f, 20.0f);
  const float window_height = LayoutScale(350.0f);
  const ImVec2 base_background_pos =
    ImVec2(0.0f, io.DisplaySize.y - LayoutScale(LAYOUT_FOOTER_HEIGHT) - window_height - (window_padding.y * 2.0f));
  const ImVec2 background_pos = base_background_pos + ImVec2(0.0f, position_offset);
  const ImVec2 background_size =
    ImVec2(io.DisplaySize.x, io.DisplaySize.y - LayoutScale(LAYOUT_FOOTER_HEIGHT) - base_background_pos.y);

  constexpr ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                                            ImGuiWindowFlags_NoNavInputs | ImGuiWindowFlags_NoNavFocus |
                                            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBackground;

  ImGui::SetNextWindowPos(background_pos, ImGuiCond_Always);
  ImGui::SetNextWindowSize(background_size, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, window_padding);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, window_padding.y);
  ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4());

  if (!ImGui::Begin(ON_SCREEN_KEYBOARD_ID, nullptr, window_flags))
  {
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    return;
  }

  state.active = true;

  // we draw the background ourselves so we can round only the top
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  ImGui::BringWindowToDisplayFront(window);
  ImDrawList* const dl = window->DrawList;
  dl->AddRectFilled(window->Pos, window->Pos + window->Size,
                    ImGui::GetColorU32(MulAlpha(ModAlpha(UIStyle.PopupBackgroundColor, 0.98f), alpha)),
                    window_padding.y, ImDrawFlags_RoundTop);

  ImVec2 content_pos = ImGui::GetCursorScreenPos();
  ImVec2 content_size = ImGui::GetContentRegionAvail();

  const float preview_height = LayoutScale(52.0f);
  const float preview_spacing = LayoutScale(10.0f);
  const ImRect preview_bb(content_pos, content_pos + ImVec2(content_size.x, preview_height));
  dl->AddRectFilled(preview_bb.Min, preview_bb.Max,
                    ImGui::GetColorU32(MulAlpha(UIStyle.PopupFrameBackgroundColor, alpha)),
                    LayoutScale(LAYOUT_WIDGET_FRAME_ROUNDING));

  if (ImGuiInputTextState* input_state = ImGui::GetInputTextState(state.target_id))
  {
    const char* const input_text = input_state->GetText();
    const char* const input_text_end = input_text + input_state->TextLen;
    const int cursor_pos = std::clamp(input_state->GetCursorPos(), 0, input_state->TextLen);

    std::string password_text;
    std::string_view preview_text;
    size_t preview_cursor_pos;
    size_t preview_selection_start;
    size_t preview_selection_end;
    bool preview_selection_includes_eol = false;
    const int selection_start =
      std::clamp(std::min(input_state->GetSelectionStart(), input_state->GetSelectionEnd()), 0, input_state->TextLen);
    const int selection_end =
      std::clamp(std::max(input_state->GetSelectionStart(), input_state->GetSelectionEnd()), 0, input_state->TextLen);
    if (input_state->Flags & ImGuiInputTextFlags_Password)
    {
      const size_t character_count = static_cast<size_t>(ImTextCountCharsFromUtf8(input_text, input_text_end));
      password_text.assign(character_count, '*');
      preview_text = password_text;
      preview_cursor_pos =
        static_cast<size_t>(ImTextCountCharsFromUtf8(input_text, input_text + static_cast<size_t>(cursor_pos)));
      preview_selection_start =
        static_cast<size_t>(ImTextCountCharsFromUtf8(input_text, input_text + static_cast<size_t>(selection_start)));
      preview_selection_end =
        static_cast<size_t>(ImTextCountCharsFromUtf8(input_text, input_text + static_cast<size_t>(selection_end)));
    }
    else
    {
      const char* preview_text_begin = input_text;
      const char* preview_text_end = input_text_end;
      if (input_state->Flags & ImGuiInputTextFlags_Multiline)
      {
        const char* const cursor = input_text + cursor_pos;
        preview_text_begin = cursor;
        while (preview_text_begin > input_text && preview_text_begin[-1] != '\n' && preview_text_begin[-1] != '\r')
          preview_text_begin--;
        preview_text_end = cursor;
        while (preview_text_end < input_text_end && preview_text_end[0] != '\n' && preview_text_end[0] != '\r')
          preview_text_end++;
      }

      preview_text = std::string_view(preview_text_begin, static_cast<size_t>(preview_text_end - preview_text_begin));
      preview_cursor_pos = static_cast<size_t>((input_text + cursor_pos) - preview_text_begin);
      const int preview_text_offset = static_cast<int>(preview_text_begin - input_text);
      preview_selection_start = static_cast<size_t>(
        std::clamp(selection_start - preview_text_offset, 0, static_cast<int>(preview_text.size())));
      preview_selection_end =
        static_cast<size_t>(std::clamp(selection_end - preview_text_offset, 0, static_cast<int>(preview_text.size())));
      const int preview_text_end_offset = static_cast<int>(preview_text_end - input_text);
      preview_selection_includes_eol = preview_text_end < input_text_end &&
                                       selection_start <= preview_text_end_offset &&
                                       selection_end > preview_text_end_offset;
    }

    const ImRect preview_text_bb(preview_bb.Min + LayoutScale(18.0f, 8.0f), preview_bb.Max - LayoutScale(18.0f, 8.0f));
    const float cursor_offset =
      UIStyle.Font
        ->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.NormalFontWeight, std::numeric_limits<float>::max(), 0.0f,
                        preview_text.data(), preview_text.data() + preview_cursor_pos)
        .x;
    const float horizontal_scroll = std::max(cursor_offset - preview_text_bb.GetWidth() + LayoutScale(4.0f), 0.0f);
    const ImVec2 text_pos =
      ImVec2(preview_text_bb.Min.x - horizontal_scroll, preview_text_bb.GetCenter().y - UIStyle.LargeFontSize * 0.5f);

    dl->PushClipRect(preview_text_bb.Min, preview_text_bb.Max, true);
    if (preview_selection_start < preview_selection_end || preview_selection_includes_eol)
    {
      const float selection_offset =
        UIStyle.Font
          ->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.NormalFontWeight, std::numeric_limits<float>::max(), 0.0f,
                          preview_text.data(), preview_text.data() + preview_selection_start)
          .x;
      float selection_width =
        UIStyle.Font
          ->CalcTextSizeA(UIStyle.LargeFontSize, UIStyle.NormalFontWeight, std::numeric_limits<float>::max(), 0.0f,
                          preview_text.data() + preview_selection_start, preview_text.data() + preview_selection_end)
          .x;
      if (preview_selection_includes_eol)
      {
        selection_width += IM_TRUNC(
          UIStyle.Font->GetFontBaked(UIStyle.LargeFontSize, UIStyle.NormalFontWeight)->GetCharAdvance(' ') * 0.5f);
      }

      const bool is_multiline = (input_state->Flags & ImGuiInputTextFlags_Multiline) != 0;
      const float selection_offset_y = is_multiline ? 0.0f : -1.0f;
      const float selection_height = UIStyle.LargeFontSize + (is_multiline ? 0.0f : 3.0f);
      dl->AddRectFilled(text_pos + ImVec2(selection_offset, selection_offset_y),
                        text_pos + ImVec2(selection_offset + selection_width, selection_offset_y + selection_height),
                        MulAlpha(ImGui::GetColorU32(ImGuiCol_TextSelectedBg), alpha));
    }
    dl->AddText(UIStyle.Font, UIStyle.LargeFontSize, UIStyle.NormalFontWeight, text_pos,
                ImGui::GetColorU32(MulAlpha(UIStyle.BackgroundTextColor, alpha)), IMSTR_START_END(preview_text));
    const float cursor_x = text_pos.x + cursor_offset;
    dl->AddLine(ImVec2(cursor_x, preview_text_bb.Min.y), ImVec2(cursor_x, preview_text_bb.Max.y),
                ImGui::GetColorU32(MulAlpha(UIStyle.BackgroundTextColor, alpha)), LayoutScale(2.0f));
    dl->PopClipRect();
  }

  content_pos.y = preview_bb.Max.y + preview_spacing;
  content_size.y -= preview_height + preview_spacing;

  const auto rows = GetOnScreenKeyboardRows();
  const u32 row_count = static_cast<u32>(rows.size());
  const float row_spacing = LayoutScale(7.0f);
  const float key_spacing = LayoutScale(7.0f);
  const float flex_column_count = std::accumulate(rows[0].begin(), rows[0].end(), 0.0f,
                                                  [](const float& acc, const auto& it) { return (it.width + acc); });
  const float unit_width = (content_size.x - key_spacing * (flex_column_count - 1.0f)) / flex_column_count;
  const float row_height =
    (content_size.y - row_spacing * static_cast<float>(row_count - 1)) / static_cast<float>(row_count);

  const ImGuiID id = ImGui::GetID(ON_SCREEN_KEYBOARD_ID);
  ImGuiContext& g = *GImGui;
  const bool activating = ImGui::IsKeyPressed(ImGuiKey_NavGamepadActivate, 0, id);

  const ImVec2 center_text = ImVec2(0.5f, 0.5f);
  for (u32 row_index = 0; row_index < row_count; row_index++)
  {
    const std::span<const OnScreenKeyboardKey> row = rows[row_index];
    float key_x = content_pos.x;
    const float key_y = content_pos.y + static_cast<float>(row_index) * (row_height + row_spacing);

    for (u32 column_index = 0; column_index < row.size(); column_index++)
    {
      const OnScreenKeyboardKey& key = row[column_index];
      const ImRect bb(
        ImVec2(key_x, key_y),
        ImVec2(key_x + unit_width + ((unit_width + key_spacing) * (key.width - 1.0f)), key_y + row_height));
      const bool enabled = IsOnScreenKeyboardKeyEnabled(key);
      const bool highlighted = (key.action == OnScreenKeyboardAction::ToggleCase && state.uppercase) ||
                               (key.action == OnScreenKeyboardAction::TogglePage && state.symbols);
      const bool selected =
        (state.selected_row == static_cast<s32>(row_index) && state.selected_column == static_cast<s32>(column_index));

      const ImVec4 background =
        enabled ? (selected ? DarkerColor(UIStyle.SecondaryStrongColor, activating ? 0.8f : 1.0f) :
                              (highlighted ? UIStyle.PrimaryLightColor : UIStyle.PopupFrameBackgroundColor)) :
                  DarkerColor(UIStyle.PopupBackgroundColor, 1.5f);
      dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(MulAlpha(background, alpha)),
                        LayoutScale(LAYOUT_MENU_ITEM_BORDER_ROUNDING));

      char character_label[2] = {key.character, 0};
      if (state.uppercase && character_label[0] >= 'a' && character_label[0] <= 'z')
        character_label[0] = static_cast<char>(character_label[0] - ('a' - 'A'));

      std::string_view label;
      if (key.action == OnScreenKeyboardAction::Character && key.character != ' ')
        label = character_label;
      else
        label = key.label;

      RenderShadowedTextClipped(
        dl, UIStyle.Font, UIStyle.LargeFontSize, UIStyle.BoldFontWeight, bb.Min, bb.Max,
        ImGui::GetColorU32(MulAlpha(
          enabled ? (selected ? UIStyle.AccentTextColor : UIStyle.BackgroundTextColor) : UIStyle.DisabledColor, alpha)),
        label, nullptr, center_text);
      key_x = bb.Max.x + key_spacing;
    }
  }

  ImGui::End();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
}

void FullscreenUI::FinishOnScreenKeyboard()
{
  // Clear out unused on-screen keyboards.
  if (!std::exchange(s_state.on_screen_keyboard.active, false))
  {
    CloseOnScreenKeyboard(false);
    return;
  }

  // Override any dialog specific footer text. We have to do this here because the callers can override it before then.
  SetFullscreenFooterText(std::array{
    std::make_pair(ICON_PF_XBOX_DPAD, FSUI_VSTR("Select Key")),
    std::make_pair(ICON_PF_LEFT_SHOULDER_LB ICON_PF_RIGHT_SHOULDER_RB, FSUI_VSTR("Move Cursor")),
    std::make_pair(ICON_PF_BUTTON_Y, FSUI_VSTR("Toggle Case")), std::make_pair(ICON_PF_BUTTON_X, FSUI_VSTR("Delete")),
    std::make_pair(ICON_PF_BUTTON_A, FSUI_VSTR("Select")), std::make_pair(ICON_PF_BUTTON_B, FSUI_VSTR("Cancel"))});
}

std::span<const char* const> FullscreenUI::GetThemeNames()
{
  return s_theme_names;
}

std::span<const char* const> FullscreenUI::GetThemeDisplayNames()
{
  return s_theme_display_names;
}

std::vector<std::string_view> FullscreenUI::GetLocalizedThemeDisplayNames()
{
  std::vector<std::string_view> ret;
  ret.reserve(std::size(s_theme_display_names));
  for (const char* name : s_theme_display_names)
    ret.push_back(TRANSLATE_SV("FullscreenUI", name));
  return ret;
}

void FullscreenUI::UpdateTheme()
{
  TinyString theme = Core::GetBaseTinyStringSettingValue(Settings::UI_SECTION_NAME, "FullscreenUITheme",
                                                         Host::GetDefaultFullscreenUITheme());
  if (theme.empty())
    theme = Host::GetDefaultFullscreenUITheme();

  if (theme == "AMOLED")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xf0f0f0, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x0c0c0c, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x212121, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x313131, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x313131, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x0a0a0a, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x404040, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d8d8d, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x676767, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x666666, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x191919, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x474747, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x282828, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "CobaltSky")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x2b3760, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xf0f0f0, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x3b54ac, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x2b3760, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x3b54ac, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x3b54ac, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x202e5a, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x3b54ac, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d8d8d, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x676767, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x6172ad, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x245dda, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x3a3d7b, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x2d4183, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "GreyMatter")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x353944, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xf0f0f0, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x484d57, 0xff);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x313131, 0xf2);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x212121, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x484d57, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x292d35, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x484d57, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d8d8d, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x676767, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x5c6a80, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x191919, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x2a2e36, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x282828, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "PinkyPals")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0xd692a9, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xe05885, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xdc6c68, 0xff);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0xe05885, 0xf2);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0xeba0b9, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xdc6c68, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0xffaec9, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0xe05885, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0xeba0b9, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x4b4b4b, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0xeba0b9, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0xe05885, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0xe05885, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0xab5451, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0xd86a66, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 0);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = false;
  }
  else if (theme == "GreenGiant")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0xd0da91, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xf0f0f0, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xd4a55e, 0xff);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0xe3e9bd, 0xf2);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0xd0da91, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xd4a55e, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0xD5DE2E, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0xd4a55e, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0xb0c400, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x6b6753, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0xca964b, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x523213, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x523213, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0xD5DE2E, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 0);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = false;
  }
  else if (theme == "DarkOcean")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x1b1b1b, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xf0f0f0, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x2a4e8f, 0xff);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x313131, 0xf2);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x212121, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x2a4e8f, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x121212, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x315ba6, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x121212, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d8d8d, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x676767, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x3462b3, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x447de6, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x2a2e36, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x282828, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "DarkRuby")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x1b1b1b, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xf0f0f0, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xab2720, 0xff);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x313131, 0xf2);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x212121, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xab2720, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x121212, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0xb52922, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d8d8d, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x676767, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0xcf2f27, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0xdc143c, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x2a2e36, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x282828, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "PurpleRain")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x341d56, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xa78936, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x8a702a, 0xff);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x341d56, 0xf2);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x532f8a, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x8a702a, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x49297a, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x653aab, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x462876, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d8d8d, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x523a74, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x8d65ca, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0xab5451, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x8e65cb, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "Light")
  {
    // light
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0xc8c8c8, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xe1e2e1, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xe1e2e1, 0xc0);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0xd8d8d8, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0xc8c8c8, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xf1f2f1, 0xc0);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x2a3e78, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x235cd9, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x1d2953, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x444444, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x8e8e8e, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x2a3e78, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x464db1, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0xc0cfff, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0xf1f1f1, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 0);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = false;
  }
  else if (theme == "MemoryCard")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0xd8d4cd, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0x302e2b, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0x8a8177, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xc9c0b6, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0xeae7e1, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0xf4f1eb, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xc9c0b6, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0xf4f1eb, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0xc9c0b6, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0xd8d4cd, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0x302e2b, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x615951, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0xa44220, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0x8a8177, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0xcd9270, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0xa44220, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0xc9c0b6, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0x302e2b, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0xeae7e1, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0x302e2b, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 36);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = false;
  }
  else if (theme == "NightGarden")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x172b26, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xe1ece4, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0x526c60, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x314b41, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x253b34, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x1c322b, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x314b41, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x1c322b, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x314b41, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x172b26, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xe1ece4, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0xa3b8ac, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x87cfad, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0x526c60, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x426251, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x87cfad, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x314b41, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xe1ece4, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x253b34, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xe1ece4, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "Newsprint")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0xf3eddf, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0x332e28, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0x978979, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xe0d5c4, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0xfffaef, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0xece3d4, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xe0d5c4, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0xece3d4, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0xe0d5c4, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0xf3eddf, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0x332e28, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x6e6255, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x2c4a63, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0x978979, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x9db3c1, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x2c4a63, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0xe0d5c4, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0x332e28, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0xfffaef, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0x332e28, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 36);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = false;
  }
  else if (theme == "MidnightAmber")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x212121, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xeef1f7, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0x2a3452, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x27314e, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x111829, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x141b2d, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x27314e, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x10172a, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x2a3452, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x05080f, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xeef1f7, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x6f7891, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0xffd27a, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xeef1f7, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x141b2d, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0xf2b33d, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x1c2540, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xeef1f7, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x141b2d, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xeef1f7, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "HighContrast")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x3a3a00, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x1a1a1a, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x2b2b2b, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x3a3a00, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x3a3a00, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x1a1a1a, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0xb8b8b8, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0xffff00, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x4a4a00, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x9a9a00, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x3a3a00, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x1a1a1a, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else if (theme == "Glacier")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0xdfe6ec, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0x1f2a33, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0x8496a4, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0xc3d6e3, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0xf4f7fa, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0xe9eff4, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0xc3d6e3, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0xfbfdfe, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0xc3d6e3, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0xdfe6ec, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0x1f2a33, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x5f6c77, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x1f5f85, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0x8496a4, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x8dbbd6, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x1f5f85, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0xc3d6e3, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0x1f2a33, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0xf4f7fa, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0x1f2a33, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 36);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = false;
  }
  else if (theme == "Synthwave")
  {
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x17122b, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xf3ecff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0x55489a, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x45286f, 0xff);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x1e1838, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x2a2250, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x45286f, 0xff);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x1e1838, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x3a2f6b, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x120e22, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xf3ecff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0x8d83ad, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x5fe3f0, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0x55489a, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x8f2479, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0xff4fb8, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x3a2f6b, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xf3ecff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x241d44, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xf3ecff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }
  else
  {
    // dark
    UIStyle.BackgroundColor = HEX_TO_IMVEC4(0x212121, 0xff);
    UIStyle.BackgroundTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.BackgroundLineColor = HEX_TO_IMVEC4(0xaaaaaa, 0xff);
    UIStyle.BackgroundHighlight = HEX_TO_IMVEC4(0x4b4b4b, 0xc0);
    UIStyle.PopupBackgroundColor = HEX_TO_IMVEC4(0x212121, 0xf2);
    UIStyle.PopupFrameBackgroundColor = HEX_TO_IMVEC4(0x313131, 0xf2);
    UIStyle.PopupHighlight = HEX_TO_IMVEC4(0x4b4b4b, 0xf2);
    UIStyle.PrimaryColor = HEX_TO_IMVEC4(0x2e2e2e, 0xff);
    UIStyle.PrimaryLightColor = HEX_TO_IMVEC4(0x484848, 0xff);
    UIStyle.PrimaryDarkColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.PrimaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.DisabledColor = HEX_TO_IMVEC4(0xaaaaaa, 0xff);
    UIStyle.TextHighlightColor = HEX_TO_IMVEC4(0x90caf9, 0xff);
    UIStyle.PrimaryLineColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.SecondaryColor = HEX_TO_IMVEC4(0x0d47a1, 0xff);
    UIStyle.SecondaryStrongColor = HEX_TO_IMVEC4(0x63a4ff, 0xff);
    UIStyle.SecondaryWeakColor = HEX_TO_IMVEC4(0x002171, 0xff);
    UIStyle.SecondaryTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ToastBackgroundColor = HEX_TO_IMVEC4(0x282828, 0xff);
    UIStyle.ToastTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
    UIStyle.ShadowColor = IM_COL32(0, 0, 0, 100);
    UIStyle.BlurBackgroundWeight = 0.25f;
    UIStyle.IsDarkTheme = true;
  }

  UIStyle.BackgroundShaderTint = UIStyle.SecondaryStrongColor;
  if (theme == "MemoryCard")
    UIStyle.BackgroundShaderTint = HEX_TO_IMVEC4(0x777b80, 0xff);
  else if (theme == "Newsprint")
    UIStyle.BackgroundShaderTint = HEX_TO_IMVEC4(0x8c7a5c, 0xff);
  else if (theme == "HighContrast")
    UIStyle.BackgroundShaderTint = HEX_TO_IMVEC4(0x404040, 0xff);
  UIStyle.MenuFocusBorderColor = DarkerColor(UIStyle.BackgroundHighlight, 2.0f);
  if (theme == "MemoryCard" || theme == "NightGarden" || theme == "Newsprint" || theme == "Glacier" ||
      theme == "Synthwave")
  {
    UIStyle.MenuFocusBorderColor = UIStyle.SecondaryStrongColor;
  }
  else if (theme == "HighContrast")
  {
    UIStyle.MenuFocusBorderColor = HEX_TO_IMVEC4(0xffff00, 0xff);
  }

  // Semantic colours, derived so every theme gets them.
  UIStyle.SurfaceColor = UIStyle.BackgroundColor;
  // DarkerColor() inverts the factor for light themes, so this is x1.4 for dark and x0.92 for light
  UIStyle.SurfaceRaisedColor = DarkerColor(UIStyle.BackgroundColor, UIStyle.IsDarkTheme ? 1.4f : (1.0f / 0.92f));
  UIStyle.BorderColor = ModAlpha(UIStyle.BackgroundLineColor, 0.15f);
  UIStyle.MutedTextColor = ModAlpha(UIStyle.BackgroundTextColor, 0.6f);
  UIStyle.AccentColor = UIStyle.SecondaryStrongColor;
  UIStyle.AccentTextColor = UIStyle.SecondaryTextColor;
  UIStyle.MenuGradientLighten = 0.06f;
  UIStyle.MenuGradientDarken = UIStyle.IsDarkTheme ? 0.18f : 0.07f;
  if (theme == "AMOLED")
    UIStyle.AccentColor = HEX_TO_IMVEC4(0x737373, 0xff);
  else if (theme == "GreyMatter")
    UIStyle.AccentColor = HEX_TO_IMVEC4(0xa8b7ce, 0xff);
  else if (theme == "GreenGiant")
    UIStyle.AccentTextColor = HEX_TO_IMVEC4(0xffffff, 0xff);
  else if (theme == "MemoryCard" || theme == "Newsprint" || theme == "Glacier")
    UIStyle.AccentTextColor = HEX_TO_IMVEC4(0xfffaf2, 0xff);
  else if (theme == "Dark")
    UIStyle.AccentTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
  else if (theme == "NightGarden" || theme == "Synthwave")
    UIStyle.AccentTextColor = UIStyle.BackgroundColor;
  else if (theme == "HighContrast")
  {
    UIStyle.MutedTextColor = ModAlpha(UIStyle.BackgroundTextColor, 0.8f);
    UIStyle.AccentColor = HEX_TO_IMVEC4(0xffff00, 0xff);
    UIStyle.AccentTextColor = HEX_TO_IMVEC4(0x000000, 0xff);
    UIStyle.MenuGradientLighten = 0.0f;
    UIStyle.MenuGradientDarken = 0.0f;
  }
  else if (theme == "MidnightAmber")
    UIStyle.AccentTextColor = HEX_TO_IMVEC4(0x1a1305, 0xff);

  UpdateTextStyles();
}
