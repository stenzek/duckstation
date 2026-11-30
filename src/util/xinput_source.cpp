// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "xinput_source.h"
#include "input_manager_private.h"
#include "translation.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/log.h"
#include "common/string_util.h"
#include "common/timer.h"

#include "IconsPromptFont.h"
#include "fmt/format.h"

#include <cmath>

LOG_CHANNEL(XInputSource);

static constexpr u32 MOTOR_INDEX_LARGE = 0;
static constexpr u32 MOTOR_INDEX_SMALL = 1;

// Querying an empty slot is expensive, and device notifications can arrive before XInput sees the controller.
static constexpr double DISCONNECTED_POLL_INTERVAL = 1.0;

static constexpr std::array<const char*, XInputSource::NUM_AXES> s_axis_names = {{
  TRANSLATE_NOOP("XInputSource", "LeftX"),        // AXIS_LEFTX
  TRANSLATE_NOOP("XInputSource", "LeftY"),        // AXIS_LEFTY
  TRANSLATE_NOOP("XInputSource", "RightX"),       // AXIS_RIGHTX
  TRANSLATE_NOOP("XInputSource", "RightY"),       // AXIS_RIGHTY
  TRANSLATE_NOOP("XInputSource", "LeftTrigger"),  // AXIS_TRIGGERLEFT
  TRANSLATE_NOOP("XInputSource", "RightTrigger"), // AXIS_TRIGGERRIGHT
}};
static constexpr std::array<std::array<const char*, 2>, XInputSource::NUM_AXES> s_axis_icons = {{
  {{ICON_PF_LEFT_ANALOG_LEFT, ICON_PF_LEFT_ANALOG_RIGHT}},   // AXIS_LEFTX
  {{ICON_PF_LEFT_ANALOG_UP, ICON_PF_LEFT_ANALOG_DOWN}},      // AXIS_LEFTY
  {{ICON_PF_RIGHT_ANALOG_LEFT, ICON_PF_RIGHT_ANALOG_RIGHT}}, // AXIS_RIGHTX
  {{ICON_PF_RIGHT_ANALOG_UP, ICON_PF_RIGHT_ANALOG_DOWN}},    // AXIS_RIGHTY
  {{nullptr, ICON_PF_LEFT_TRIGGER_LT}},                      // AXIS_TRIGGERLEFT
  {{nullptr, ICON_PF_RIGHT_TRIGGER_RT}},                     // AXIS_TRIGGERRIGHT
}};
static constexpr std::array<std::array<GenericInputBinding, 2>, XInputSource::NUM_AXES>
  s_xinput_generic_binding_axis_mapping = {{
    {{GenericInputBinding::LeftStickLeft, GenericInputBinding::LeftStickRight}},   // AXIS_LEFTX
    {{GenericInputBinding::LeftStickUp, GenericInputBinding::LeftStickDown}},      // AXIS_LEFTY
    {{GenericInputBinding::RightStickLeft, GenericInputBinding::RightStickRight}}, // AXIS_RIGHTX
    {{GenericInputBinding::RightStickUp, GenericInputBinding::RightStickDown}},    // AXIS_RIGHTY
    {{GenericInputBinding::Unknown, GenericInputBinding::L2}},                     // AXIS_TRIGGERLEFT
    {{GenericInputBinding::Unknown, GenericInputBinding::R2}},                     // AXIS_TRIGGERRIGHT
  }};

