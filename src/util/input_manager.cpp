// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "input_manager.h"
#include "imgui_manager.h"
#include "input_manager_private.h"
#include "input_source.h"
#include "translation.h"

#include "core/controller.h"
#include "core/core.h"
#include "core/fullscreenui.h"
#include "core/host.h"
#include "core/settings.h"
#include "core/system.h"
#include "core/system_private.h"
#include "core/video_thread.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/thirdparty/SmallVector.h"
#include "common/threading.h"
#include "common/timer.h"

#include "IconsFontAwesome.h"
#include "IconsPromptFont.h"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

#ifdef _WIN32
#include "common/windows_headers.h"
#include <cfgmgr32.h>
#include <initguid.h> // Must come before hidclass.h/ntddmou.h to define the GUIDs.

#include <hidclass.h>
#include <ntddmou.h>
#endif

LOG_CHANNEL(InputManager);

const char* const InputManager::SOURCES_CONFIG_SECTION = "InputSources";

const char* InputSettingInfo::StringDefaultValue() const
{
  return default_value ? default_value : "";
}

bool InputSettingInfo::BooleanDefaultValue() const
{
  return default_value ? StringUtil::FromChars<bool>(default_value).value_or(false) : false;
}

s32 InputSettingInfo::IntegerDefaultValue() const
{
  return default_value ? StringUtil::FromChars<s32>(default_value).value_or(0) : 0;
}

s32 InputSettingInfo::IntegerMinValue() const
{
  static constexpr s32 fallback_value = std::numeric_limits<s32>::min();
  return min_value ? StringUtil::FromChars<s32>(min_value).value_or(fallback_value) : fallback_value;
}

s32 InputSettingInfo::IntegerMaxValue() const
{
  static constexpr s32 fallback_value = std::numeric_limits<s32>::max();
  return max_value ? StringUtil::FromChars<s32>(max_value).value_or(fallback_value) : fallback_value;
}

s32 InputSettingInfo::IntegerStepValue() const
{
  static constexpr s32 fallback_value = 1;
  return step_value ? StringUtil::FromChars<s32>(step_value).value_or(fallback_value) : fallback_value;
}

float InputSettingInfo::FloatDefaultValue() const
{
  return default_value ? StringUtil::FromChars<float>(default_value).value_or(0.0f) : 0.0f;
}

float InputSettingInfo::FloatMinValue() const
{
  static constexpr float fallback_value = std::numeric_limits<float>::min();
  return min_value ? StringUtil::FromChars<float>(min_value).value_or(fallback_value) : fallback_value;
}

float InputSettingInfo::FloatMaxValue() const
{
  static constexpr float fallback_value = std::numeric_limits<float>::max();
  return max_value ? StringUtil::FromChars<float>(max_value).value_or(fallback_value) : fallback_value;
}

float InputSettingInfo::FloatStepValue() const
{
  static constexpr float fallback_value = 0.1f;
  return step_value ? StringUtil::FromChars<float>(step_value).value_or(fallback_value) : fallback_value;
}

void InputSettingInfo::CopyValue(SettingsInterface* dest_si, const SettingsInterface& src_si, const char* section) const
{
  switch (type)
  {
    case InputSettingInfo::Type::Boolean:
      dest_si->CopyBoolValue(src_si, section, name);
      break;
    case InputSettingInfo::Type::Integer:
    case InputSettingInfo::Type::IntegerList:
      dest_si->CopyIntValue(src_si, section, name);
      break;
    case InputSettingInfo::Type::Float:
      dest_si->CopyFloatValue(src_si, section, name);
      break;
    case InputSettingInfo::Type::String:
    case InputSettingInfo::Type::Path:
      dest_si->CopyStringValue(src_si, section, name);
      break;
    default:
      break;
  }
}

namespace InputManager {

// ------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------

enum : u32
{
  FIRST_EXTERNAL_INPUT_SOURCE = static_cast<u32>(InputSourceType::Pointer) + 1u,
  LAST_EXTERNAL_INPUT_SOURCE = static_cast<u32>(InputSourceType::Count),
};

/// Delay before showing any controller connected notifications after startup.
static constexpr float DEVICE_CONNECTED_NOTIFICATION_DELAY = 5.0f;

// ------------------------------------------------------------------------
// Forward Declarations (for static qualifier)
// ------------------------------------------------------------------------
static bool GetInputSourceDefaultEnabled(InputSourceType type);
static std::optional<InputBindingKey> ParseHostKeyboardKey(std::string_view source, std::string_view sub_binding);
static std::optional<InputBindingKey> ParsePointerKey(std::string_view source, std::string_view sub_binding);

static std::optional<InputBindingKey> ParseInputBindingKey(std::string_view binding);
static bool ParseBindingAndGetSource(std::string_view binding, InputBindingKey* key, InputSource** source);
static SmallString InternalConvertInputBindingKeyToString(InputBindingType binding_type, InputBindingKey key);
static void PrettifyInputBindingPart(std::string_view binding, bool allow_icon, BindingIconMappingFunction mapper,
                                     SmallString& ret, bool& changed);
static void AddBindings(const std::vector<std::string>& bindings, bool activate_when_captured,
                        const InputEventHandler& handler);
static void AddBinding(std::string_view binding, bool activate_when_captured, const InputEventHandler& handler);
static bool UpdatePointerCount();

static bool IsAxisHandler(const InputEventHandler& handler);
static float ApplySingleBindingScale(float sensitivity, float deadzone, float value);

static void AddHotkeyBindings(const SettingsInterface& si);
static void AddPadBindings(const SettingsInterface& si, const std::string& section, u32 pad,
                           const ControllerInfo& cinfo);
static void InternalReloadBindings(const SettingsInterface& binding_si, const SettingsInterface& hotkey_binding_si);
static void SynchronizePadEffectBindings(InputBindingKey key);
static void UpdateContinuedVibration();
static void InternalPauseVibration();
static void InternalClearEffects();
static void GenerateRelativeMouseEvents();
[[maybe_unused]] static void ReloadDevices();

static bool ShouldMaskBackgroundInput(InputBindingKey key);
static bool DoBindingCaptureEvent(InputBindingKey key, float value, GenericInputBinding generic_key);
static void InvokeBindingCaptureCallback(bool completed);
static bool PreprocessEvent(InputBindingKey key, float value, GenericInputBinding generic_key);
static bool ProcessEvent(InputBindingKey key, float value, bool skip_button_handlers);
template<typename Predicate>
static void ClearBindState(Predicate&& matches);

static void LoadMacroButtonConfig(const SettingsInterface& si, const std::string& section, u32 pad,
                                  const ControllerInfo& cinfo);
static void AdvanceMacroButton(MacroButton& mb);
static void ReleaseMacroButton(MacroButton& mb, size_t num_actions = std::numeric_limits<size_t>::max());
static void UpdateMacroButtons();

static Threading::SharedLockGuard GetSourcesReadLock();
static bool IsInputSourceEnabled(const SettingsInterface& si, InputSourceType type);
static bool UpdateInputSourceState(const SettingsInterface& si, std::unique_lock<Threading::Mutex>& settings_lock,
                                   InputSourceType type, std::unique_ptr<InputSource> (*factory_function)());
static void ReloadSources(const SettingsInterface& sources_si, std::unique_lock<Threading::Mutex>& settings_lock);

static const KeyCodeData* FindKeyCodeData(u32 usb_code);

#ifdef _WIN32
static DWORD WINAPI DeviceNotificationCallback(HCMNOTIFICATION hNotify, PVOID Context, CM_NOTIFY_ACTION Action,
                                               PCM_NOTIFY_EVENT_DATA EventData, DWORD EventDataSize);
static void RegisterDeviceNotificationHandle();
static void UnregisterDeviceNotificationHandle();
#endif

// ------------------------------------------------------------------------
// Tracking host mouse movement and turning into relative events
// 4 axes: pointer left/right, wheel vertical/horizontal. Last/Next/Normalized.
// ------------------------------------------------------------------------
static constexpr const std::array<const char*, static_cast<u8>(InputPointerAxis::Count)> s_pointer_axis_names = {{
  TRANSLATE_NOOP("InputManager", "X"),
  TRANSLATE_NOOP("InputManager", "Y"),
  TRANSLATE_NOOP("InputManager", "WheelX"),
  TRANSLATE_NOOP("InputManager", "WheelY"),
}};
static constexpr const std::array<const char*, 3> s_pointer_button_names = {{
  TRANSLATE_NOOP("InputManager", "LeftButton"),
  TRANSLATE_NOOP("InputManager", "RightButton"),
  TRANSLATE_NOOP("InputManager", "MiddleButton"),
}};

// ------------------------------------------------------------------------
// Local Variables
// ------------------------------------------------------------------------

namespace {

/// An input seen by the binding capture.
struct BindingCaptureInput
{
  InputBindingKey key;
  float initial_value;
  float extreme_value;
  float last_value;
  bool armed;
};

/// An input which is mapped to a pad bind while recording a macro.
struct MacroRecordingKey
{
  InputBindingKey key;
  u32 bind_index;
  float scale;
  float deadzone;
};

struct State
{
  BindingMap binding_map;
  VibrationBindingArray pad_vibration_array;
  PadLEDBindingArray pad_led_array;
  std::vector<MacroButton> macro_buttons;
  std::vector<std::pair<u32, PointerMoveCallback>> pointer_move_callbacks;

  // Input sources. Keyboard/mouse don't exist here.
  std::array<std::unique_ptr<InputSource>, static_cast<u32>(InputSourceType::Count)> input_sources;

  // Only written on the core thread, but read from any thread. Each value is read on its own and doesn't publish any
  // other data, so relaxed ordering is enough.
  std::array<std::array<std::atomic<float>, static_cast<u8>(InputPointerAxis::Count)>,
             InputManager::MAX_POINTER_DEVICES>
    host_pointer_positions;
  std::array<std::array<PointerAxisState, static_cast<u8>(InputPointerAxis::Count)>, InputManager::MAX_POINTER_DEVICES>
    pointer_state;
  std::array<float, static_cast<u8>(InputPointerAxis::Count)> pointer_axis_scale;

  bool application_in_background = false;
  bool ignore_input_events = false;
  bool sensor_polling_enabled = false;
  bool has_pointer_device_bindings = false;
  bool relative_mouse_mode = false;
  bool relative_mouse_mode_active = false;
  bool hide_host_mouse_cursor = false;
  bool hide_host_mouse_cursor_active = false;
  InputBindingKey paused_by_controller_disconnection = INVALID_BINDING_KEY;
  std::atomic<GamepadButtonType> last_gamepad_button_type{GamepadButtonType::Unknown};

  // Binding capture (for setting bindings), which intercepts events before the normal bindings while it's running.
  // Inputs moved past the threshold join binding_capture_keys as a chord, which is complete when one of them returns to
  // rest.
  bool binding_capture_running = false;
  bool binding_capture_completed = false;
  bool binding_capture_sensors = false;
  bool binding_capture_pointer = false;
  std::vector<BindingCaptureInput> binding_capture_inputs;
  std::vector<InputBindingKey> binding_capture_keys;
  InputManager::BindingCaptureCallback binding_capture_callback;
  std::vector<MacroRecordingKey> macro_recording_keys;
  std::vector<std::pair<u32, float>> macro_recording_last_values;
  InputManager::MacroRecordingCallback macro_recording_callback;
  Timer::Value macro_recording_start_time = 0;
  double macro_recording_frame_rate = 0.0;

#ifdef _WIN32
  // Only written on the core thread, but read from any thread. It only bounds loops over fixed-size arrays and doesn't
  // publish any other data, so relaxed ordering is enough.
  std::atomic<u32> pointer_count{0};
  std::atomic_bool raw_input_enabled{false};

  // Device notification handle for Windows.
  std::atomic_bool device_notification_reload_pending{false};
  HCMNOTIFICATION device_notification_handle = nullptr;

#endif

  //
  // The sources mutex protects source state when it is read by multiple threads.
  // When the exclusive lock is acquired, a source is updating its internal controller list and it is
  // not safe for another thread to read. As such, the write lock is only acquired on the core thread.
  // Public functions to InputManager will take the shared lock when they want to read aforementioned
  // data. Core thread functions do not need to acquire the shared lock, because doing so puts us at
  // risk of deadlocking from recursive locking. However, if public functions are called on the core
  // thread, taking the shared lock briefly will be fine.
  //
  // Each function has a Threading: comment at the beginning which states what data it accesses.
  //
  Threading::SharedMutex sources_mutex;
};

} // namespace

ALIGN_TO_CACHE_LINE static State s_state;

static constexpr const std::array s_key_code_data = {
#ifdef _WIN32
#define KEY_ENTRY(ename, usb, evdev, xkb, win, mac, name, icon_name) KeyCodeData{usb, win, name, icon_name},
#elifdef __APPLE__
#define KEY_ENTRY(ename, usb, evdev, xkb, win, mac, name, icon_name) KeyCodeData{usb, mac, name, icon_name},
#elifdef __linux__
#define KEY_ENTRY(ename, usb, evdev, xkb, win, mac, name, icon_name) KeyCodeData{usb, xkb, name, icon_name},
#endif
#include "common/thirdparty/usb_key_code_data.inl"
#undef KEY_ENTRY
};

static constexpr const std::array s_legacy_key_names = {
#define KEY_ENTRY(old, new) std::pair<std::string_view, std::string_view>(old, new)
  KEY_ENTRY("Alt", "LeftAlt"),
  KEY_ENTRY("Apostrophe", "Quote"),
  KEY_ENTRY("Control", "LeftControl"),
  KEY_ENTRY("Down", "DownArrow"),
  KEY_ENTRY("Left", "LeftArrow"),
  KEY_ENTRY("Menu", "ContextMenu"),
  KEY_ENTRY("NumpadAsterisk", "NumpadMultiply"),
  KEY_ENTRY("NumpadMinus", "NumpadSubtract"),
  KEY_ENTRY("NumpadPeriod", "NumpadDecimal"),
  KEY_ENTRY("NumpadPlus", "NumpadAdd"),
  KEY_ENTRY("NumpadReturn", "NumpadEnter"),
  KEY_ENTRY("NumpadSlash", "NumpadDivide"),
  KEY_ENTRY("QuoteLeft", "Backquote"),
  KEY_ENTRY("Return", "Enter"),
  KEY_ENTRY("Right", "RightArrow"),
  KEY_ENTRY("Shift", "LeftShift"),
  KEY_ENTRY("Up", "UpArrow"),
#undef KEY_ENTRY
};

} // namespace InputManager

ForceFeedbackDevice::~ForceFeedbackDevice() = default;

// ------------------------------------------------------------------------
// Binding Parsing
// ------------------------------------------------------------------------