static constexpr std::array<const char*, XInputSource::NUM_BUTTONS> s_button_names = {{
  TRANSLATE_NOOP("XInputSource", "DPadUp"),        // XINPUT_GAMEPAD_DPAD_UP
  TRANSLATE_NOOP("XInputSource", "DPadDown"),      // XINPUT_GAMEPAD_DPAD_DOWN
  TRANSLATE_NOOP("XInputSource", "DPadLeft"),      // XINPUT_GAMEPAD_DPAD_LEFT
  TRANSLATE_NOOP("XInputSource", "DPadRight"),     // XINPUT_GAMEPAD_DPAD_RIGHT
  TRANSLATE_NOOP("XInputSource", "Start"),         // XINPUT_GAMEPAD_START
  TRANSLATE_NOOP("XInputSource", "Back"),          // XINPUT_GAMEPAD_BACK
  TRANSLATE_NOOP("XInputSource", "LeftStick"),     // XINPUT_GAMEPAD_LEFT_THUMB
  TRANSLATE_NOOP("XInputSource", "RightStick"),    // XINPUT_GAMEPAD_RIGHT_THUMB
  TRANSLATE_NOOP("XInputSource", "LeftShoulder"),  // XINPUT_GAMEPAD_LEFT_SHOULDER
  TRANSLATE_NOOP("XInputSource", "RightShoulder"), // XINPUT_GAMEPAD_RIGHT_SHOULDER
  TRANSLATE_NOOP("XInputSource", "A"),             // XINPUT_GAMEPAD_A
  TRANSLATE_NOOP("XInputSource", "B"),             // XINPUT_GAMEPAD_B
  TRANSLATE_NOOP("XInputSource", "X"),             // XINPUT_GAMEPAD_X
  TRANSLATE_NOOP("XInputSource", "Y"),             // XINPUT_GAMEPAD_Y
  TRANSLATE_NOOP("XInputSource", "Guide"),         // XINPUT_GAMEPAD_GUIDE
}};
static constexpr std::array<u16, XInputSource::NUM_BUTTONS> s_button_masks = {{
  XINPUT_GAMEPAD_DPAD_UP,
  XINPUT_GAMEPAD_DPAD_DOWN,
  XINPUT_GAMEPAD_DPAD_LEFT,
  XINPUT_GAMEPAD_DPAD_RIGHT,
  XINPUT_GAMEPAD_START,
  XINPUT_GAMEPAD_BACK,
  XINPUT_GAMEPAD_LEFT_THUMB,
  XINPUT_GAMEPAD_RIGHT_THUMB,
  XINPUT_GAMEPAD_LEFT_SHOULDER,
  XINPUT_GAMEPAD_RIGHT_SHOULDER,
  XINPUT_GAMEPAD_A,
  XINPUT_GAMEPAD_B,
  XINPUT_GAMEPAD_X,
  XINPUT_GAMEPAD_Y,
  0x400, // XINPUT_GAMEPAD_GUIDE
}};

static constexpr const std::array s_scp_axis_fields = {
  &SCP_EXTN::SCP_LX, &SCP_EXTN::SCP_LY, &SCP_EXTN::SCP_RX, &SCP_EXTN::SCP_RY, &SCP_EXTN::SCP_L2, &SCP_EXTN::SCP_R2,
};
static_assert(std::size(s_scp_axis_fields) == XInputSource::NUM_AXES);

static constexpr const std::array s_scp_button_fields = {
  &SCP_EXTN::SCP_UP,     &SCP_EXTN::SCP_DOWN, &SCP_EXTN::SCP_LEFT, &SCP_EXTN::SCP_RIGHT, &SCP_EXTN::SCP_START,
  &SCP_EXTN::SCP_SELECT, &SCP_EXTN::SCP_L3,   &SCP_EXTN::SCP_R3,   &SCP_EXTN::SCP_L1,    &SCP_EXTN::SCP_R1,
  &SCP_EXTN::SCP_X,      &SCP_EXTN::SCP_C,    &SCP_EXTN::SCP_S,    &SCP_EXTN::SCP_T,     &SCP_EXTN::SCP_PS,
};
static_assert(std::size(s_scp_button_fields) == XInputSource::NUM_BUTTONS);

static constexpr std::array<const char*, XInputSource::NUM_BUTTONS> s_button_icons = {{
  ICON_PF_XBOX_DPAD_UP,       // XINPUT_GAMEPAD_DPAD_UP
  ICON_PF_XBOX_DPAD_DOWN,     // XINPUT_GAMEPAD_DPAD_DOWN
  ICON_PF_XBOX_DPAD_LEFT,     // XINPUT_GAMEPAD_DPAD_LEFT
  ICON_PF_XBOX_DPAD_RIGHT,    // XINPUT_GAMEPAD_DPAD_RIGHT
  ICON_PF_BURGER_MENU,        // XINPUT_GAMEPAD_START
  ICON_PF_SHARE_CAPTURE,      // XINPUT_GAMEPAD_BACK
  ICON_PF_LEFT_ANALOG_CLICK,  // XINPUT_GAMEPAD_LEFT_THUMB
  ICON_PF_RIGHT_ANALOG_CLICK, // XINPUT_GAMEPAD_RIGHT_THUMB
  ICON_PF_LEFT_SHOULDER_LB,   // XINPUT_GAMEPAD_LEFT_SHOULDER
  ICON_PF_RIGHT_SHOULDER_RB,  // XINPUT_GAMEPAD_RIGHT_SHOULDER
  ICON_PF_BUTTON_A,           // XINPUT_GAMEPAD_A
  ICON_PF_BUTTON_B,           // XINPUT_GAMEPAD_B
  ICON_PF_BUTTON_X,           // XINPUT_GAMEPAD_X
  ICON_PF_BUTTON_Y,           // XINPUT_GAMEPAD_Y
  ICON_PF_XBOX,               // XINPUT_GAMEPAD_GUIDE
}};
static constexpr std::array<GenericInputBinding, XInputSource::NUM_BUTTONS> s_xinput_generic_binding_button_mapping = {{
  GenericInputBinding::DPadUp,    // XINPUT_GAMEPAD_DPAD_UP
  GenericInputBinding::DPadDown,  // XINPUT_GAMEPAD_DPAD_DOWN
  GenericInputBinding::DPadLeft,  // XINPUT_GAMEPAD_DPAD_LEFT
  GenericInputBinding::DPadRight, // XINPUT_GAMEPAD_DPAD_RIGHT
  GenericInputBinding::Start,     // XINPUT_GAMEPAD_START
  GenericInputBinding::Select,    // XINPUT_GAMEPAD_BACK
  GenericInputBinding::L3,        // XINPUT_GAMEPAD_LEFT_THUMB
  GenericInputBinding::R3,        // XINPUT_GAMEPAD_RIGHT_THUMB
  GenericInputBinding::L1,        // XINPUT_GAMEPAD_LEFT_SHOULDER
  GenericInputBinding::R1,        // XINPUT_GAMEPAD_RIGHT_SHOULDER
  GenericInputBinding::Cross,     // XINPUT_GAMEPAD_A
  GenericInputBinding::Circle,    // XINPUT_GAMEPAD_B
  GenericInputBinding::Square,    // XINPUT_GAMEPAD_X
  GenericInputBinding::Triangle,  // XINPUT_GAMEPAD_Y
  GenericInputBinding::System,    // XINPUT_GAMEPAD_GUIDE
}};

XInputSource::XInputSource() = default;

XInputSource::~XInputSource() = default;