std::vector<std::string_view> InputManager::SplitChord(std::string_view binding)
{
  // Threading: Only called by AddBinding(), which is on the core thread.

  std::vector<std::string_view> parts;

  // under an if for RVO
  if (!binding.empty())
  {
    std::string_view::size_type last = 0;
    std::string_view::size_type next;
    while ((next = binding.find('&', last)) != std::string_view::npos)
    {
      if (last != next)
      {
        std::string_view part(StringUtil::StripWhitespace(binding.substr(last, next - last)));
        if (!part.empty())
          parts.push_back(std::move(part));
      }
      last = next + 1;
    }
    if (last < (binding.size() - 1))
    {
      std::string_view part(StringUtil::StripWhitespace(binding.substr(last)));
      if (!part.empty())
        parts.push_back(std::move(part));
    }
  }

  return parts;
}

bool InputManager::SplitBinding(std::string_view binding, std::string_view* source, std::string_view* sub_binding)
{
  // Threading: Only called by parse functions, which are either on the core thread or have the lock.

  const std::string_view::size_type slash_pos = binding.find('/');
  if (slash_pos == std::string_view::npos)
  {
    WARNING_LOG("Malformed binding: '{}'", binding);
    return false;
  }

  *source = std::string_view(binding).substr(0, slash_pos);
  *sub_binding = std::string_view(binding).substr(slash_pos + 1);
  return true;
}

std::optional<InputBindingKey> InputManager::ParseInputBindingKey(std::string_view binding)
{
  // Threading: Only called by AddBinding(), which is on the core thread.

  std::string_view source, sub_binding;
  if (!SplitBinding(binding, &source, &sub_binding))
    return std::nullopt;

  // lameee, string matching
  if (source.starts_with("Keyboard"))
  {
    return ParseHostKeyboardKey(source, sub_binding);
  }
  else if (source.starts_with("Pointer"))
  {
    return ParsePointerKey(source, sub_binding);
  }
  else
  {

    for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
    {
      if (s_state.input_sources[i])
      {
        std::optional<InputBindingKey> key = s_state.input_sources[i]->ParseKeyString(source, sub_binding);
        if (key.has_value())
          return key;
      }
    }
  }

  return std::nullopt;
}

bool InputManager::ParseBindingAndGetSource(std::string_view binding, InputBindingKey* key, InputSource** source)
{
  // Threading: Only called by AddBindingAndGetSource(), which is on the core thread.

  std::string_view source_string, sub_binding;
  if (!SplitBinding(binding, &source_string, &sub_binding))
    return false;

  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i])
    {
      std::optional<InputBindingKey> parsed_key = s_state.input_sources[i]->ParseKeyString(source_string, sub_binding);
      if (parsed_key.has_value())
      {
        *key = parsed_key.value();
        *source = s_state.input_sources[i].get();
        return true;
      }
    }
  }

  return false;
}

SmallString InputManager::ConvertInputBindingKeyToString(InputBindingType binding_type, InputBindingKey key)
{
  // Threading: Can be called on other threads.
  const auto lock = GetSourcesReadLock();

  return InternalConvertInputBindingKeyToString(binding_type, key);
}

SmallString InputManager::InternalConvertInputBindingKeyToString(InputBindingType binding_type, InputBindingKey key)
{
  // Threading: Called by ConvertInputBindingKeyToString() and ConvertInputBindingKeysToString() which hold a read lock.

  if (binding_type == InputBindingType::Pointer || binding_type == InputBindingType::RelativePointer ||
      binding_type == InputBindingType::Device)
  {
    // pointer and device bindings don't have a data part
    if (key.source_type == InputSourceType::Pointer)
    {
      return GetPointerDeviceName(key.source_index);
    }
    else if (key.source_type < InputSourceType::Count && s_state.input_sources[static_cast<u32>(key.source_type)])
    {
      // This assumes that it always follows the Type/Binding form.
      SmallString ret = s_state.input_sources[static_cast<size_t>(key.source_type)]->ConvertKeyToString(key);
      if (const s32 pos = ret.find('/'); pos > 0)
        ret.erase(pos);

      return ret;
    }
  }
  else
  {
    if (key.source_type == InputSourceType::Keyboard)
    {
      if (const char* key_code_string = ConvertHostKeyboardCodeToString(key.data))
        return SmallString::from_format("Keyboard/{}", key_code_string);
    }
    else if (key.source_type == InputSourceType::Pointer)
    {
      if (key.source_subtype == InputSubclass::PointerButton)
      {
        if (key.data < s_pointer_button_names.size())
          return SmallString::from_format("Pointer-{}/{}", u32{key.source_index}, s_pointer_button_names[key.data]);
        else
          return SmallString::from_format("Pointer-{}/Button{}", u32{key.source_index}, key.data);
      }
      else if (key.source_subtype == InputSubclass::PointerAxis)
      {
        return SmallString::from_format("Pointer-{}/{}{:c}", u32{key.source_index}, s_pointer_axis_names[key.data],
                                        key.modifier == InputModifier::Negate ? '-' : '+');
      }
    }
    else if (key.source_type < InputSourceType::Count && s_state.input_sources[static_cast<u32>(key.source_type)])
    {
      return s_state.input_sources[static_cast<size_t>(key.source_type)]->ConvertKeyToString(key);
    }
  }

  return {};
}

SmallString InputManager::ConvertInputBindingKeysToString(InputBindingType binding_type, const InputBindingKey* keys,
                                                          size_t num_keys)
{
  if (num_keys == 0)
    return {};

  // Threading: Can be called on other threads.
  const auto lock = GetSourcesReadLock();

  // can't have a chord of devices/pointers, so only take the first.
  // also fast path for a single binding, most cases
  if (num_keys == 1 || binding_type == InputBindingType::Pointer || binding_type == InputBindingType::RelativePointer ||
      binding_type == InputBindingType::Device)
  {
    return InternalConvertInputBindingKeyToString(binding_type, keys[0]);
  }

  SmallString ret;
  for (size_t i = 0; i < num_keys; i++)
  {
    const SmallString keystr = InternalConvertInputBindingKeyToString(binding_type, keys[i]);
    if (keystr.empty())
      return ret;

    if (!ret.empty())
      ret.append(" & ");

    ret.append(keystr);
  }

  return ret;
}

bool InputManager::PrettifyInputBinding(SmallStringBase& binding, bool allow_icon,
                                        BindingIconMappingFunction mapper /*= nullptr*/)
{
  // Threading: Does not access any source state.

  if (binding.empty())
    return false;

  mapper = mapper ? mapper : [](std::string_view v) { return v; };

  const std::string_view binding_view = binding.view();

  SmallString ret;
  bool changed = false;

  std::string_view::size_type last = 0;
  std::string_view::size_type next;
  while ((next = binding_view.find('&', last)) != std::string_view::npos)
  {
    if (last != next)
    {
      const std::string_view part = StringUtil::StripWhitespace(binding_view.substr(last, next - last));
      if (!part.empty())
      {
        if (!ret.empty())
          ret.append(" + ");
        PrettifyInputBindingPart(part, allow_icon, mapper, ret, changed);
      }
    }
    last = next + 1;
  }
  if (last < (binding_view.size() - 1))
  {
    const std::string_view part = StringUtil::StripWhitespace(binding_view.substr(last));
    if (!part.empty())
    {
      if (!ret.empty())
        ret.append(" + ");
      PrettifyInputBindingPart(part, allow_icon, mapper, ret, changed);
    }
  }

  if (changed)
    binding = ret;

  return changed;
}

void InputManager::PrettifyInputBindingPart(const std::string_view binding, bool allow_icon,
                                            BindingIconMappingFunction mapper, SmallString& ret, bool& changed)
{
  // Threading: Does not access any source state in the non-source part.
  std::string_view source, sub_binding;
  if (!SplitBinding(binding, &source, &sub_binding))
    return;

  // lameee, string matching
  if (source.starts_with("Keyboard"))
  {
    std::optional<InputBindingKey> key = ParseHostKeyboardKey(source, sub_binding);
    if (key.has_value())
    {
      const char* icon = ConvertHostKeyboardCodeToIcon(key->data);
      if (icon && allow_icon)
      {
        ret.append(icon);
        changed = true;
        return;
      }
      else
      {
        if (const char* key_code_string = ConvertHostKeyboardCodeToString(key->data))
        {
          ret.append_format(TRANSLATE_FS("InputManager", "Keyboard/{}"), key_code_string);
          changed = true;
          return;
        }
      }
    }
  }
  else if (source.starts_with("Pointer"))
  {
    const std::optional<InputBindingKey> key = ParsePointerKey(source, sub_binding);
    if (key.has_value())
    {
      if (key->source_subtype == InputSubclass::PointerButton)
      {
        static constexpr const char* button_icons[] = {
          ICON_PF_MOUSE_BUTTON_1, ICON_PF_MOUSE_BUTTON_2, ICON_PF_MOUSE_BUTTON_3,
          ICON_PF_MOUSE_BUTTON_4, ICON_PF_MOUSE_BUTTON_5,
        };
        if (allow_icon && key->data < std::size(button_icons))
        {
          ret.append(button_icons[key->data]);
          changed = true;
          return;
        }
        else if (key->data < s_pointer_button_names.size())
        {
          ret.append_format(TRANSLATE_FS("InputManager", "Pointer-{0}/{1}"), key->source_index,
                            Host::TranslateToStringView("InputManager", s_pointer_button_names[key->data]));
          changed = true;
          return;
        }
      }
      else if (key->source_subtype == InputSubclass::PointerAxis)
      {
        if (key->data < s_pointer_axis_names.size())
        {
          ret.append_format(TRANSLATE_FS("InputManager", "Pointer-{0}/{1}"), key->source_index,
                            Host::TranslateToStringView("InputManager", s_pointer_axis_names[key->data]));
          changed = true;
          return;
        }
      }
    }
  }
  else if (source.starts_with("Sensor"))
  {
  }
  else
  {
    // Threading: Hold the lock for as short time as possible.
    const auto lock = GetSourcesReadLock();

    for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
    {
      if (s_state.input_sources[i])
      {
        std::optional<InputBindingKey> key = s_state.input_sources[i]->ParseKeyString(source, sub_binding);
        if (key.has_value())
        {
          const SmallString display_str =
            s_state.input_sources[i]->ConvertKeyToDisplayString(key.value(), allow_icon, mapper);
          if (!display_str.empty())
          {
            ret.append(display_str);
            changed = true;
            return;
          }

          break;
        }
      }
    }
  }

  ret.append(binding);
}

void InputManager::AddBindings(const std::vector<std::string>& bindings, bool activate_when_captured,
                               const InputEventHandler& handler)
{
  // Threading: Only called by internal functions.
  for (const std::string& binding : bindings)
    AddBinding(binding, activate_when_captured, handler);
}

void InputManager::AddBinding(std::string_view binding, bool activate_when_captured, const InputEventHandler& handler)
{
  // Threading: Only called by internal functions.
  std::shared_ptr<InputBinding> ibinding;
  const std::vector<std::string_view> chord_bindings(SplitChord(binding));

  for (const std::string_view& chord_binding : chord_bindings)
  {
    std::optional<InputBindingKey> key = ParseInputBindingKey(chord_binding);
    if (!key.has_value())
    {
      ERROR_LOG("Invalid binding: '{}'", binding);
      ibinding.reset();
      break;
    }

    if (!ibinding)
    {
      ibinding = std::make_shared<InputBinding>();
      ibinding->handler = handler;
      ibinding->activate_when_captured = activate_when_captured;
    }

    if (ibinding->num_keys == MAX_KEYS_PER_BINDING)
    {
      ERROR_LOG("Too many chord parts, max is {} ({})", static_cast<unsigned>(MAX_KEYS_PER_BINDING), binding.size());
      ibinding.reset();
      break;
    }

    ibinding->keys[ibinding->num_keys] = key.value();
    ibinding->full_mask |= (static_cast<u8>(1) << ibinding->num_keys);
    ibinding->num_keys++;
  }

  if (!ibinding)
    return;

  // plop it in the input map for all the keys
  for (u32 i = 0; i < ibinding->num_keys; i++)
    s_state.binding_map.emplace(ibinding->keys[i].MaskDirection(), ibinding);
}

// ------------------------------------------------------------------------
// Key Decoders
// ------------------------------------------------------------------------

InputBindingKey InputManager::MakeHostKeyboardKey(u32 key_code)
{
  // Threading: No shared state access.
  InputBindingKey key = {};
  key.source_type = InputSourceType::Keyboard;
  key.data = key_code;
  return key;
}

InputBindingKey InputManager::MakePointerButtonKey(u32 index, u32 button_index)
{
  // Threading: No shared state access.
  InputBindingKey key = {};
  key.source_index = index;
  key.source_type = InputSourceType::Pointer;
  key.source_subtype = InputSubclass::PointerButton;
  key.data = button_index;
  return key;
}

InputBindingKey InputManager::MakePointerAxisKey(u32 index, InputPointerAxis axis)
{
  // Threading: No shared state access.
  InputBindingKey key = {};
  key.data = static_cast<u32>(axis);
  key.source_index = index;
  key.source_type = InputSourceType::Pointer;
  key.source_subtype = InputSubclass::PointerAxis;
  return key;
}

std::optional<u32> InputManager::ConvertHostKeyboardStringToCode(std::string_view str)
{
  // Threading: No shared state access.

  // Check legacy names first
  const auto legacy_iter = std::lower_bound(s_legacy_key_names.begin(), s_legacy_key_names.end(), str,
                                            [](const auto& it, const auto& value) { return (it.first < value); });
  if (legacy_iter != s_legacy_key_names.end() && legacy_iter->first == str)
  {
    DEV_LOG("Mapping legacy key name: '{}' -> '{}'", legacy_iter->first, legacy_iter->second);
    str = legacy_iter->second;
  }

  for (const KeyCodeData& name : s_key_code_data)
  {
    if (str == name.name)
      return name.usb_code;
  }

  return std::nullopt;
}

const char* InputManager::ConvertHostKeyboardCodeToString(u32 code)
{
  // Threading: No shared state access.
  const KeyCodeData* key_data = FindKeyCodeData(code);
  return key_data ? key_data->name : nullptr;
}

const InputManager::KeyCodeData* InputManager::FindKeyCodeData(u32 usb_code)
{
  // Threading: No shared state access.
  const auto iter = std::lower_bound(s_key_code_data.begin(), s_key_code_data.end(), usb_code,
                                     [](const auto& it, const auto& value) { return (it.usb_code < value); });
  return (iter != s_key_code_data.end() && iter->usb_code == usb_code) ? &(*iter) : nullptr;
}

const char* InputManager::ConvertHostKeyboardCodeToIcon(u32 code)
{
  // Threading: No shared state access.
  const KeyCodeData* key_data = FindKeyCodeData(code);
  return key_data ? key_data->icon_name : nullptr;
}

std::optional<u32> InputManager::ConvertHostNativeKeyCodeToKeyCode(u32 native_code)
{
  // Threading: No shared state access.
  for (const KeyCodeData& name : s_key_code_data)
  {
    if (native_code == name.native_code)
      return name.usb_code;
  }

  return std::nullopt;
}

// ------------------------------------------------------------------------
// Bind Encoders
// ------------------------------------------------------------------------

static std::array<const char*, static_cast<size_t>(InputSourceType::Count)> s_input_class_names = {{
  "Keyboard",
  "Pointer",
#ifdef _WIN32
  "DInput",
  "XInput",
  "RawInput",
#endif
  "SDL",
}};