bool XInputSource::Initialize(const SettingsInterface& si, std::unique_lock<Threading::Mutex>& settings_lock)
{
  // xinput1_3.dll is flawed and obsolete, but it's also commonly used by wrappers.
  // For this reason, try to load it *only* from the application directory, and not system32.
  m_xinput_module = LoadLibraryExW(L"xinput1_3", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
  if (!m_xinput_module)
  {
    m_xinput_module = LoadLibraryW(L"xinput1_4");
  }
  if (!m_xinput_module)
  {
    m_xinput_module = LoadLibraryW(L"xinput9_1_0");
  }
  if (!m_xinput_module)
  {
    ERROR_LOG("Failed to load XInput module.");
    return false;
  }

  // Try the hidden version of XInputGetState(), which lets us query the guide button.
  m_xinput_get_state = reinterpret_cast<decltype(m_xinput_get_state)>(
    reinterpret_cast<void*>(GetProcAddress(m_xinput_module, reinterpret_cast<LPCSTR>(100))));
  if (!m_xinput_get_state)
  {
    m_xinput_get_state = reinterpret_cast<decltype(m_xinput_get_state)>(
      reinterpret_cast<void*>(GetProcAddress(m_xinput_module, "XInputGetState")));
  }
  m_xinput_set_state = reinterpret_cast<decltype(m_xinput_set_state)>(
    reinterpret_cast<void*>(GetProcAddress(m_xinput_module, "XInputSetState")));
  m_xinput_get_capabilities = reinterpret_cast<decltype(m_xinput_get_capabilities)>(
    reinterpret_cast<void*>(GetProcAddress(m_xinput_module, "XInputGetCapabilities")));

  if (!m_xinput_get_state || !m_xinput_set_state || !m_xinput_get_capabilities)
  {
    ERROR_LOG("Failed to get XInput function pointers.");
    return false;
  }

  // Only present with SCP extension (DSHidMini)
  m_xinput_get_extended =
    reinterpret_cast<decltype(m_xinput_get_extended)>(GetProcAddress(m_xinput_module, "XInputGetExtended"));
  if (m_xinput_get_extended)
    INFO_COLOR_LOG(StrongGreen, "XInputGetExtended() is available, SCP extension features enabled.");
  else
    INFO_COLOR_LOG(StrongOrange, "XInputGetExtended() is not available, SCP extension features disabled.");

  PollEvents();
  return true;
}

void XInputSource::UpdateSettings(const SettingsInterface& si, std::unique_lock<Threading::Mutex>& settings_lock)
{
}

bool XInputSource::UseSCPExtn() const
{
  return (m_xinput_get_extended != nullptr);
}

DWORD XInputSource::GetControllerState(u32 index, ControllerState* state)
{
  if (UseSCPExtn())
    return m_xinput_get_extended(index, &state->scp_extn);
  else
    return m_xinput_get_state(index, &state->xinput);
}

bool XInputSource::ReloadDevices()
{
  // Disconnected slots are periodically polled in PollEvents() instead.
  return false;
}

void XInputSource::Shutdown()
{
  for (u32 i = 0; i < NUM_CONTROLLERS; i++)
  {
    if (m_controllers[i].connected)
      HandleControllerDisconnection(i);
  }

  if (m_xinput_module)
  {
    FreeLibrary(m_xinput_module);
    m_xinput_module = nullptr;
  }

  m_xinput_get_state = nullptr;
  m_xinput_set_state = nullptr;
  m_xinput_get_capabilities = nullptr;
  m_xinput_get_extended = nullptr;
}

bool XInputSource::PollEvents()
{
  bool topology_changed = false;

  const u64 current_time = Timer::GetCurrentValue();
  const bool poll_disconnected =
    ((current_time - m_last_disconnected_poll_time) >= Timer::ConvertSecondsToValue(DISCONNECTED_POLL_INTERVAL));
  if (poll_disconnected)
    m_last_disconnected_poll_time = current_time;

  for (u32 i = 0; i < NUM_CONTROLLERS; i++)
  {
    const bool was_connected = m_controllers[i].connected;
    if (!was_connected && !poll_disconnected)
      continue;

    ControllerState new_state;
    const DWORD result = GetControllerState(i, &new_state);
    if (result == ERROR_SUCCESS)
    {
      if (!was_connected)
      {
        HandleControllerConnection(i, new_state);
        topology_changed = true;
      }
      else
        CheckForStateChanges(i, new_state);
    }
    else if (was_connected)
    {
      if (result != ERROR_DEVICE_NOT_CONNECTED)
        WARNING_LOG("XInputGetState({}) failed: 0x{:08X} / 0x{:08X}", i, result, GetLastError());

      HandleControllerDisconnection(i);
      topology_changed = true;
    }
  }
  return topology_changed;
}

InputManager::DeviceList XInputSource::EnumerateDevices()
{
  InputManager::DeviceList ret;

  for (u32 i = 0; i < NUM_CONTROLLERS; i++)
  {
    if (!m_controllers[i].connected)
      continue;

    ret.emplace_back(MakeGenericControllerDeviceKey(InputSourceType::XInput, i), GetDeviceIdentifier(i),
                     GetDeviceName(i));
  }

  return ret;
}

std::string XInputSource::GetDeviceIdentifier(u32 index)
{
  return fmt::format("XInput-{}", index);
}

std::string XInputSource::GetDeviceName(u32 index)
{
  return fmt::format("XInput Controller {}", index);
}

bool XInputSource::ContainsDevice(std::string_view device) const
{
  return device.starts_with("XInput-");
}

std::optional<InputBindingKey> XInputSource::ParseKeyString(std::string_view device, std::string_view binding)
{
  if (!device.starts_with("XInput-") || binding.empty())
    return std::nullopt;

  const std::optional<s32> player_id = StringUtil::FromCharsExact<s32>(device.substr(7));
  if (!player_id.has_value() || player_id.value() < 0)
    return std::nullopt;

  InputBindingKey key = {};
  key.source_type = InputSourceType::XInput;
  key.source_index = static_cast<u32>(player_id.value());

  if (binding.ends_with("Motor"))
  {
    key.source_subtype = InputSubclass::ControllerMotor;
    if (binding == "LargeMotor")
    {
      key.data = MOTOR_INDEX_LARGE;
      return key;
    }
    else if (binding == "SmallMotor")
    {
      key.data = MOTOR_INDEX_SMALL;
      return key;
    }
    else
    {
      return std::nullopt;
    }
  }
  else if (binding[0] == '+' || binding[0] == '-')
  {
    // likely an axis
    const std::string_view axis_name(binding.substr(1));
    for (u32 i = 0; i < std::size(s_axis_names); i++)
    {
      if (axis_name == s_axis_names[i])
      {
        // found an axis!
        key.source_subtype = InputSubclass::ControllerAxis;
        key.data = i;
        key.modifier = binding[0] == '-' ? InputModifier::Negate : InputModifier::None;
        return key;
      }
    }
  }
  else
  {
    // must be a button
    for (u32 i = 0; i < std::size(s_button_names); i++)
    {
      if (binding == s_button_names[i])
      {
        key.source_subtype = InputSubclass::ControllerButton;
        key.data = i;
        return key;
      }
    }
  }

  // unknown axis/button
  return std::nullopt;
}

SmallString XInputSource::ConvertKeyToString(InputBindingKey key)
{
  if (key.source_type == InputSourceType::XInput)
  {
    if (key.source_subtype == InputSubclass::ControllerAxis && key.data < std::size(s_axis_names))
    {
      const char modifier = key.modifier == InputModifier::Negate ? '-' : '+';
      return SmallString::from_format("XInput-{}/{}{}", static_cast<u32>(key.source_index), modifier,
                                      s_axis_names[key.data]);
    }
    else if (key.source_subtype == InputSubclass::ControllerButton && key.data < std::size(s_button_names))
    {
      return SmallString::from_format("XInput-{}/{}", static_cast<u32>(key.source_index), s_button_names[key.data]);
    }
    else if (key.source_subtype == InputSubclass::ControllerMotor)
    {
      return SmallString::from_format("XInput-{}/{}Motor", static_cast<u32>(key.source_index),
                                      (key.data == MOTOR_INDEX_SMALL) ? "Small" : "Large");
    }
  }

  return {};
}

SmallString XInputSource::ConvertKeyToDisplayString(InputBindingKey key, bool allow_icon,
                                                    InputManager::BindingIconMappingFunction mapper)
{
  if (key.source_type == InputSourceType::XInput)
  {
    if (allow_icon)
    {
      if (key.source_subtype == InputSubclass::ControllerAxis)
      {
        if (key.data < std::size(s_axis_icons) && key.modifier != InputModifier::FullAxis)
        {
          return SmallString::from_format(TRANSLATE_FS("XInputSource", "XInput-{0}  {1}"),
                                          static_cast<u32>(key.source_index),
                                          mapper(s_axis_icons[key.data][key.modifier == InputModifier::None]));
        }
      }
      else if (key.source_subtype == InputSubclass::ControllerButton)
      {
        if (key.data < std::size(s_button_icons))
        {
          return SmallString::from_format(TRANSLATE_FS("XInputSource", "XInput-{0}  {1}"),
                                          static_cast<u32>(key.source_index), mapper(s_button_icons[key.data]));
        }
      }
      else if (key.source_subtype == InputSubclass::ControllerMotor)
      {
        return SmallString::from_format(TRANSLATE_FS("XInputSource", "XInput-{0}/{1}"),
                                        static_cast<u32>(key.source_index),
                                        (key.data == MOTOR_INDEX_SMALL) ? ICON_PF_VIBRATION : ICON_PF_VIBRATION_L);
      }
    }
    else
    {
      if (key.source_subtype == InputSubclass::ControllerAxis && key.data < std::size(s_axis_names))
      {
        const char modifier = key.modifier == InputModifier::Negate ? '-' : '+';
        return SmallString::from_format(TRANSLATE_FS("XInputSource", "XInput-{0}/{1}{2}"),
                                        static_cast<u32>(key.source_index), modifier,
                                        Host::TranslateToStringView("XInputSource", s_axis_names[key.data]));
      }
      else if (key.source_subtype == InputSubclass::ControllerButton && key.data < std::size(s_button_names))
      {
        return SmallString::from_format(TRANSLATE_FS("XInputSource", "XInput-{0}/{1}"),
                                        static_cast<u32>(key.source_index),
                                        Host::TranslateToStringView("XInputSource", s_button_names[key.data]));
      }
      else if (key.source_subtype == InputSubclass::ControllerMotor)
      {
        return SmallString::from_format(TRANSLATE_FS("XInputSource", "XInput-{0}/{1}"),
                                        static_cast<u32>(key.source_index),
                                        (key.data == MOTOR_INDEX_SMALL) ? TRANSLATE_SV("XInputSource", "SmallMotor") :
                                                                          TRANSLATE_SV("XInputSource", "LargeMotor"));
      }
    }
  }

  return {};
}

void XInputSource::SetSubclassPollDeviceList(InputSubclass subclass, const std::span<const InputBindingKey>* devices)
{
}

std::unique_ptr<ForceFeedbackDevice> XInputSource::CreateForceFeedbackDevice(std::string_view device, Error* error)
{
  Error::SetStringView(error, "Not supported on this input source.");
  return {};
}

InputManager::DeviceEffectList XInputSource::EnumerateEffects(std::optional<InputBindingInfo::Type> type,
                                                              std::optional<InputBindingKey> for_device)
{
  if (for_device.has_value() && for_device->source_type != InputSourceType::XInput)
    return {};

  if (type.has_value() && type.value() != InputBindingInfo::Type::Motor)
    return {};

  InputManager::DeviceEffectList ret;
  for (u32 i = 0; i < NUM_CONTROLLERS; i++)
  {
    if (for_device.has_value() && for_device->source_index != i)
      continue;

    const ControllerData& cd = m_controllers[i];
    if (!cd.connected)
      continue;

    if (cd.has_large_motor)
    {
      ret.emplace_back(InputBindingInfo::Type::Motor,
                       MakeGenericControllerMotorKey(InputSourceType::XInput, i, MOTOR_INDEX_LARGE));
    }

    if (cd.has_small_motor)
    {
      ret.emplace_back(InputBindingInfo::Type::Motor,
                       MakeGenericControllerMotorKey(InputSourceType::XInput, i, MOTOR_INDEX_SMALL));
    }
  }

  return ret;
}

u32 XInputSource::GetPollableDeviceCount() const
{
  return static_cast<u32>(std::ranges::count_if(m_controllers, [](const ControllerData& cd) { return cd.connected; }));
}

bool XInputSource::GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping)
{
  if (!device.starts_with("XInput-"))
    return false;

  const std::optional<s32> player_id = StringUtil::FromCharsExact<s32>(device.substr(7));
  if (!player_id.has_value() || player_id.value() < 0)
    return false;

  if (player_id.value() < 0 || player_id.value() >= static_cast<s32>(XUSER_MAX_COUNT))
    return false;

  // assume all buttons are present.
  const s32 pid = player_id.value();
  for (u32 i = 0; i < std::size(s_xinput_generic_binding_axis_mapping); i++)
  {
    const GenericInputBinding negative = s_xinput_generic_binding_axis_mapping[i][0];
    const GenericInputBinding positive = s_xinput_generic_binding_axis_mapping[i][1];
    if (negative != GenericInputBinding::Unknown)
      mapping->emplace_back(negative, fmt::format("XInput-{}/-{}", pid, s_axis_names[i]));

    if (positive != GenericInputBinding::Unknown)
      mapping->emplace_back(positive, fmt::format("XInput-{}/+{}", pid, s_axis_names[i]));
  }
  for (u32 i = 0; i < std::size(s_xinput_generic_binding_button_mapping); i++)
  {
    const GenericInputBinding binding = s_xinput_generic_binding_button_mapping[i];
    if (binding != GenericInputBinding::Unknown)
      mapping->emplace_back(binding, fmt::format("XInput-{}/{}", pid, s_button_names[i]));
  }

  if (m_controllers[pid].has_small_motor)
    mapping->emplace_back(GenericInputBinding::SmallMotor, fmt::format("XInput-{}/SmallMotor", pid));
  if (m_controllers[pid].has_large_motor)
    mapping->emplace_back(GenericInputBinding::LargeMotor, fmt::format("XInput-{}/LargeMotor", pid));

  return true;
}