const char* InputManager::InputSourceToString(InputSourceType clazz)
{
  // Threading: No shared state access.
  return s_input_class_names[static_cast<size_t>(clazz)];
}

bool InputManager::GetInputSourceDefaultEnabled(InputSourceType type)
{
  // Threading: No shared state access.
  switch (type)
  {
    case InputSourceType::Keyboard:
    case InputSourceType::Pointer:
      return true;

#ifdef _WIN32
    case InputSourceType::DInput:
      return false;

    case InputSourceType::XInput:
      return false;

    case InputSourceType::RawInput:
      return false;
#endif

    case InputSourceType::SDL:
      return true;

    default:
      return false;
  }
}

std::optional<InputBindingKey> InputManager::ParseHostKeyboardKey(std::string_view source, std::string_view sub_binding)
{
  // Threading: No shared state access.
  if (source != "Keyboard")
    return std::nullopt;

  const std::optional<s32> code = ConvertHostKeyboardStringToCode(sub_binding);
  if (!code.has_value())
    return std::nullopt;

  InputBindingKey key = {};
  key.source_type = InputSourceType::Keyboard;
  key.data = static_cast<u32>(code.value());
  return key;
}

std::optional<InputBindingKey> InputManager::ParsePointerKey(std::string_view source, std::string_view sub_binding)
{
  // Threading: No shared state access.
  const std::optional<s32> pointer_index = StringUtil::FromCharsExact<s32>(source.substr(8));
  if (!pointer_index.has_value() || pointer_index.value() < 0)
    return std::nullopt;

  InputBindingKey key = {};
  key.source_type = InputSourceType::Pointer;
  key.source_index = static_cast<u32>(pointer_index.value());

  if (sub_binding.starts_with("Button"))
  {
    const std::optional<s32> button_number = StringUtil::FromCharsExact<s32>(sub_binding.substr(6));
    if (!button_number.has_value() || button_number.value() < 0)
      return std::nullopt;

    key.source_subtype = InputSubclass::PointerButton;
    key.data = static_cast<u32>(button_number.value());
    return key;
  }

  for (u32 i = 0; i < s_pointer_axis_names.size(); i++)
  {
    if (sub_binding.starts_with(s_pointer_axis_names[i]))
    {
      key.source_subtype = InputSubclass::PointerAxis;
      key.data = i;

      const std::string_view dir_part(sub_binding.substr(std::strlen(s_pointer_axis_names[i])));
      if (dir_part == "+")
        key.modifier = InputModifier::None;
      else if (dir_part == "-")
        key.modifier = InputModifier::Negate;
      else
        return std::nullopt;

      return key;
    }
  }

  for (u32 i = 0; i < s_pointer_button_names.size(); i++)
  {
    if (sub_binding == s_pointer_button_names[i])
    {
      key.source_subtype = InputSubclass::PointerButton;
      key.data = i;
      return key;
    }
  }

  return std::nullopt;
}

std::optional<u32> InputManager::GetIndexFromPointerBinding(std::string_view source)
{
  // Threading: No shared state access.
  if (!source.starts_with("Pointer-"))
    return std::nullopt;

  const std::optional<s32> pointer_index = StringUtil::FromCharsExact<s32>(source.substr(8));
  if (!pointer_index.has_value() || pointer_index.value() < 0)
    return std::nullopt;

  return static_cast<u32>(pointer_index.value());
}

TinyString InputManager::GetPointerDeviceName(u32 pointer_index)
{
  // Threading: No shared state access.
  return TinyString::from_format("Pointer-{}", pointer_index);
}

// ------------------------------------------------------------------------
// Binding Enumeration
// ------------------------------------------------------------------------

float InputManager::ApplySingleBindingScale(float scale, float deadzone, float value)
{
  // Threading: No shared state access.
  const float svalue = std::clamp(value * scale, 0.0f, 1.0f);
  return (deadzone > 0.0f && svalue < deadzone) ? 0.0f : svalue;
}

void InputManager::AddHotkeyBindings(const SettingsInterface& si)
{
  // Threading: Only called by internal functions.
  for (const HotkeyInfo& hotkey : Core::GetHotkeyList())
  {
    const std::vector<std::string> bindings(si.GetStringList(Settings::HOTKEYS_SECTION_NAME, hotkey.name));
    if (bindings.empty())
      continue;

    AddBindings(bindings, hotkey.activate_when_captured, InputButtonEventHandler{hotkey.handler});
  }
}

void InputManager::AddPadBindings(const SettingsInterface& si, const std::string& section, u32 pad_index,
                                  const ControllerInfo& cinfo)
{
  // Threading: Only called by internal functions.
  for (const ControllerBindingInfo& bi : cinfo.bindings)
  {
    const std::vector<std::string> bindings(si.GetStringList(section.c_str(), bi.name));

    switch (bi.type)
    {
      case InputBindingType::Button:
      case InputBindingType::HalfAxis:
      case InputBindingType::Axis:
      {
        if (!bindings.empty())
        {
          const float sensitivity =
            si.GetFloatValue(section.c_str(), TinyString::from_format("{}Scale", bi.name), 1.0f);
          const float deadzone =
            si.GetFloatValue(section.c_str(), TinyString::from_format("{}Deadzone", bi.name), 0.0f);
          AddBindings(
            bindings, false,
            InputAxisEventHandler{[pad_index, bind_index = bi.bind_index, sensitivity, deadzone](float value) {
              if (!System::IsValid())
                return;

              Controller* c = System::GetController(pad_index);
              if (c)
                c->SetBindState(bind_index, ApplySingleBindingScale(sensitivity, deadzone, value));
            }});
        }
      }
      break;

      case InputBindingType::RelativePointer:
      {
        auto cb = [pad_index, base = bi.bind_index](InputBindingKey key, float value) {
          if (!System::IsValid())
            return;

          Controller* c = System::GetController(pad_index);
          if (c)
            c->SetBindState(base + key.data, value);
        };

        // bind pointer 0 by default
        if (bindings.empty())
        {
          s_state.pointer_move_callbacks.emplace_back(0, std::move(cb));
        }
        else
        {
          for (const std::string& binding : bindings)
          {
            const std::optional<u32> key(GetIndexFromPointerBinding(binding));
            if (!key.has_value())
              continue;

            s_state.pointer_move_callbacks.emplace_back(key.value(), cb);
          }
        }
      }
      break;

      case InputBindingType::Motor:
      {
        if (bindings.empty())
          continue;

        for (const std::string& binding : bindings)
        {
          PadVibrationBinding vib_binding;
          if (ParseBindingAndGetSource(binding, &vib_binding.binding, &vib_binding.source))
          {
            vib_binding.pad_and_bind_index = PadVibrationBinding::PackPadAndBindIndex(pad_index, bi.bind_index);
            vib_binding.last_update_time = 0;

            // If we're reloading bindings due to e.g. device connection, sync the vibration state.
            // When the controller type changes, the bindings are reloaded before the old controller is replaced, so
            // the bind index would read an unrelated input of the old type and could start vibrating. The new
            // controller's motors start off, so leave it at zero.
            if (Controller* controller = System::GetController(pad_index);
                controller && controller->GetType() == cinfo.type)
            {
              vib_binding.last_intensity = controller->GetBindState(bi.bind_index);
            }
            else
            {
              vib_binding.last_intensity = 0.0f;
            }

            s_state.pad_vibration_array.push_back(vib_binding);
          }
        }
      }
      break;

      case InputBindingType::LED:
      {
        if (bindings.empty())
          continue;

        for (const std::string& binding : bindings)
        {
          PadLEDBinding led_binding;
          if (ParseBindingAndGetSource(binding, &led_binding.binding, &led_binding.source))
          {
            led_binding.pad_index = pad_index;

            // If we're reloading bindings due to e.g. device connection, sync the LED state.
            // When the controller type changes, the bindings are reloaded before the old controller is replaced, so
            // the bind index would read an unrelated input of the old type. The new controller starts in digital mode,
            // and sets the LED if it switches to analog mode on reset.
            if (Controller* controller = System::GetController(pad_index);
                controller && controller->GetType() == cinfo.type)
            {
              led_binding.last_intensity = controller->GetBindState(bi.bind_index);
            }
            else
            {
              led_binding.last_intensity = 0.0f;
            }

            // Need to pass it through unconditionally, otherwise if the LED was on it'll stay on.
            led_binding.source->UpdateLEDState(led_binding.binding, led_binding.last_intensity);

            s_state.pad_led_array.push_back(led_binding);
          }
        }
      }
      break;

      case InputBindingType::Pointer:
        // handled in device
        s_state.has_pointer_device_bindings = true;
        break;

      case InputBindingType::Device:
        // handled in device
        break;

      default:
        ERROR_LOG("Unhandled binding info type {}", static_cast<u32>(bi.type));
        break;
    }
  }
}

void InputManager::SynchronizePadEffectBindings(InputBindingKey key)
{
  // Threading: Called when a device is added on the core thread.
  for (PadVibrationBinding& vib_binding : s_state.pad_vibration_array)
  {
    // only matching devices
    if (vib_binding.binding.source_type != key.source_type || vib_binding.binding.source_index != key.source_index)
      continue;

    // need to find the max intensity for this binding, might be more than one if combined motors
    float max_intensity = 0.0f;
    for (PadVibrationBinding& other_vib_binding : s_state.pad_vibration_array)
    {
      if (vib_binding.binding == other_vib_binding.binding)
        max_intensity = std::max(max_intensity, other_vib_binding.last_intensity);
    }

    if (max_intensity > 0.0f)
      vib_binding.source->UpdateMotorState(vib_binding.binding, max_intensity);
  }

  for (PadLEDBinding& led_binding : s_state.pad_led_array)
  {
    // only matching devices
    if (led_binding.binding.source_type != key.source_type || led_binding.binding.source_index != key.source_index)
      continue;

    // Need to pass it through unconditionally, otherwise if the LED was on it'll stay on.
    led_binding.source->UpdateLEDState(led_binding.binding, led_binding.last_intensity);
  }
}

// ------------------------------------------------------------------------
// Event Handling
// ------------------------------------------------------------------------

bool InputManager::HasAnyBindingsForKey(InputBindingKey key)
{
  // Threading: Only called on the core thread.
  DebugAssert(Host::IsOnCoreThread());

  return (s_state.binding_map.find(key.MaskDirection()) != s_state.binding_map.end());
}

bool InputManager::HasAnyBindingsForSource(InputBindingKey key)
{
  // Threading: Only called on the core thread.
  DebugAssert(Host::IsOnCoreThread());

  for (const auto& it : s_state.binding_map)
  {
    const InputBindingKey& okey = it.first;
    if (okey.source_type == key.source_type && okey.source_index == key.source_index)
      return true;
  }

  return false;
}

bool InputManager::IsAxisHandler(const InputEventHandler& handler)
{
  // Threading: No shared state access.
  return std::holds_alternative<InputAxisEventHandler>(handler);
}

bool InputManager::ShouldMaskBackgroundInput(InputBindingKey key)
{
  // Threading: No shared state access.
  // Keyboard events won't get sent to us if we're in the background.
  // We want to still update our mouse pointer state.
  // Everything else should be ignored.
  return (key.source_type > InputSourceType::Pointer && s_state.ignore_input_events);
}

void InputManager::InvokeEvents(InputBindingKey key, float value, GenericInputBinding generic_key)
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  if (DoBindingCaptureEvent(key, value, generic_key))
    return;

  // Pointer events pass through, so the UI can still be clicked.
  if (s_state.macro_recording_callback && key.source_type != InputSourceType::Pointer)
  {
    AddMacroRecordingEvent(key, value, Timer::GetCurrentValue());
    return;
  }

  // Background input test
  if (ShouldMaskBackgroundInput(key))
    return;

  // If imgui ate the event, don't fire our handlers.
  const bool skip_button_handlers = PreprocessEvent(key, value, generic_key);

  ProcessEvent(key, value, skip_button_handlers);
}

bool InputManager::ProcessEvent(InputBindingKey key, float value, bool skip_button_handlers)
{
  // Threading: Only called by InvokeEvents() on the core thread.
  // find all the bindings associated with this key
  const InputBindingKey masked_key = key.MaskDirection();
  const auto range = s_state.binding_map.equal_range(masked_key);
  if (range.first == s_state.binding_map.end())
    return false;

  // Now we can actually fire/activate bindings.
  u32 min_num_keys = 0;
  for (auto it = range.first; it != range.second; ++it)
  {
    InputBinding* binding = it->second.get();

    // find the key which matches us
    for (u32 i = 0; i < binding->num_keys; i++)
    {
      if (binding->keys[i].MaskDirection() != masked_key)
        continue;

      const u8 bit = static_cast<u8>(1) << i;
      const bool negative = binding->keys[i].modifier == InputModifier::Negate;
      const bool new_state = (negative ? (value < 0.0f) : (value > 0.0f));

      float value_to_pass = 0.0f;
      switch (binding->keys[i].modifier)
      {
        case InputModifier::None:
          if (value > 0.0f)
            value_to_pass = value;
          break;
        case InputModifier::Negate:
          if (value < 0.0f)
            value_to_pass = -value;
          break;
        case InputModifier::FullAxis:
          value_to_pass = value * 0.5f + 0.5f;
          break;
      }

      // handle inverting, needed for some wheels.
      value_to_pass = binding->keys[i].invert ? (1.0f - value_to_pass) : value_to_pass;

      // axes are fired regardless of a state change, unless they're zero
      // (but going from not-zero to zero will still fire, because of the full state)
      // for buttons, we can use the state of the last chord key, because it'll be 1 on press,
      // and 0 on release (when the full state changes).
      if (IsAxisHandler(binding->handler))
      {
        if (value_to_pass >= 0.0f && (!skip_button_handlers || value_to_pass == 0.0f))
          std::get<InputAxisEventHandler>(binding->handler)(value_to_pass);
      }
      else if (binding->num_keys >= min_num_keys)
      {
        const bool skip_button_handler = skip_button_handlers && !binding->activate_when_captured;

        // update state based on whether the whole chord was activated
        const u8 new_mask =
          ((new_state && !skip_button_handler) ? (binding->current_mask | bit) : (binding->current_mask & ~bit));
        const bool prev_full_state = (binding->current_mask == binding->full_mask);
        const bool new_full_state = (new_mask == binding->full_mask);
        binding->current_mask = new_mask;

        // Workaround for multi-key bindings that share the same keys.
        if (binding->num_keys > 1 && new_full_state && prev_full_state != new_full_state && range.first != range.second)
        {
          // Because the binding map isn't ordered, we could iterate in the order of Shift+F1 and then
          // F1, which would mean that F1 wouldn't get cancelled and still activate. So, to handle this
          // case, we skip activating any future bindings with a fewer number of keys.
          min_num_keys = std::max<u32>(min_num_keys, binding->num_keys);

          // Basically, if we bind say, F1 and Shift+F1, and press shift and then F1, we'll fire bindings
          // for both F1 and Shift+F1, when we really only want to fire the binding for Shift+F1. So,
          // when we activate a multi-key chord (key press), we go through the binding map for all the
          // other keys in the chord, and cancel them if they have a shorter chord. If they're longer,
          // they could still activate and take precedence over us, so we leave them alone.
          for (u32 j = 0; j < binding->num_keys; j++)
          {
            const auto range2 = s_state.binding_map.equal_range(binding->keys[j].MaskDirection());
            for (auto it2 = range2.first; it2 != range2.second; ++it2)
            {
              InputBinding* other_binding = it2->second.get();
              if (other_binding == binding || IsAxisHandler(other_binding->handler) ||
                  other_binding->num_keys >= binding->num_keys)
              {
                continue;
              }

              // We only need to cancel the binding if it was fully active before. Which in the above
              // case of Shift+F1 / F1, it will be.
              if (other_binding->current_mask == other_binding->full_mask)
                std::get<InputButtonEventHandler>(other_binding->handler)(InputButtonEvent::Cancelled);

              // Zero out the current bits so that we don't release this binding, if the other part
              // of the chord releases first.
              other_binding->current_mask = 0;
            }
          }
        }

        if (prev_full_state != new_full_state && binding->num_keys >= min_num_keys)
        {
          const InputButtonEvent event =
            skip_button_handler ? InputButtonEvent::Cancelled :
                                  ((value_to_pass > 0.0f) ? InputButtonEvent::Pressed : InputButtonEvent::Released);
          std::get<InputButtonEventHandler>(binding->handler)(event);
        }
      }

      // bail out, since we shouldn't have the same key twice in the chord
      break;
    }
  }

  return true;
}

template<typename Predicate>
void InputManager::ClearBindState(Predicate&& matches)
{
  // Threading: Utility function only called on core thread.
  // Why are we doing it this way? Because any of the bindings could cause a reload and invalidate our iterators :(.
  // Axis handlers should be fine, so we'll do those as a first pass.
  for (const auto& [match_key, binding] : s_state.binding_map)
  {
    if (!matches(match_key) || !IsAxisHandler(binding->handler))
    {
      continue;
    }

    for (u32 i = 0; i < binding->num_keys; i++)
    {
      if (binding->keys[i].MaskDirection() != match_key)
        continue;

      std::get<InputAxisEventHandler>(binding->handler)(0.0f);
      break;
    }
  }

  // Now go through the button handlers, and pick them off.
  bool matched;
  do
  {
    matched = false;

    for (const auto& [match_key, binding] : s_state.binding_map)
    {
      if (!matches(match_key) || IsAxisHandler(binding->handler))
      {
        continue;
      }

      for (u32 i = 0; i < binding->num_keys; i++)
      {
        if (binding->keys[i].MaskDirection() != match_key)
          continue;

        // Skip if we weren't pressed.
        const u8 bit = static_cast<u8>(1) << i;
        if ((binding->current_mask & bit) == 0)
          continue;

        // Only fire handler if we're changing from active state.
        const u8 current_mask = binding->current_mask;
        binding->current_mask &= ~bit;

        if (current_mask == binding->full_mask)
        {
          std::get<InputButtonEventHandler>(binding->handler)(InputButtonEvent::Cancelled);
          matched = true;
          break;
        }
      }

      // Need to start again, might've reloaded.
      if (matched)
        break;
    }
  } while (matched);
}

void InputManager::ClearBindStateFromSource(InputBindingKey key)
{
  // Threading: Utility function only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  ClearBindState([key](const InputBindingKey& match_key) {
    return (key.source_type == match_key.source_type && key.source_index == match_key.source_index);
  });
}

void InputManager::SynchronizeBindingHandlerState()
{
  // Threading: Utility function only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  for (const auto& [key, binding] : s_state.binding_map)
  {
    // ignore hotkeys
    if (!IsAxisHandler(binding->handler))
      continue;

    if (key.source_type >= InputSourceType::Count || !s_state.input_sources[static_cast<u32>(key.source_type)])
      continue;

    const std::optional<float> value = s_state.input_sources[static_cast<u32>(key.source_type)]->GetCurrentValue(key);
    if (!value.has_value())
      continue;

    const InputBindingKey masked_key = key.MaskDirection();
    for (u32 i = 0; i < binding->num_keys; i++)
    {
      if (binding->keys[i].MaskDirection() != masked_key)
        continue;

      float value_to_pass = 0.0f;
      switch (binding->keys[i].modifier)
      {
        case InputModifier::None:
        {
          if (value > 0.0f)
            value_to_pass = value.value();
        }
        break;
        case InputModifier::Negate:
        {
          if (value < 0.0f)
            value_to_pass = -value.value();
        }
        break;
        case InputModifier::FullAxis:
        {
          value_to_pass = value.value() * 0.5f + 0.5f;
        }
        break;
      }

      // handle inverting, needed for some wheels.
      value_to_pass = binding->keys[i].invert ? (1.0f - value_to_pass) : value_to_pass;

      std::get<InputAxisEventHandler>(binding->handler)(value_to_pass);
    }
  }
}

bool InputManager::PreprocessEvent(InputBindingKey key, float value, GenericInputBinding generic_key)
{
  // Threading: Called in InvokeEvents() on core thread.
  // does imgui want the event?
  if (key.source_type == InputSourceType::Keyboard)
  {
    if (ImGuiManager::ProcessHostKeyEvent(key, value))
      return true;
  }
  else if (key.source_type == InputSourceType::Pointer && key.source_subtype == InputSubclass::PointerButton)
  {
    if (ImGuiManager::ProcessPointerButtonEvent(key, value))
      return true;
  }
  else if (key.source_type > InputSourceType::Pointer)
  {
    if (ImGuiManager::ProcessGenericInputEvent(generic_key, value) && value != 0.0f)
      return true;
  }

  return false;
}

void InputManager::GenerateRelativeMouseEvents()
{
  // Threading: Called in PollSources() on core thread.
  const bool system_running = System::IsRunning();

#ifdef _WIN32
  const u32 pointer_count = s_state.pointer_count.load(std::memory_order_relaxed);
#else
  constexpr u32 pointer_count = 1;
#endif

  for (u32 device = 0; device < pointer_count; device++)
  {
    for (u32 axis = 0; axis < static_cast<u32>(static_cast<u8>(InputPointerAxis::Count)); axis++)
    {
      PointerAxisState& state = s_state.pointer_state[device][axis];
      const float delta = static_cast<float>(std::exchange(state.delta, 0.0f));
      const float unclamped_value = delta * s_state.pointer_axis_scale[axis];
      const float value = std::clamp(unclamped_value, -1.0f, 1.0f);

      const InputBindingKey key(MakePointerAxisKey(device, static_cast<InputPointerAxis>(axis)));
      if (device == 0 && axis >= static_cast<u32>(InputPointerAxis::WheelX) && delta != 0.0f &&
          ImGuiManager::ProcessPointerAxisEvent(key, delta))
      {
        continue;
      }

      // only generate axis-bound events when it hasn't changed
      if (value != state.last_value)
      {
        state.last_value = value;
        if (system_running)
          InvokeEvents(key, value, GenericInputBinding::Unknown);
      }

      // and pointer events only when it hasn't moved
      if (delta != 0.0f && system_running)
      {
        for (std::pair<u32, PointerMoveCallback>& pmc : s_state.pointer_move_callbacks)
        {
          if (pmc.first == device)
            pmc.second(key, delta);
        }
      }
    }
  }
}

bool InputManager::UpdatePointerCount()
{
  // Threading: Called in ReloadSources() and ReloadDevices() on core thread.
#ifdef _WIN32
  InputSource* ris = s_state.input_sources[static_cast<size_t>(InputSourceType::RawInput)].get();
  if (!ris)
  {
    s_state.pointer_count.store(1, std::memory_order_relaxed);
    return false;
  }

  const u32 prev_pointer_count = s_state.pointer_count.load(std::memory_order_relaxed);
  u32 new_pointer_count = 0;
  for (const auto& [key, identifier, device_name] : ris->EnumerateDevices())
  {
    if (key.source_type == InputSourceType::Pointer)
      new_pointer_count++;
  }
  return (s_state.pointer_count.exchange(new_pointer_count, std::memory_order_relaxed) != prev_pointer_count);
#else
  return false;
#endif
}

u32 InputManager::GetPointerCount()
{
#ifdef _WIN32
  // Threading: Called by any thread.
  return s_state.pointer_count.load(std::memory_order_relaxed);
#else
  return 1;
#endif
}

std::pair<float, float> InputManager::GetPointerAbsolutePosition(u32 index)
{
  DebugAssert(index < s_state.host_pointer_positions.size());
  return std::make_pair(
    s_state.host_pointer_positions[index][static_cast<u8>(InputPointerAxis::X)].load(std::memory_order_relaxed),
    s_state.host_pointer_positions[index][static_cast<u8>(InputPointerAxis::Y)].load(std::memory_order_relaxed));
}

void InputManager::UpdatePointerAbsolutePosition(u32 index, float x, float y, bool raw_input)
{
  // Threading: Only called on core thread.
  if (index >= MAX_POINTER_DEVICES || (s_state.relative_mouse_mode_active && !raw_input)) [[unlikely]]
    return;

  DebugAssert(Host::IsOnCoreThread());

  const float dx = x - s_state.host_pointer_positions[index][static_cast<u8>(InputPointerAxis::X)].exchange(
                         x, std::memory_order_relaxed);
  const float dy = y - s_state.host_pointer_positions[index][static_cast<u8>(InputPointerAxis::Y)].exchange(
                         y, std::memory_order_relaxed);

  s_state.pointer_state[index][static_cast<u8>(InputPointerAxis::X)].delta += dx;
  s_state.pointer_state[index][static_cast<u8>(InputPointerAxis::Y)].delta += dy;
}

void InputManager::ResetPointerRelativeDelta(u32 index)
{
  // Threading: Only called on core thread.
  if (index >= MAX_POINTER_DEVICES || s_state.relative_mouse_mode_active) [[unlikely]]
    return;

  DebugAssert(Host::IsOnCoreThread());
  s_state.pointer_state[index][static_cast<u8>(InputPointerAxis::X)].delta = 0.0f;
  s_state.pointer_state[index][static_cast<u8>(InputPointerAxis::Y)].delta = 0.0f;
}

void InputManager::UpdatePointerPositionRelativeDelta(u32 index, InputPointerAxis axis, float d)
{
  // Threading: Only called by input sources on the core thread.

  DebugAssert(axis <= InputPointerAxis::Y);
  if (index >= MAX_POINTER_DEVICES || !s_state.relative_mouse_mode_active)
    return;

  s_state.pointer_state[index][static_cast<u8>(axis)].delta += d;

  // We need to clamp the position ourselves in relative mode.
  const WindowInfo& wi = VideoThread::GetRenderWindowInfo();
  const float max_dim = static_cast<float>((axis == InputPointerAxis::X) ? wi.surface_width : wi.surface_height);
  s_state.host_pointer_positions[index][static_cast<u8>(axis)].store(
    std::clamp(s_state.host_pointer_positions[index][static_cast<u8>(axis)].load(std::memory_order_relaxed) + d, 0.0f,
               max_dim),
    std::memory_order_relaxed);
}

void InputManager::UpdatePointerWheelRelativeDelta(u32 index, InputPointerAxis axis, float d)
{
  // Threading: Only called by input sources on the core thread.

  DebugAssert(axis >= InputPointerAxis::WheelX && axis <= InputPointerAxis::WheelY);
  if (index >= MAX_POINTER_DEVICES)
    return;

  s_state.host_pointer_positions[index][static_cast<u8>(axis)].fetch_add(d, std::memory_order_relaxed);
  s_state.pointer_state[index][static_cast<u8>(axis)].delta += d;
}

void InputManager::UpdateRelativeMouseMode()
{
  // Threading: Utility function only called on the core thread.
  // Check for relative mode bindings, and enable if there's anything using it.
  // Raw input needs to force relative mode/clipping, because it's now disconnected from the system pointer.
#ifdef _WIN32
  const bool using_raw_input = s_state.raw_input_enabled.load(std::memory_order_relaxed);
#else
  constexpr bool using_raw_input = false;
#endif
  bool has_relative_mode_bindings =
    !s_state.pointer_move_callbacks.empty() || (using_raw_input && s_state.has_pointer_device_bindings);
  if (!has_relative_mode_bindings)
  {
    for (const auto& it : s_state.binding_map)
    {
      const InputBindingKey& key = it.first;
      if (key.source_type == InputSourceType::Pointer && key.source_subtype == InputSubclass::PointerAxis &&
          key.data >= static_cast<u32>(InputPointerAxis::X) && key.data <= static_cast<u32>(InputPointerAxis::Y))
      {
        has_relative_mode_bindings = true;
        break;
      }
    }
  }

  const bool hide_mouse_cursor = has_relative_mode_bindings || ImGuiManager::HasSoftwareCursor(0);
  if (s_state.relative_mouse_mode == has_relative_mode_bindings && s_state.hide_host_mouse_cursor == hide_mouse_cursor)
    return;

  s_state.relative_mouse_mode = has_relative_mode_bindings;
  s_state.hide_host_mouse_cursor = hide_mouse_cursor;

  UpdateHostMouseMode();
}

void InputManager::UpdateHostMouseMode()
{
  // Threading: Utility function only called on the core thread.
  const bool can_change = System::IsRunning();
  const bool wanted_relative_mouse_mode = (s_state.relative_mouse_mode && can_change);
  const bool wanted_hide_host_mouse_cursor = (s_state.hide_host_mouse_cursor && can_change);
  if (wanted_relative_mouse_mode == s_state.relative_mouse_mode_active &&
      wanted_hide_host_mouse_cursor == s_state.hide_host_mouse_cursor_active)
  {
    return;
  }

  s_state.relative_mouse_mode_active = wanted_relative_mouse_mode;
  s_state.hide_host_mouse_cursor_active = wanted_hide_host_mouse_cursor;
  Host::SetMouseMode(wanted_relative_mouse_mode, wanted_hide_host_mouse_cursor);
}

bool InputManager::IsRelativeMouseModeActive()
{
  // Threading: Utility function only called on the core thread by input sources.
  return s_state.relative_mouse_mode_active;
}

bool InputManager::IsUsingRawInput()
{
  // Threading: Called by any thread, uses atomics for synchronization.
#if defined(_WIN32)
  return s_state.raw_input_enabled.load(std::memory_order_acquire);
#else
  return false;
#endif
}

void InputManager::OnApplicationBackgroundStateChanged(bool in_background)
{
  // Threading: Called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  s_state.application_in_background = in_background;
  UpdateInputIgnoreState();
}

bool InputManager::IsApplicationInBackground()
{
  return s_state.application_in_background;
}