void XInputSource::HandleControllerConnection(u32 index, const ControllerState& state)
{
  INFO_LOG("XInput controller {} connected.", index);

  XINPUT_CAPABILITIES caps = {};
  if (m_xinput_get_capabilities(index, 0, &caps) != ERROR_SUCCESS)
    WARNING_LOG("Failed to get XInput capabilities for controller {}", index);

  {
    const auto lock = InputManager::GetSourcesWriteLock();
    ControllerData& cd = m_controllers[index];
    cd.connected = true;
    cd.has_large_motor = caps.Vibration.wLeftMotorSpeed != 0;
    cd.has_small_motor = caps.Vibration.wRightMotorSpeed != 0;
    cd.last_state = state;
  }

  // try to detect xbox-like pads...
  std::optional<InputManager::GamepadButtonType> gamepad_button_type;
  if (caps.Type == XINPUT_DEVTYPE_GAMEPAD && caps.SubType == XINPUT_DEVSUBTYPE_GAMEPAD &&
      !(caps.Flags & XINPUT_CAPS_NO_NAVIGATION))
  {
    gamepad_button_type = InputManager::GamepadButtonType::Xbox;
  }

  InputManager::OnInputDeviceConnected(MakeGenericControllerDeviceKey(InputSourceType::XInput, index),
                                       GetDeviceIdentifier(index), GetDeviceName(index), gamepad_button_type);
}