void InputManager::UpdateInputIgnoreState()
{
  // Threading: Called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  const bool prev_ignore_input_events = s_state.ignore_input_events;
  s_state.ignore_input_events = s_state.application_in_background && g_settings.disable_background_input;
  if (s_state.ignore_input_events != prev_ignore_input_events)
  {
    if (s_state.ignore_input_events)
    {
      VERBOSE_COLOR_LOG(StrongOrange, "Application in background, ignoring input events");
      ClearBindState([](const InputBindingKey& key) { return (key.source_type > InputSourceType::Pointer); });
    }
    else
    {
      VERBOSE_COLOR_LOG(StrongGreen, "Application in foreground, processing input events");

      // Synchronize button state, it might have changed
      SynchronizeBindingHandlerState();
    }
  }
}

void InputManager::SetDefaultSourceConfig(SettingsInterface& si)
{
  // Threading: No shared state access.
  si.ClearSection(SOURCES_CONFIG_SECTION);
}

void InputManager::ClearPortBindings(SettingsInterface& si, u32 port)
{
  // Threading: No shared state access.
  const std::string section = Controller::GetSettingsSection(port);
  const TinyString type = si.GetTinyStringValue(
    section.c_str(), "Type", Controller::GetControllerInfo(Settings::GetDefaultControllerType(port)).name);

  const ControllerInfo* info = Controller::GetControllerInfo(type);
  if (!info)
    return;

  for (const ControllerBindingInfo& bi : info->bindings)
    si.DeleteValue(section.c_str(), bi.name);
}

void InputManager::CopyConfiguration(SettingsInterface* dest_si, const SettingsInterface& src_si,
                                     bool copy_pad_config /*= true*/, bool copy_source_config /*= true*/,
                                     bool copy_pad_bindings /*= true*/, bool copy_hotkey_bindings /*= true*/)
{
  // Threading: No shared state access.
  if (copy_pad_config)
    dest_si->CopyStringValue(src_si, Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode");

  if (copy_source_config)
  {
    for (u32 type = 0; type < static_cast<u32>(InputSourceType::Count); type++)
    {
      dest_si->CopyBoolValue(src_si, SOURCES_CONFIG_SECTION,
                             InputManager::InputSourceToString(static_cast<InputSourceType>(type)));
    }

    // I hate this, but there isn't a better location for it...
    if (dest_si->GetBoolValue(SOURCES_CONFIG_SECTION, "SDL", GetInputSourceDefaultEnabled(InputSourceType::SDL)))
      InputSource::CopySDLSourceSettings(dest_si, src_si);
  }

  const MultitapMode mtap_mode =
    Settings::ParseMultitapModeName((copy_pad_config ? &src_si : dest_si)
                                      ->GetStringViewValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode"))
      .value_or(g_settings.multitap_mode);
  const auto mtap_enabled = Controller::GetMultitapEnabledPorts(mtap_mode);
  for (u32 port = 0; port < NUM_CONTROLLER_AND_CARD_PORTS; port++)
  {
    if (Controller::PadIsMultitapSlot(port))
    {
      const auto [mt_port, mt_slot] = Controller::ConvertPadToPortAndSlot(port);
      if (!mtap_enabled[mt_port])
        continue;
    }

    const std::string section(Controller::GetSettingsSection(port));
    const TinyString type = src_si.GetTinyStringValue(
      section.c_str(), "Type", Controller::GetControllerInfo(Settings::GetDefaultControllerType(port)).name);
    if (copy_pad_config)
      dest_si->CopyStringValue(src_si, section.c_str(), "Type");

    const ControllerInfo* info = Controller::GetControllerInfo(type);
    if (!info)
      return;

    if (copy_pad_bindings)
    {
      for (const ControllerBindingInfo& bi : info->bindings)
      {
        dest_si->CopyStringListValue(src_si, section.c_str(), bi.name);
        dest_si->CopyFloatValue(src_si, section.c_str(), TinyString::from_format("{}Scale", bi.name));
        dest_si->CopyFloatValue(src_si, section.c_str(), TinyString::from_format("{}Deadzone", bi.name));
      }

      for (u32 i = 0; i < NUM_MACRO_BUTTONS_PER_CONTROLLER; i++)
      {
        dest_si->CopyStringListValue(src_si, section.c_str(), TinyString::from_format("Macro{}", i + 1));
        dest_si->CopyStringValue(src_si, section.c_str(), TinyString::from_format("Macro{}Binds", i + 1));
        dest_si->CopyFloatValue(src_si, section.c_str(), TinyString::from_format("Macro{}Deadzone", i + 1));
        dest_si->CopyFloatValue(src_si, section.c_str(), TinyString::from_format("Macro{}Pressure", i + 1));
        dest_si->CopyUIntValue(src_si, section.c_str(), TinyString::from_format("Macro{}Frequency", i + 1));
        dest_si->CopyBoolValue(src_si, section.c_str(), TinyString::from_format("Macro{}Toggle", i + 1));
        dest_si->CopyStringValue(src_si, section.c_str(), TinyString::from_format("Macro{}Sequence", i + 1));
        dest_si->CopyBoolValue(src_si, section.c_str(), TinyString::from_format("Macro{}Loop", i + 1));
      }
    }

    if (copy_pad_config)
    {
      for (const InputSettingInfo& csi : info->settings)
        csi.CopyValue(dest_si, src_si, section.c_str());
    }
  }

  if (copy_hotkey_bindings)
  {
    for (const HotkeyInfo& hk : Core::GetHotkeyList())
      dest_si->CopyStringListValue(src_si, Settings::HOTKEYS_SECTION_NAME, hk.name);
  }
}

static u32 TryMapGenericMapping(SettingsInterface& si, const std::string& section,
                                const GenericInputBindingMapping& mapping, GenericInputBinding generic_name,
                                const char* bind_name, bool clear_existing_mappings)
{
  // Threading: No shared state access.
  // find the mapping it corresponds to
  const std::string* found_mapping = nullptr;
  for (const std::pair<GenericInputBinding, std::string>& it : mapping)
  {
    if (it.first == generic_name)
    {
      found_mapping = &it.second;
      break;
    }
  }

  if (found_mapping)
  {
    INFO_LOG("Map {}/{} to '{}'", section, bind_name, *found_mapping);
    if (clear_existing_mappings)
      si.SetStringValue(section.c_str(), bind_name, found_mapping->c_str());
    else
      si.AddToStringList(section.c_str(), bind_name, found_mapping->c_str());

    return 1;
  }
  else
  {
    if (clear_existing_mappings)
      si.DeleteValue(section.c_str(), bind_name);

    return 0;
  }
}

bool InputManager::MapController(SettingsInterface& si, u32 controller, const GenericInputBindingMapping& mapping,
                                 bool clear_existing_mappings, Error* error)
{
  // Threading: No shared state access.
  const std::string section = Controller::GetSettingsSection(controller);
  const TinyString type = si.GetTinyStringValue(
    section.c_str(), "Type", Controller::GetControllerInfo(Settings::GetDefaultControllerType(controller)).name);
  const ControllerInfo* info = Controller::GetControllerInfo(type);
  if (!info)
  {
    Error::SetStringFmt(error, "Invalid controller type {}", type);
    return false;
  }

  u32 num_mappings = 0;
  for (const ControllerBindingInfo& bi : info->bindings)
  {
    if (bi.generic_mapping == GenericInputBinding::Unknown)
      continue;

    u32 mappings_added =
      TryMapGenericMapping(si, section, mapping, bi.generic_mapping, bi.name, clear_existing_mappings);

    // try to map to small motor if we tried big motor
    if (mappings_added == 0 && bi.generic_mapping == GenericInputBinding::LargeMotor)
    {
      mappings_added +=
        TryMapGenericMapping(si, section, mapping, GenericInputBinding::SmallMotor, bi.name, clear_existing_mappings);
    }

    num_mappings += mappings_added;
  }

  if (num_mappings == 0)
  {
    Error::SetStringFmt(
      error,
      TRANSLATE_FS(
        "InputManager",
        "No mappings were added. {} may not support automatic binding, or no matches were found for your controller."),
      info->GetDisplayName());
    return false;
  }

  return true;
}

std::string InputManager::GetPhysicalDeviceForController(SettingsInterface& si, u32 controller)
{
  // Threading: No shared state access.
  std::string ret;

  const std::string section = Controller::GetSettingsSection(controller);
  const TinyString type = si.GetTinyStringValue(
    section.c_str(), "Type", Controller::GetControllerInfo(Settings::GetDefaultControllerType(controller)).name);
  const ControllerInfo* info = Controller::GetControllerInfo(type);
  if (info)
  {
    for (const ControllerBindingInfo& bi : info->bindings)
    {
      for (const std::string& binding : si.GetStringList(section.c_str(), bi.name))
      {
        std::string_view source, sub_binding;
        if (!SplitBinding(binding, &source, &sub_binding))
          continue;

        if (ret.empty())
        {
          ret = source;
          continue;
        }

        if (ret != source)
          return TRANSLATE_STR("InputManager", "Multiple Devices");
      }
    }
  }

  if (ret.empty())
    ret = TRANSLATE_STR("InputManager", "None");

  return ret;
}

std::vector<std::string> InputManager::GetInputProfileNames()
{
  // Threading: No shared state access.
  FileSystem::FindResultsArray results;
  FileSystem::FindFiles(EmuFolders::InputProfiles.c_str(), "*.ini",
                        FILESYSTEM_FIND_FILES | FILESYSTEM_FIND_HIDDEN_FILES | FILESYSTEM_FIND_RELATIVE_PATHS |
                          FILESYSTEM_FIND_SORT_BY_NAME,
                        &results);

  std::vector<std::string> ret;
  ret.reserve(results.size());
  for (FILESYSTEM_FIND_DATA& fd : results)
    ret.emplace_back(Path::GetFileTitle(fd.FileName));

  return ret;
}

InputManager::GamepadButtonType InputManager::GetLastGamepadButtonType()
{
  // Threading: Called by video thread, uses atomics for synchronization.
  return s_state.last_gamepad_button_type.load(std::memory_order_acquire);
}

void InputManager::OnInputDeviceConnected(InputBindingKey key, std::string_view identifier,
                                          std::string_view device_name,
                                          std::optional<GamepadButtonType> gamepad_button_type)
{
  // Threading: Only called by core thread when polling sources.
  INFO_LOG("Device '{}' connected: '{}'", identifier, device_name);
  SynchronizePadEffectBindings(key);
  Host::OnInputDeviceConnected(key, identifier, device_name);

  const bool has_fsui = (System::IsValid() || VideoThread::IsFullscreenUIRequested());
  if (s_state.paused_by_controller_disconnection == key && System::IsPaused())
  {
    System::PauseSystem(false);

    Host::AddIconOSDMessage(OSDMessageType::Info, "PauseOnDisconnection", ICON_FA_PLAY,
                            TRANSLATE_STR("InputManager", "System resumed by controller."),
                            fmt::format(TRANSLATE_FS("InputManager", "{} was reconnected."), identifier));
  }
  else if (has_fsui && Core::GetProcessUptime() >= DEVICE_CONNECTED_NOTIFICATION_DELAY)
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, fmt::format("ControllerConnected{}", identifier), ICON_FA_GAMEPAD,
                            fmt::format(TRANSLATE_FS("InputManager", "Controller {} connected."), identifier));
  }

  if (gamepad_button_type.has_value() &&
      s_state.last_gamepad_button_type.load(std::memory_order_relaxed) != gamepad_button_type.value())
  {
    s_state.last_gamepad_button_type.store(gamepad_button_type.value(), std::memory_order_release);

    const char* gamepad_type_str;
    switch (gamepad_button_type.value())
    {
      case GamepadButtonType::Xbox:
        gamepad_type_str = "Xbox";
        break;
      case GamepadButtonType::PlayStation:
        gamepad_type_str = "PlayStation";
        break;
      case GamepadButtonType::Unknown:
      default:
        gamepad_type_str = "Unknown";
        break;
    }
    INFO_LOG("Gamepad button type set to {}", gamepad_type_str);

    // Skip updating gamepad type if FSUI isn't running, it'll read it again when starting.
    if (has_fsui)
      VideoThread::RunOnThread(&FullscreenUI::UpdateWidgetsSettings);
  }
}

void InputManager::OnInputDeviceDisconnected(InputBindingKey key, std::string_view identifier)
{
  // Threading: Only called by core thread when polling sources.
  INFO_LOG("Device '{}' disconnected", identifier);
  ClearBindStateFromSource(key);
  Host::OnInputDeviceDisconnected(key, identifier);

  if (g_settings.pause_on_controller_disconnection &&
      s_state.paused_by_controller_disconnection == INVALID_BINDING_KEY &&
      System::GetState() == System::State::Running && HasAnyBindingsForSource(key))
  {
    System::PauseSystem(true);
    s_state.paused_by_controller_disconnection = key;

    // has to be done after pause, otherwise pause message takes precedence
    Host::AddIconOSDMessage(OSDMessageType::Warning, "PauseOnDisconnection", ICON_FA_PAUSE,
                            TRANSLATE_STR("InputManager", "System paused by controller."),
                            fmt::format(TRANSLATE_FS("QtHost", "{} was disconnected."), identifier));
  }
  else if (System::IsValid() || VideoThread::IsFullscreenUIRequested())
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, fmt::format("ControllerConnected{}", identifier), ICON_FA_GAMEPAD,
                            fmt::format(TRANSLATE_FS("QtHost", "Controller {} disconnected."), identifier));
  }
}

std::unique_ptr<ForceFeedbackDevice> InputManager::CreateForceFeedbackDevice(const std::string_view device,
                                                                             Error* error)
{
  DebugAssert(Host::IsOnCoreThread());

  // Threading: No synchronization needed, only called on core thread.
  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i] && s_state.input_sources[i]->ContainsDevice(device))
      return s_state.input_sources[i]->CreateForceFeedbackDevice(device, error);
  }

  Error::SetStringFmt(error, "No input source matched device '{}'", device);
  return {};
}

// ------------------------------------------------------------------------
// Vibration
// ------------------------------------------------------------------------

void InputManager::SetPadVibrationIntensity(u32 pad_index, u32 bind_index, float intensity)
{
  // Threading: Only called by core thread in virtual machine.
  DebugAssert(Host::IsOnCoreThread());

  const u64 pad_and_bind_index = PadVibrationBinding::PackPadAndBindIndex(pad_index, bind_index);
  for (PadVibrationBinding& vib : s_state.pad_vibration_array)
  {
    if (vib.pad_and_bind_index == pad_and_bind_index && vib.last_intensity != intensity)
    {
      vib.last_intensity = intensity;
      vib.last_update_time = 0; // force update at end of frame
    }
  }
}

void InputManager::InternalPauseVibration()
{
  // Threading: Internal function only called by core thread.
  for (PadVibrationBinding& binding : s_state.pad_vibration_array)
  {
    // we deliberately don't zero the intensity here, so it can resume later
    binding.last_update_time = 0;
    binding.source->UpdateMotorState(binding.binding, 0.0f);
  }
}

void InputManager::UpdateContinuedVibration()
{
  // Threading: Internal function only called by core thread.
  // update vibration intensities, so if the game does a long effect, it continues
  const u64 current_time = Timer::GetCurrentValue();
  for (PadVibrationBinding& binding : s_state.pad_vibration_array)
  {
    // skip if motor is off and wasn't just changed
    if (binding.last_update_time > 0)
    {
      if (binding.last_intensity == 0.0f ||
          Timer::ConvertValueToSeconds(current_time - binding.last_update_time) < VIBRATION_UPDATE_INTERVAL_SECONDS)
      {
        continue;
      }
    }

    // figure out the intensity, we need to search all bindings since it may be combined
    // merge into a single update where possible
    std::array<InputBindingKey, 2> motor_keys = {};
    std::array<float, 2> motor_intensities = {0.0f, 0.0f};
    u32 motor_intensities_mask = 0;
    for (PadVibrationBinding& other_binding : s_state.pad_vibration_array)
    {
      // only try to merge devices of the same source/index
      if (other_binding.source != binding.source || other_binding.binding.source_index != binding.binding.source_index)
        continue;

      // data should probably never be more than 1, but just in case
      if (other_binding.binding.data > 1 && binding.binding.data != other_binding.binding.data)
        continue;

      const u32 motor_index = std::min<u32>(other_binding.binding.data, 1u);
      other_binding.last_update_time = current_time;
      motor_keys[motor_index] = other_binding.binding;
      motor_intensities[motor_index] = std::max(motor_intensities[motor_index], other_binding.last_intensity);
      motor_intensities_mask |= (1u << motor_index);
    }

    // can we send it as a single update?
    DEV_COLOR_LOG(StrongOrange, "Sending vibration update to device {}: mask 0x{:02X}, intensities {{{}, {}}}",
                  static_cast<u32>(binding.binding.source_index), motor_intensities_mask, motor_intensities[0],
                  motor_intensities[1]);
    if (motor_intensities_mask == 0b11)
      binding.source->UpdateMotorState(motor_keys[0], motor_keys[1], motor_intensities[0], motor_intensities[1]);
    else if (motor_intensities_mask == 0b01)
      binding.source->UpdateMotorState(motor_keys[0], motor_intensities[0]);
    else // if (motor_intensities_mask == 0b10)
      binding.source->UpdateMotorState(motor_keys[1], motor_intensities[1]);
  }
}

// ------------------------------------------------------------------------
// LEDs
// ------------------------------------------------------------------------

void InputManager::SetPadLEDState(u32 pad_index, float intensity)
{
  // Threading: Only called by core thread in virtual machine.
  DebugAssert(Host::IsOnCoreThread());

  for (PadLEDBinding& pad : s_state.pad_led_array)
  {
    if (pad.pad_index != pad_index || pad.last_intensity == intensity)
      continue;

    pad.last_intensity = intensity;
    pad.source->UpdateLEDState(pad.binding, intensity);
  }
}

void InputManager::InternalClearEffects()
{
  // Threading: Internal function only called by core thread.
  for (PadLEDBinding& pad : s_state.pad_led_array)
  {
    if (pad.last_intensity == 0.0f)
      continue;

    pad.last_intensity = 0.0f;
    pad.source->UpdateLEDState(pad.binding, 0.0f);
  }
}

// ------------------------------------------------------------------------
// Macros
// ------------------------------------------------------------------------

void InputManager::LoadMacroButtonConfig(const SettingsInterface& si, const std::string& section, u32 pad,
                                         const ControllerInfo& cinfo)
{
  // Threading: Internal function only called by core thread.
  if (cinfo.bindings.empty())
    return;

  for (u32 i = 0; i < NUM_MACRO_BUTTONS_PER_CONTROLLER; i++)
  {
    // Macros from before sequences were added are converted, they repeat the binds/toggle while active.
    std::vector<MacroSequenceAction> actions;
    bool loop;
    std::string_view value;
    if (si.FindStringValue(section.c_str(), TinyString::from_format("Macro{}Sequence", i + 1u), &value))
    {
      actions = ParseMacroSequence(value, cinfo);
      loop = si.GetBoolValue(section.c_str(), TinyString::from_format("Macro{}Loop", i + 1u), false);
    }
    else if (si.FindStringValue(section.c_str(), TinyString::from_format("Macro{}Binds", i + 1u), &value))
    {
      actions = ConvertLegacyMacroToSequence(
        value, si.GetFloatValue(section.c_str(), TinyString::from_format("Macro{}Pressure", i + 1u), 1.0f),
        si.GetUIntValue(section.c_str(), TinyString::from_format("Macro{}Frequency", i + 1u), 0u), cinfo);
      loop = true;
    }
    else
    {
      continue;
    }

    if (actions.empty())
      continue;

    MacroButton& macro = s_state.macro_buttons.emplace_back();
    macro.pad_index = static_cast<u16>(pad);
    macro.macro_index = static_cast<u16>(i);
    macro.actions = std::move(actions);
    macro.action_index = 0;
    macro.wait_counter = 0;
    macro.trigger_state = false;
    macro.trigger_toggle = si.GetBoolValue(section.c_str(), TinyString::from_format("Macro{}Toggle", i + 1u), false);
    macro.loop = loop;

    const std::vector<std::string> trigger_bindings =
      si.GetStringList(section.c_str(), TinyString::from_format("Macro{}", i + 1u).c_str());
    if (!trigger_bindings.empty())
    {
      const float deadzone =
        si.GetFloatValue(section.c_str(), TinyString::from_format("Macro{}Deadzone", i + 1u).c_str(), 0.0f);
      for (const std::string& trigger_binding : trigger_bindings)
      {
        // We currently can't use chords with a deadzone.
        if (trigger_binding.find('&') != std::string::npos || deadzone == 0.0f)
        {
          if (deadzone != 0.0f)
            WARNING_LOG("Chord binding {} not supported with trigger deadzone {}.", trigger_binding, deadzone);

          AddBinding(
            trigger_binding, false,
            InputButtonEventHandler{[pad = macro.pad_index, index = macro.macro_index](InputButtonEvent event) {
              if (!System::IsValid())
                return;

              SetMacroButtonState(pad, index, (event == InputButtonEvent::Pressed));
            }});
        }
        else
        {
          AddBindings(trigger_bindings, false,
                      InputAxisEventHandler{[pad = macro.pad_index, index = macro.macro_index, deadzone](float value) {
                        if (!System::IsValid())
                          return;

                        const bool state = (value > deadzone);
                        SetMacroButtonState(pad, index, state);
                      }});
        }
      }
    }
  }
}

void InputManager::SetMacroButtonState(u32 pad, u32 index, bool state)
{
  const auto mb =
    std::find_if(s_state.macro_buttons.begin(), s_state.macro_buttons.end(),
                 [pad, index](const MacroButton& mb) { return (mb.pad_index == pad && mb.macro_index == index); });
  if (mb == s_state.macro_buttons.end())
    return;

  DebugAssert(!mb->actions.empty());

  // Toggling only makes sense for looping macros, the others play to the end on each press.
  const bool trigger_state =
    ((mb->trigger_toggle && mb->loop) ? (state ? !mb->trigger_state : mb->trigger_state) : state);
  if (mb->trigger_state == trigger_state)
    return;

  mb->trigger_state = trigger_state;
  if (trigger_state)
  {
    // Pressing again while playing restarts the sequence. Macros are updated once more before the next frame runs,
    // which shouldn't count towards the first wait.
    // Anything the previous run left held is released first, but not binds it hasn't reached yet. Repeats may have run
    // all of them.
    if (mb->wait_counter > 0)
      ReleaseMacroButton(*mb, mb->loop ? mb->actions.size() : mb->action_index);

    mb->action_index = 0;
    AdvanceMacroButton(*mb);
    if (mb->wait_counter > 0)
      mb->wait_counter++;
  }
  else if (mb->loop && mb->wait_counter == 0)
  {
    // Looping sequences finish the current repeat when released, unless they're just holding binds.
    ReleaseMacroButton(*mb);
  }
}

void InputManager::AdvanceMacroButton(MacroButton& mb)
{
  // Threading: Internal function only called on core thread.
  Controller* const controller = System::GetController(mb.pad_index);
  if (!controller)
    return;

  // Run actions up to the next wait, which leaves the sequence playing.
  bool pressed = false;
  for (;;)
  {
    if (mb.action_index == mb.actions.size())
    {
      // Sequences repeat while active, and looping sequences without a wait just hold their binds until released.
      if (!mb.loop || !mb.trigger_state)
      {
        // Inputs pressed at the end of the sequence are held for a frame, so that the game sees them.
        if (pressed && !mb.finishing)
        {
          mb.finishing = true;
          mb.wait_counter = 1;
        }
        else
        {
          ReleaseMacroButton(mb);
        }

        return;
      }
      else if (std::ranges::none_of(mb.actions, [](const MacroSequenceAction& action) {
                 return (action.bind_index == MacroSequenceAction::WAIT_BIND_INDEX);
               }))
      {
        mb.wait_counter = 0;
        return;
      }

      mb.action_index = 0;
    }

    const MacroSequenceAction& action = mb.actions[mb.action_index++];
    if (action.bind_index == MacroSequenceAction::WAIT_BIND_INDEX)
    {
      mb.wait_counter = action.frames;
      return;
    }

    controller->SetBindState(action.bind_index, action.value);
    pressed |= (action.value != 0.0f);
  }
}

void InputManager::ReleaseMacroButton(MacroButton& mb, size_t num_actions)
{
  // Threading: Internal function only called on core thread.
  mb.wait_counter = 0;
  mb.finishing = false;

  Controller* const controller = System::GetController(mb.pad_index);
  if (!controller)
    return;

  for (const MacroSequenceAction& action : std::span(mb.actions).first(std::min(num_actions, mb.actions.size())))
  {
    if (action.bind_index != MacroSequenceAction::WAIT_BIND_INDEX)
      controller->SetBindState(action.bind_index, 0.0f);
  }
}

void InputManager::UpdateMacroButtons()
{
  // Threading: Internal function only called by PollSources() on core thread.
  for (MacroButton& mb : s_state.macro_buttons)
  {
    if (mb.wait_counter == 0 || --mb.wait_counter > 0)
      continue;

    AdvanceMacroButton(mb);
  }
}

static const ControllerBindingInfo* FindMacroBind(const ControllerInfo& cinfo, std::string_view name)
{
  const auto it =
    std::ranges::find_if(cinfo.bindings, [&name](const ControllerBindingInfo& bi) { return (name == bi.name); });
  if (it == cinfo.bindings.end())
  {
    DEV_LOG("Invalid bind '{}' in macro for {}", name, cinfo.name);
    return nullptr;
  }

  return &(*it);
}

std::vector<InputManager::MacroSequenceAction> InputManager::ParseMacroSequence(std::string_view str,
                                                                                const ControllerInfo& cinfo)
{
  std::vector<MacroSequenceAction> ret;
  for (const std::string_view token : StringUtil::SplitString(str, ' ', true))
  {
    std::string_view endptr;
    if (const std::optional<u32> frames = StringUtil::FromChars<u32>(token, 10, &endptr); frames && endptr.empty())
    {
      if (frames.value() > 0)
        ret.emplace_back(MacroSequenceAction::WAIT_BIND_INDEX, frames.value(), 0.0f);
      continue;
    }

    std::string_view name = token;
    float value = 1.0f;
    if (const std::string_view::size_type pos = token.find(':'); pos != std::string_view::npos)
    {
      name = token.substr(0, pos);
      const std::optional<float> parsed_value = StringUtil::FromChars<float>(token.substr(pos + 1), &endptr);
      if (!parsed_value.has_value() || !endptr.empty())
      {
        DEV_LOG("Invalid value in macro token '{}'", token);
        continue;
      }

      value = std::clamp(parsed_value.value(), 0.0f, 1.0f);
    }

    if (const ControllerBindingInfo* bi = FindMacroBind(cinfo, name))
      ret.emplace_back(bi->bind_index, 0, value);
  }

  return ret;
}

std::string InputManager::FormatMacroSequence(std::span<const MacroSequenceAction> actions, const ControllerInfo& cinfo)
{
  std::string ret;
  for (const MacroSequenceAction& action : actions)
  {
    if (action.bind_index == MacroSequenceAction::WAIT_BIND_INDEX)
    {
      fmt::format_to(std::back_inserter(ret), "{}{}", ret.empty() ? "" : " ", action.frames);
      continue;
    }

    const auto it = std::ranges::find_if(
      cinfo.bindings, [&action](const ControllerBindingInfo& bi) { return (bi.bind_index == action.bind_index); });
    if (it == cinfo.bindings.end())
      continue;

    fmt::format_to(std::back_inserter(ret), "{}{}", ret.empty() ? "" : " ", it->name);
    if (action.value != 1.0f)
      fmt::format_to(std::back_inserter(ret), ":{}", std::round(action.value * 1000.0f) / 1000.0f);
  }

  return ret;
}

std::vector<InputManager::MacroSequenceAction> InputManager::ConvertLegacyMacroToSequence(std::string_view binds,
                                                                                          float pressure, u32 frequency,
                                                                                          const ControllerInfo& cinfo)
{
  // Press all binds, then if there's a toggle frequency, wait and release them for the same number of frames.
  std::vector<MacroSequenceAction> ret;
  const float value = std::clamp(pressure, 0.0f, 1.0f);
  for (const std::string_view name : StringUtil::SplitString(binds, '&', true))
  {
    if (const ControllerBindingInfo* bi = FindMacroBind(cinfo, name))
      ret.emplace_back(bi->bind_index, 0, value);
  }

  const size_t num_binds = ret.size();
  if (frequency == 0 || num_binds == 0)
    return ret;

  ret.reserve(num_binds * 2 + 2);
  ret.emplace_back(MacroSequenceAction::WAIT_BIND_INDEX, frequency, 0.0f);
  for (size_t i = 0; i < num_binds; i++)
    ret.emplace_back(ret[i].bind_index, 0, 0.0f);
  ret.emplace_back(MacroSequenceAction::WAIT_BIND_INDEX, frequency, 0.0f);
  return ret;
}

std::vector<InputManager::MacroSequenceAction>
InputManager::ConvertRecordedMacroActions(std::span<const MacroSequenceAction> recorded, bool release_held)
{
  // The frame counts are from the start of the recording, convert them to waits starting at the first input.
  std::vector<MacroSequenceAction> ret;
  if (recorded.empty())
    return ret;

  u32 current_frame = recorded.front().frames;
  size_t frame_start = 0;
  for (const MacroSequenceAction& action : recorded)
  {
    if (action.frames > current_frame)
    {
      ret.emplace_back(MacroSequenceAction::WAIT_BIND_INDEX, action.frames - current_frame, 0.0f);
      current_frame = action.frames;
      frame_start = ret.size();
    }

    // Changes to the same bind in a frame are merged, but a release still lets the game see the press.
    const auto it = std::find_if(ret.begin() + frame_start, ret.end(),
                                 [&action](const auto& other) { return (other.bind_index == action.bind_index); });
    if (it == ret.end())
    {
      ret.emplace_back(action.bind_index, 0, action.value);
    }
    else if (action.value == 0.0f && it->value != 0.0f)
    {
      ret.emplace_back(MacroSequenceAction::WAIT_BIND_INDEX, 1, 0.0f);
      ret.emplace_back(action.bind_index, 0, 0.0f);
      current_frame++;
      frame_start = ret.size() - 1;
    }
    else
    {
      it->value = action.value;
    }
  }

  // Release anything still held at the end.
  if (!release_held)
    return ret;

  llvm::SmallVector<u32, 16> held_binds;
  for (const MacroSequenceAction& action : ret)
  {
    if (action.bind_index == MacroSequenceAction::WAIT_BIND_INDEX)
      continue;

    const auto it = std::ranges::find(held_binds, action.bind_index);
    if (action.value != 0.0f && it == held_binds.end())
      held_binds.push_back(action.bind_index);
    else if (action.value == 0.0f && it != held_binds.end())
      held_binds.erase(it);
  }
  if (!held_binds.empty())
  {
    ret.emplace_back(MacroSequenceAction::WAIT_BIND_INDEX, 1, 0.0f);
    for (const u32 bind_index : held_binds)
      ret.emplace_back(bind_index, 0, 0.0f);
  }

  return ret;
}