void XInputSource::HandleControllerDisconnection(u32 index)
{
  INFO_LOG("XInput controller {} disconnected.", index);

  {
    const auto lock = InputManager::GetSourcesWriteLock();
    m_controllers[index] = {};
  }

  InputManager::OnInputDeviceDisconnected(MakeGenericControllerDeviceKey(InputSourceType::XInput, index),
                                          GetDeviceIdentifier(index));
}

void XInputSource::CheckForStateChanges(u32 index, const ControllerState& new_state)
{
  ControllerData& cd = m_controllers[index];
  if (!UseSCPExtn())
  {
    if (new_state.xinput.dwPacketNumber == cd.last_state.xinput.dwPacketNumber)
      return;

    XINPUT_GAMEPAD& ogp = cd.last_state.xinput.Gamepad;
    const XINPUT_GAMEPAD& ngp = new_state.xinput.Gamepad;

#define CHECK_AXIS(field, axis, min_value, max_value)                                                                  \
  if (ogp.field != ngp.field)                                                                                          \
  {                                                                                                                    \
    InputManager::InvokeEvents(MakeGenericControllerAxisKey(InputSourceType::XInput, index, axis),                     \
                               static_cast<float>(ngp.field) / ((ngp.field < 0) ? min_value : max_value),              \
                               s_xinput_generic_binding_axis_mapping[axis][BoolToUInt8(ngp.field >= 0)]);              \
  }

    // Y axes is inverted in XInput when compared to SDL.
    CHECK_AXIS(sThumbLX, AXIS_LEFTX, 32768, 32767);
    CHECK_AXIS(sThumbLY, AXIS_LEFTY, -32768, -32767);
    CHECK_AXIS(sThumbRX, AXIS_RIGHTX, 32768, 32767);
    CHECK_AXIS(sThumbRY, AXIS_RIGHTY, -32768, -32767);
    CHECK_AXIS(bLeftTrigger, AXIS_LEFTTRIGGER, 0, 255);
    CHECK_AXIS(bRightTrigger, AXIS_RIGHTTRIGGER, 0, 255);

#undef CHECK_AXIS

    const u16 old_button_bits = ogp.wButtons;
    const u16 new_button_bits = ngp.wButtons;
    if (old_button_bits != new_button_bits)
    {
      for (u32 button = 0; button < NUM_BUTTONS; button++)
      {
        const u16 button_mask = s_button_masks[button];
        if ((old_button_bits & button_mask) != (new_button_bits & button_mask))
        {
          const GenericInputBinding generic_key = s_xinput_generic_binding_button_mapping[button];
          const float value = ((new_button_bits & button_mask) != 0) ? 1.0f : 0.0f;
          InputManager::InvokeEvents(MakeGenericControllerButtonKey(InputSourceType::XInput, index, button), value,
                                     generic_key);
        }
      }
    }
  }
  else
  {
    for (u32 i = 0; i < NUM_AXES; i++)
    {
      const float old_value = (cd.last_state.scp_extn.*s_scp_axis_fields[i]);
      const float new_value = (new_state.scp_extn.*s_scp_axis_fields[i]);
      if (old_value != new_value)
      {
        // Y axes is inverted in XInput when compared to SDL.
        const bool invert = (i == AXIS_LEFTY || i == AXIS_RIGHTY);
        InputManager::InvokeEvents(MakeGenericControllerAxisKey(InputSourceType::XInput, index, i),
                                   invert ? (new_value * -1.0f) : new_value,
                                   s_xinput_generic_binding_axis_mapping[i][BoolToUInt8(new_value >= 0)]);
      }
    }

    for (u32 i = 0; i < NUM_BUTTONS; i++)
    {
      const float old_value = (cd.last_state.scp_extn.*s_scp_button_fields[i]);
      const float new_value = (new_state.scp_extn.*s_scp_button_fields[i]);
      if (old_value != new_value)
      {
        const GenericInputBinding generic_key = s_xinput_generic_binding_button_mapping[i];
        InputManager::InvokeEvents(MakeGenericControllerButtonKey(InputSourceType::XInput, index, i), new_value,
                                   generic_key);
      }
    }
  }

  cd.last_state = new_state;
}