// ------------------------------------------------------------------------
// Binding Capture
// ------------------------------------------------------------------------

void InputManager::StartBindingCapture(BindingCaptureCallback callback, bool continue_sequence /* = false */,
                                       bool capture_pointer /* = true */)
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  s_state.binding_capture_keys.clear();
  s_state.binding_capture_completed = false;
  if (continue_sequence)
  {
    // The resting values seen by the earlier captures are kept, and inputs still held from the previous capture can't
    // join this one until they're released.
    for (BindingCaptureInput& input : s_state.binding_capture_inputs)
    {
      input.extreme_value = input.initial_value;
      input.armed = (std::abs(input.initial_value - input.last_value) <= 0.25f);
    }
  }
  else
  {
    s_state.binding_capture_inputs.clear();
  }

  s_state.binding_capture_callback = std::move(callback);
  s_state.binding_capture_running = true;

  // Sensors are only captured when the user has enabled sensor mapping, so moving doesn't bind them by accident.
  s_state.binding_capture_sensors =
    Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "EnableSensorMapping", false);

  // Likewise for the mouse, whose events otherwise pass through, so the UI can still be clicked.
  s_state.binding_capture_pointer =
    capture_pointer && Core::GetBaseBoolSettingValue(Settings::UI_SECTION_NAME, "EnableMouseMapping", false);
  UpdateSensorPolling();
}

void InputManager::AddBindingCaptureKey(InputBindingKey key)
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  if (!s_state.binding_capture_running || s_state.binding_capture_completed)
    return;

  s_state.binding_capture_keys.push_back(key);
  InvokeBindingCaptureCallback(false);
}

void InputManager::CompleteBindingCapture()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  if (!s_state.binding_capture_running || s_state.binding_capture_completed)
    return;

  s_state.binding_capture_completed = true;
  InvokeBindingCaptureCallback(true);
}

void InputManager::StopBindingCapture()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  if (!s_state.binding_capture_running)
    return;

  s_state.binding_capture_running = false;
  s_state.binding_capture_callback = {};
  UpdateSensorPolling();
}

void InputManager::StartMacroRecording(const SettingsInterface& si, std::string_view section,
                                       const ControllerInfo& cinfo, MacroRecordingCallback callback)
{
  // The inputs are looked up here, on the caller's thread, so that the core thread doesn't touch the caller's settings.
  // Same settings as the pad bindings use.
  std::vector<MacroRecordingKey> keys;
  const TinyString section_str(section);
  for (const ControllerBindingInfo& bi : cinfo.bindings)
  {
    if (bi.type != InputBindingType::Button && bi.type != InputBindingType::Axis &&
        bi.type != InputBindingType::HalfAxis)
    {
      continue;
    }

    const float scale = si.GetFloatValue(section_str, TinyString::from_format("{}Scale", bi.name), 1.0f);
    const float deadzone = si.GetFloatValue(section_str, TinyString::from_format("{}Deadzone", bi.name), 0.0f);
    for (const std::string& binding : si.GetStringList(section_str, bi.name))
    {
      // Chords can't be recorded.
      if (binding.find('&') != std::string::npos)
        continue;

      if (const std::optional<InputBindingKey> key = ParseInputBindingKey(binding))
        keys.emplace_back(key.value(), bi.bind_index, scale, deadzone);
    }
  }

  // This is most likely happening off the core thread (UI or video threads), so just queue it.
  Host::RunOnCoreThread([keys = std::move(keys), callback = std::move(callback)]() mutable {
    s_state.macro_recording_keys = std::move(keys);

    // Waits are in frames of the running game, otherwise assume 60hz.
    s_state.macro_recording_last_values.clear();
    s_state.macro_recording_callback = std::move(callback);
    s_state.macro_recording_start_time = Timer::GetCurrentValue();
    s_state.macro_recording_frame_rate = System::IsValid() ? System::GetVideoFrameRate() : 60.0;
  });
}

void InputManager::AddMacroRecordingEvent(InputBindingKey key, float value, u64 timestamp)
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  if (!s_state.macro_recording_callback)
    return;

  // Same mapping as ProcessEvent().
  const InputBindingKey masked_key = key.MaskDirection();
  for (const MacroRecordingKey& rkey : s_state.macro_recording_keys)
  {
    if (rkey.key.MaskDirection() != masked_key)
      continue;

    float bind_value = 0.0f;
    switch (rkey.key.modifier)
    {
      case InputModifier::None:
        bind_value = std::max(value, 0.0f);
        break;
      case InputModifier::Negate:
        bind_value = std::max(-value, 0.0f);
        break;
      case InputModifier::FullAxis:
        bind_value = value * 0.5f + 0.5f;
        break;
    }

    bind_value = rkey.key.invert ? (1.0f - bind_value) : bind_value;
    bind_value = ApplySingleBindingScale(rkey.scale, rkey.deadzone, bind_value);

    // Only pass on changes, ignoring tiny analog movements.
    auto it = std::ranges::find_if(s_state.macro_recording_last_values,
                                   [&rkey](const auto& lv) { return (lv.first == rkey.bind_index); });
    const float last_value = (it != s_state.macro_recording_last_values.end()) ? it->second : 0.0f;
    if (bind_value == last_value ||
        (bind_value != 0.0f && bind_value != 1.0f && std::abs(bind_value - last_value) < (1.0f / 64.0f)))
    {
      continue;
    }

    if (it != s_state.macro_recording_last_values.end())
      it->second = bind_value;
    else
      s_state.macro_recording_last_values.emplace_back(rkey.bind_index, bind_value);

    const u32 frame =
      (timestamp > s_state.macro_recording_start_time) ?
        static_cast<u32>(std::round(Timer::ConvertValueToSeconds(timestamp - s_state.macro_recording_start_time) *
                                    s_state.macro_recording_frame_rate)) :
        0;
    s_state.macro_recording_callback(MacroSequenceAction{rkey.bind_index, frame, bind_value});
  }
}

void InputManager::StopMacroRecording()
{
  if (!Host::IsOnCoreThread())
  {
    Host::RunOnCoreThread(&InputManager::StopMacroRecording);
    return;
  }

  s_state.macro_recording_keys.clear();
  s_state.macro_recording_last_values.clear();
  s_state.macro_recording_callback = {};
}

void InputManager::UpdateSensorPolling()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  if (s_state.binding_capture_running && s_state.binding_capture_sensors)
  {
    // enable all -> null devices
    DEV_LOG("Sensor polling is now active (enabled by binding capture)");
    for (std::unique_ptr<InputSource>& source : s_state.input_sources)
    {
      if (source)
        source->SetSubclassPollDeviceList(InputSubclass::ControllerSensor, nullptr);
    }

    s_state.sensor_polling_enabled = true;
    return;
  }

  // Sensors are only needed by a running game, so don't poll them for FullscreenUI.
  std::vector<InputBindingKey> devices;
  if (System::IsValidOrInitializing())
  {
    for (const auto& it : s_state.binding_map)
    {
      if (it.first.source_subtype != InputSubclass::ControllerSensor)
        continue;

      // avoid duplicates
      const InputBindingKey& itk = it.first;
      if (std::ranges::none_of(devices, [&itk](const InputBindingKey& dk) {
            return (dk.source_type == itk.source_type && dk.source_index == itk.source_index &&
                    dk.source_subtype == InputSubclass::ControllerSensor);
          }))
      {
        devices.push_back(itk);
      }
    }
  }

  // Any change?
  if (!s_state.sensor_polling_enabled && devices.empty())
    return;

  const std::span<const InputBindingKey> devices_span = devices;
  for (std::unique_ptr<InputSource>& source : s_state.input_sources)
  {
    if (source)
      source->SetSubclassPollDeviceList(InputSubclass::ControllerSensor, &devices_span);
  }

  DEV_LOG("Sensor polling is now {} ({} devices)", (devices.empty() ? "disabled" : "enabled"), devices.size());
  s_state.sensor_polling_enabled = !devices.empty();
}

bool InputManager::DoBindingCaptureEvent(InputBindingKey key, float value, GenericInputBinding generic_key)
{
  // Threading: Only called on core thread in InvokeEvents().
  if (!s_state.binding_capture_running ||
      (key.source_type == InputSourceType::Pointer && !s_state.binding_capture_pointer))
  {
    return false;
  }

  // Inputs which can't be named, like those of a device the input source doesn't know, can't be bound.
  auto it = std::ranges::find_if(s_state.binding_capture_inputs,
                                 [key](const BindingCaptureInput& input) { return input.key.bits == key.bits; });
  const bool seen = (it != s_state.binding_capture_inputs.end());
  if ((key.source_subtype == InputSubclass::ControllerSensor && !s_state.binding_capture_sensors) ||
      (!seen && ConvertInputBindingKeyToString(InputBindingType::Button, key).empty()))
  {
    return true;
  }

  // Releases of inputs pressed before the capture started pass through, so whatever saw the press sees the release,
  // like ImGui for the button which opened a binding dialog.
  const bool consumed = (seen || value != 0.0f);

  if (seen)
  {
    // Only count travel from this capture, after a held input has returned to rest.
    if (it->armed)
    {
      it->extreme_value =
        (it->initial_value < 0.0f) ? std::max(it->extreme_value, value) : std::min(it->extreme_value, value);
    }
    it->last_value = value;
  }
  else
  {
    // Generic axes are normalized to rest at zero; their first event may already be a press. Raw axes and sensors
    // have unknown resting values, so assume they are at rest when first seen. Buttons, hats, and pointers rest at
    // zero.
    const float initial_value =
      (key.source_type == InputSourceType::Pointer || key.source_subtype == InputSubclass::ControllerButton ||
       key.source_subtype == InputSubclass::ControllerHat || generic_key != GenericInputBinding::Unknown) ?
        0.0f :
        value;
    it = s_state.binding_capture_inputs.insert(s_state.binding_capture_inputs.end(),
                                               BindingCaptureInput{key, initial_value, initial_value, value, true});
  }

  const float initial_value = it->initial_value;
  const float extreme_value = it->extreme_value;
  DEV_LOG("Binding input event: key={} value={:.2f} initial_value={:.2f} extreme_value={:.2f}",
          ConvertInputBindingKeyToString(InputBindingType::Unknown, key), value, initial_value, extreme_value);

  // Once the binding is complete, events only update the state of the inputs, so releases between the steps of a
  // sequence are still seen.
  if (s_state.binding_capture_completed)
    return consumed;

  // Distance from the resting value, so an axis moved to its opposite endpoint is still held.
  const bool is_sensor = (key.source_subtype == InputSubclass::ControllerSensor);
  const float delta_from_initial = std::abs(value - initial_value);
  const bool reverse_threshold =
    (key.source_subtype == InputSubclass::ControllerAxis && std::abs(initial_value) > 0.5f);
  const bool full_axis = (reverse_threshold && ((initial_value > 0.5f && extreme_value <= -0.5f) ||
                                                (initial_value < -0.5f && extreme_value >= 0.5f)));

  for (InputBindingKey& other_key : s_state.binding_capture_keys)
  {
    if (other_key.MaskDirection() == key.MaskDirection())
    {
      // Update the range while held, since another key in the chord may be released first.
      if (full_axis)
      {
        other_key.modifier = InputModifier::FullAxis;
        other_key.invert = (initial_value > 0.0f);
      }

      // if this key is in our new binding list, it's a "release", and we're done
      if (delta_from_initial > 0.25f)
        return consumed;

      s_state.binding_capture_completed = true;
      InvokeBindingCaptureCallback(true);
      return consumed;
    }
  }

  // an input held from a previous capture has to return to rest first
  if (!it->armed)
  {
    it->armed = (delta_from_initial <= 0.25f);
    return consumed;
  }

  // new binding, add it to the list, but wait for a decent distance first, and then wait for release
  if (delta_from_initial < 0.5f)
    return consumed;

  // Endpoint-rest axes use the side containing rest, inverted, even if this event has already crossed zero.
  InputBindingKey key_to_add = key;
  const float direction = is_sensor ? (value - initial_value) : (reverse_threshold ? initial_value : value);
  key_to_add.modifier =
    full_axis ? InputModifier::FullAxis : ((direction < 0.0f) ? InputModifier::Negate : InputModifier::None);
  key_to_add.invert = full_axis ? (initial_value > 0.0f) : reverse_threshold;
  s_state.binding_capture_keys.push_back(key_to_add);
  InvokeBindingCaptureCallback(false);
  return consumed;
}

void InputManager::InvokeBindingCaptureCallback(bool completed)
{
  // Threading: Only called on core thread.
  // The callback can stop the capture, or replace it with a new one, so it's moved out while it runs.
  BindingCaptureCallback callback = std::move(s_state.binding_capture_callback);
  callback(s_state.binding_capture_keys, completed);
  if (s_state.binding_capture_running && !s_state.binding_capture_callback)
    s_state.binding_capture_callback = std::move(callback);
}

// ------------------------------------------------------------------------
// Binding Updater
// ------------------------------------------------------------------------

void InputManager::InternalReloadBindings(const SettingsInterface& binding_si,
                                          const SettingsInterface& hotkey_binding_si)
{
  // Threading: Only called on core thread in ReloadBindings().
  s_state.binding_map.clear();
  s_state.pad_vibration_array.clear();
  s_state.pad_led_array.clear();
  s_state.macro_buttons.clear();
  s_state.pointer_move_callbacks.clear();
  s_state.has_pointer_device_bindings = false;

  // Hotkeys use the base configuration, except if the custom hotkeys option is enabled.
  AddHotkeyBindings(hotkey_binding_si);

  // If there's an input profile, we load pad bindings from it alone, rather than
  // falling back to the base configuration.
  for (u32 pad = 0; pad < NUM_CONTROLLER_AND_CARD_PORTS; pad++)
  {
    if (g_settings.controller_types[pad] == ControllerType::None)
      continue;

    const ControllerInfo& cinfo = Controller::GetControllerInfo(g_settings.controller_types[pad]);
    const std::string section = Controller::GetSettingsSection(pad);
    AddPadBindings(binding_si, section, pad, cinfo);
    LoadMacroButtonConfig(binding_si, section, pad, cinfo);
  }

  for (u32 axis = 0; axis < static_cast<u32>(InputPointerAxis::Count); axis++)
  {
    // From lilypad: 1 mouse pixel = 1/8th way down.
    const float default_scale = (axis <= static_cast<u32>(InputPointerAxis::Y)) ? 8.0f : 1.0f;
    s_state.pointer_axis_scale[axis] =
      1.0f / std::max(binding_si.GetFloatValue(
                        Settings::CONTROLLER_PORTS_SECTION_NAME,
                        TinyString::from_format("Pointer{}Scale", s_pointer_axis_names[axis]).c_str(), default_scale),
                      1.0f);
  }

  // Update whether sensor polling is enabled.
  UpdateSensorPolling();
}