std::optional<float> XInputSource::GetCurrentValue(InputBindingKey key)
{
  if (key.source_type != InputSourceType::XInput || key.source_index >= NUM_CONTROLLERS)
    return std::nullopt;

  const ControllerData& cd = m_controllers[key.source_index];
  if (!cd.connected)
    return std::nullopt;

  if (key.source_subtype == InputSubclass::ControllerAxis && key.data < NUM_AXES)
  {
    if (!UseSCPExtn())
    {
      const XINPUT_GAMEPAD& state = cd.last_state.xinput.Gamepad;
#define CHECK_AXIS(field, axis, min_value, max_value)                                                                  \
  case axis:                                                                                                           \
    return static_cast<float>(state.field) / ((state.field < 0) ? min_value : max_value);

      // Y axes is inverted in XInput when compared to SDL.
      switch (key.data)
      {
        CHECK_AXIS(sThumbLX, AXIS_LEFTX, 32768, 32767);
        CHECK_AXIS(sThumbLY, AXIS_LEFTY, -32768, -32767);
        CHECK_AXIS(sThumbRX, AXIS_RIGHTX, 32768, 32767);
        CHECK_AXIS(sThumbRY, AXIS_RIGHTY, -32768, -32767);
        CHECK_AXIS(bLeftTrigger, AXIS_LEFTTRIGGER, 0, 255);
        CHECK_AXIS(bRightTrigger, AXIS_RIGHTTRIGGER, 0, 255);
      }
    }
    else
    {
      const float value = (cd.last_state.scp_extn.*s_scp_axis_fields[key.data]);

      // Y axes is inverted in XInput when compared to SDL.
      return ((key.data == AXIS_LEFTY || key.data == AXIS_RIGHTY) ? (value * -1.0f) : value);
    }
  }
  else if (key.source_subtype == InputSubclass::ControllerButton && key.data < NUM_BUTTONS)
  {
    if (!UseSCPExtn())
    {
      const XINPUT_GAMEPAD& state = cd.last_state.xinput.Gamepad;
      const u16 button_mask = s_button_masks[key.data];
      return BoolToFloat((state.wButtons & button_mask) != 0);
    }
    else
    {
      return (cd.last_state.scp_extn.*s_scp_button_fields[key.data]);
    }
  }

  return std::nullopt;
}

void XInputSource::UpdateMotorState(InputBindingKey key, float intensity)
{
  if (key.source_subtype != InputSubclass::ControllerMotor || key.source_index >= NUM_CONTROLLERS)
    return;

  ControllerData& cd = m_controllers[key.source_index];
  if (!cd.connected)
    return;

  const u16 i_intensity = static_cast<u16>(intensity * 65535.0f);
  if (key.data != 0)
    cd.last_vibration.wRightMotorSpeed = i_intensity;
  else
    cd.last_vibration.wLeftMotorSpeed = i_intensity;

  m_xinput_set_state(key.source_index, &cd.last_vibration);
}

void XInputSource::UpdateMotorState(InputBindingKey large_key, InputBindingKey small_key, float large_intensity,
                                    float small_intensity)
{
  if (large_key.source_index != small_key.source_index || large_key.source_subtype != InputSubclass::ControllerMotor ||
      small_key.source_subtype != InputSubclass::ControllerMotor)
  {
    // bonkers config where they're mapped to different controllers... who would do such a thing?
    UpdateMotorState(large_key, large_intensity);
    UpdateMotorState(small_key, small_intensity);
    return;
  }

  ControllerData& cd = m_controllers[large_key.source_index];
  if (!cd.connected)
    return;

  cd.last_vibration.wLeftMotorSpeed = static_cast<u16>(large_intensity * 65535.0f);
  cd.last_vibration.wRightMotorSpeed = static_cast<u16>(small_intensity * 65535.0f);
  m_xinput_set_state(large_key.source_index, &cd.last_vibration);
}

void XInputSource::UpdateLEDState(InputBindingKey key, float intensity)
{
  // not supported
}

std::unique_ptr<InputSource> InputSource::CreateXInputSource()
{
  return std::make_unique<XInputSource>();
}