void InputManager::ReloadBindings(const SettingsInterface& binding_si, const SettingsInterface& hotkey_binding_si)
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  InternalPauseVibration();
  InternalClearEffects();

  InternalReloadBindings(binding_si, hotkey_binding_si);

  UpdateRelativeMouseMode();
}

// ------------------------------------------------------------------------
// Source Management
// ------------------------------------------------------------------------

Threading::SharedLockGuard InputManager::GetSourcesReadLock()
{
  return Threading::SharedLockGuard(s_state.sources_mutex);
}

std::lock_guard<Threading::SharedMutex> InputManager::GetSourcesWriteLock()
{
  DebugAssert(Host::IsOnCoreThread());
  return std::lock_guard<Threading::SharedMutex>(s_state.sources_mutex);
}

void InputManager::ClearEffects()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  InternalPauseVibration();
  InternalClearEffects();
}

void InputManager::PauseVibration()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  InternalPauseVibration();
}

void InputManager::ClearPausingController()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());
  s_state.paused_by_controller_disconnection = INVALID_BINDING_KEY;
}

void InputManager::ReloadDevices()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  // We intentionally don't take the source lock here.
  // If sources need to add devices they will acquire the write lock themselves.
  bool changed = false;
  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i])
      changed |= s_state.input_sources[i]->ReloadDevices();
  }

  changed |= UpdatePointerCount();

  if (!changed)
    return;

  // need to get the settings lock from the system to actually load
  System::ReloadInputBindings();
}

void InputManager::CloseSources()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    // We only hold the lock while we disconnect the source.
    // This is because the source may call back into InputManager to remove devices,
    // which would deadlock if we held the lock.
    std::unique_ptr<InputSource> source;
    {
      std::lock_guard<Threading::SharedMutex> lock(s_state.sources_mutex);
      source = std::move(s_state.input_sources[i]);
    }
    if (source)
      source->Shutdown();
  }

#ifdef _WIN32
  s_state.raw_input_enabled.store(false, std::memory_order_release);
  UnregisterDeviceNotificationHandle();
#endif
}

void InputManager::PollSources()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  const bool system_running = (System::GetState() == System::State::Running);
  bool topology_changed = false;

  // Deliberately not locked here, because nothing else can modify input sources while we're polling.
  // The core thread is the only thread which can modify input state in the first place. We just protect
  // the public methods in InputManager in case those are called by other threads. If we do lock here,
  // then device connection will deadlock because we'll call public methods from the source.
  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i])
      topology_changed |= s_state.input_sources[i]->PollEvents();
  }

  if (topology_changed)
    System::ReloadInputBindings();

  if (system_running && !s_state.pad_vibration_array.empty())
    UpdateContinuedVibration();

  GenerateRelativeMouseEvents();

  if (system_running)
    UpdateMacroButtons();
}

InputManager::DeviceList InputManager::EnumerateDevices()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  DeviceList ret;

  InputBindingKey keyboard_key = {};
  keyboard_key.source_type = InputSourceType::Keyboard;
  InputBindingKey mouse_key = {};
  mouse_key.source_type = InputSourceType::Pointer;

  ret.emplace_back(keyboard_key, "Keyboard", TRANSLATE_STR("InputManager", "Keyboard"));
  if (!IsUsingRawInput())
    ret.emplace_back(mouse_key, GetPointerDeviceName(0), TRANSLATE_STR("InputManager", "Mouse"));

  // NOTE: No lock needed here since we're always on the core thread and not modifying anything.
  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i])
    {
      DeviceList devs = s_state.input_sources[i]->EnumerateDevices();
      if (ret.empty())
        ret = std::move(devs);
      else
        std::move(devs.begin(), devs.end(), std::back_inserter(ret));
    }
  }

  return ret;
}

InputManager::DeviceEffectList InputManager::EnumerateDeviceEffects(std::optional<InputBindingType> type,
                                                                    std::optional<InputBindingKey> for_device)
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  DeviceEffectList ret;

  // NOTE: No lock needed here since we're always on the core thread and not modifying anything.
  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i])
    {
      DeviceEffectList devs = s_state.input_sources[i]->EnumerateEffects(type, for_device);
      if (ret.empty())
        ret = std::move(devs);
      else
        std::move(devs.begin(), devs.end(), std::back_inserter(ret));
    }
  }

  return ret;
}

u32 InputManager::GetPollableDeviceCount()
{
  // Threading: Only called on core thread.
  DebugAssert(Host::IsOnCoreThread());

  u32 count = 0;

  // NOTE: No lock needed here since we're always on the core thread and not modifying anything.
  for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
  {
    if (s_state.input_sources[i])
      count += s_state.input_sources[i]->GetPollableDeviceCount();
  }

  return count;
}

static void GetKeyboardGenericBindingMapping(std::vector<std::pair<GenericInputBinding, std::string>>* mapping)
{
  // Threading: No shared state access.
  mapping->emplace_back(GenericInputBinding::DPadUp, "Keyboard/UpArrow");
  mapping->emplace_back(GenericInputBinding::DPadRight, "Keyboard/RightArrow");
  mapping->emplace_back(GenericInputBinding::DPadDown, "Keyboard/DownArrow");
  mapping->emplace_back(GenericInputBinding::DPadLeft, "Keyboard/LeftArrow");
  mapping->emplace_back(GenericInputBinding::LeftStickUp, "Keyboard/W");
  mapping->emplace_back(GenericInputBinding::LeftStickRight, "Keyboard/D");
  mapping->emplace_back(GenericInputBinding::LeftStickDown, "Keyboard/S");
  mapping->emplace_back(GenericInputBinding::LeftStickLeft, "Keyboard/A");
  mapping->emplace_back(GenericInputBinding::RightStickUp, "Keyboard/T");
  mapping->emplace_back(GenericInputBinding::RightStickRight, "Keyboard/H");
  mapping->emplace_back(GenericInputBinding::RightStickDown, "Keyboard/G");
  mapping->emplace_back(GenericInputBinding::RightStickLeft, "Keyboard/F");
  mapping->emplace_back(GenericInputBinding::Start, "Keyboard/Enter");
  mapping->emplace_back(GenericInputBinding::Select, "Keyboard/Backspace");
  mapping->emplace_back(GenericInputBinding::Triangle, "Keyboard/I");
  mapping->emplace_back(GenericInputBinding::Circle, "Keyboard/L");
  mapping->emplace_back(GenericInputBinding::Cross, "Keyboard/K");
  mapping->emplace_back(GenericInputBinding::Square, "Keyboard/J");
  mapping->emplace_back(GenericInputBinding::L1, "Keyboard/Q");
  mapping->emplace_back(GenericInputBinding::L2, "Keyboard/1");
  mapping->emplace_back(GenericInputBinding::L3, "Keyboard/2");
  mapping->emplace_back(GenericInputBinding::R1, "Keyboard/E");
  mapping->emplace_back(GenericInputBinding::R2, "Keyboard/3");
  mapping->emplace_back(GenericInputBinding::R3, "Keyboard/4");
}

static bool GetInternalGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping)
{
  // Threading: No shared state access.
  if (device == "Keyboard")
  {
    GetKeyboardGenericBindingMapping(mapping);
    return true;
  }

  return false;
}

bool InputManager::GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping, Error* error)
{
  // Threading: Either no shared state access if keyboard, otherwise acquires read lock.

  if (!GetInternalGenericBindingMapping(device, mapping))
  {
    const auto lock = GetSourcesReadLock();

    for (u32 i = FIRST_EXTERNAL_INPUT_SOURCE; i < LAST_EXTERNAL_INPUT_SOURCE; i++)
    {
      if (s_state.input_sources[i] && s_state.input_sources[i]->GetGenericBindingMapping(device, mapping))
        break;
    }
  }

  if (mapping->empty())
  {
    Error::SetStringFmt(
      error,
      TRANSLATE_FS(
        "InputManager",
        "No generic bindings were generated for device '{}'. The controller/source may not support automatic mapping."),
      device);
    return false;
  }

  return true;
}

bool InputManager::IsInputSourceEnabled(const SettingsInterface& si, InputSourceType type)
{
  // Threading: No shared state access.
  return si.GetBoolValue(SOURCES_CONFIG_SECTION, InputSourceToString(type), GetInputSourceDefaultEnabled(type));
}

bool InputManager::UpdateInputSourceState(const SettingsInterface& si,
                                          std::unique_lock<Threading::Mutex>& settings_lock, InputSourceType type,
                                          std::unique_ptr<InputSource> (*factory_function)())
{
  // Threading: Only called in ReloadSources() on core thread. Writes take write lock.
  const bool enabled = IsInputSourceEnabled(si, type);
  std::unique_ptr<InputSource>& source = s_state.input_sources[static_cast<u32>(type)];
  if (enabled)
  {
    if (source)
    {
      source->UpdateSettings(si, settings_lock);
      return false;
    }
    else
    {
      {
        const std::lock_guard lock(s_state.sources_mutex);
        source = factory_function();
      }
      if (!source || !source->Initialize(si, settings_lock))
      {
        ERROR_LOG("Source '{}' failed to initialize.", InputSourceToString(type));

        std::unique_ptr<InputSource> destroy_source;
        {
          const std::lock_guard lock(s_state.sources_mutex);
          destroy_source = std::move(source);
        }
        if (destroy_source)
          destroy_source->Shutdown();
        return false;
      }

      return true;
    }
  }
  else
  {
    // Hold the lock while removing it to prevent anything else reading state.
    std::unique_ptr<InputSource> destroy_source;
    {
      const std::lock_guard lock(s_state.sources_mutex);
      destroy_source = std::move(source);
    }
    if (destroy_source)
    {
      destroy_source->Shutdown();
      destroy_source.reset();
      return true;
    }

    return false;
  }
}

void InputManager::ReloadSources(const SettingsInterface& sources_si, std::unique_lock<Threading::Mutex>& settings_lock)
{
  // Threading: Only called in ReloadSourcesAndBindings() on core thread.
#ifdef _WIN32
  // Request device notifications when using raw input/dinput, as we need to manually handle device changes.
  // XInput doesn't need them, it polls disconnected slots periodically. Register before creating the sources,
  // so that we don't miss any devices that are connected between the initial enumeration and registration.
  if (IsInputSourceEnabled(sources_si, InputSourceType::DInput) ||
      IsInputSourceEnabled(sources_si, InputSourceType::RawInput))
  {
    if (!s_state.device_notification_handle)
      RegisterDeviceNotificationHandle();
  }
  else
  {
    if (s_state.device_notification_handle)
      UnregisterDeviceNotificationHandle();
  }

  UpdateInputSourceState(sources_si, settings_lock, InputSourceType::DInput, &InputSource::CreateDInputSource);
  UpdateInputSourceState(sources_si, settings_lock, InputSourceType::XInput, &InputSource::CreateXInputSource);
  if (UpdateInputSourceState(sources_si, settings_lock, InputSourceType::RawInput,
                             &InputSource::CreateWin32RawInputSource))
  {
    s_state.raw_input_enabled.store(
      static_cast<bool>(s_state.input_sources[static_cast<size_t>(InputSourceType::RawInput)]),
      std::memory_order_release);
  }
#endif
  UpdateInputSourceState(sources_si, settings_lock, InputSourceType::SDL, &InputSource::CreateSDLSource);

  UpdatePointerCount();
}

void InputManager::ReloadSourcesAndBindings(const SettingsInterface& sources_si, const SettingsInterface& binding_si,
                                            const SettingsInterface& hotkey_binding_si,
                                            std::unique_lock<Threading::Mutex>& settings_lock)
{
  // Threading: Public function that is only called on core thread, and takes the settings lock.
  DebugAssert(Host::IsOnCoreThread());
  ReloadSources(sources_si, settings_lock);
  InternalReloadBindings(binding_si, hotkey_binding_si);
  UpdateRelativeMouseMode();
}

#ifdef _WIN32

DWORD InputManager::DeviceNotificationCallback(HCMNOTIFICATION hNotify, PVOID Context, CM_NOTIFY_ACTION Action,
                                               PCM_NOTIFY_EVENT_DATA EventData, DWORD EventDataSize)
{
  // Threading: Can be called from a worker thread.
  if (Action != CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL && Action != CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL)
    return ERROR_SUCCESS;

  // We're notified for every interface class, but only HID (dinput) and mouse (raw input) interfaces are relevant.
  if (EventData->u.DeviceInterface.ClassGuid != GUID_DEVINTERFACE_HID &&
      EventData->u.DeviceInterface.ClassGuid != GUID_DEVINTERFACE_MOUSE)
  {
    return ERROR_SUCCESS;
  }

  // This comes through on a thread pool worker, so we need to queue the reload on the core thread.
  // We tend to get a few of these in quick succession, so try to batch the reloads together.
  if (!s_state.device_notification_reload_pending.exchange(true, std::memory_order_acq_rel))
  {
    Host::RunOnCoreThread([]() {
      DEV_LOG("Reloading input devices due to device notification.");
      s_state.device_notification_reload_pending.store(false, std::memory_order_release);
      ReloadDevices();
    });
  }

  return ERROR_SUCCESS;
}

void InputManager::RegisterDeviceNotificationHandle()
{
  // Threading: Only called by core thread in ReloadSources().
  DebugAssert(!s_state.device_notification_handle);
  s_state.device_notification_reload_pending.store(false, std::memory_order_release);

  // We use these notifications to detect when a controller is connected or disconnected.
  CM_NOTIFY_FILTER filter = {};
  filter.cbSize = sizeof(CM_NOTIFY_FILTER);
  filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
  filter.Flags = CM_NOTIFY_FILTER_FLAG_ALL_INTERFACE_CLASSES;

  const CONFIGRET cr = CM_Register_Notification(&filter, nullptr, &InputManager::DeviceNotificationCallback,
                                                &s_state.device_notification_handle);
  if (cr != CR_SUCCESS)
  {
    ERROR_LOG("CM_Register_Notification() failed: {}", cr);
    s_state.device_notification_handle = nullptr;
  }
}

void InputManager::UnregisterDeviceNotificationHandle()
{
  // Threading: Only called by core thread in ReloadSources() and CloseSources().
  if (!s_state.device_notification_handle)
    return;

  CM_Unregister_Notification(s_state.device_notification_handle);
  s_state.device_notification_handle = nullptr;
}

#endif
