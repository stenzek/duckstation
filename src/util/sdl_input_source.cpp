// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "sdl_input_source.h"
#include "dyn_sdl.h"
#include "input_manager_private.h"

#include "core/settings.h"
#include "core/video_thread.h"

#include "util/translation.h"
#include "util/window_info.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/gsvector.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/threading.h"

#include "IconsPromptFont.h"
#include "fmt/format.h"

#include <cctype>
#include <cmath>
#include <mutex>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

LOG_CHANNEL(SDL);

const char* const SDLInputSource::EXTRA_CONFIG_SECTION = "SDLExtra";
const char* const SDLInputSource::HINTS_CONFIG_SECTION = "SDLHints";

static constexpr const char* CONTROLLER_DB_FILENAME = "gamecontrollerdb.txt";
static constexpr u32 MOTOR_INDEX_LARGE = 0;
static constexpr u32 MOTOR_INDEX_SMALL = 1;

namespace {

struct AxisInfo
{
  const char* name;
  const char* icon_negative;
  const char* icon_positive;
  GenericInputBinding generic_binding_negative;
  GenericInputBinding generic_binding_positive;
};

// clang-format off
static constexpr const std::array<AxisInfo, SDL_GAMEPAD_AXIS_COUNT> s_axis_info = {{
  {TRANSLATE_NOOP("SDLInputSource", "LeftX"), ICON_PF_LEFT_ANALOG_LEFT, ICON_PF_LEFT_ANALOG_RIGHT, GenericInputBinding::LeftStickLeft, GenericInputBinding::LeftStickRight}, // SDL_GAMEPAD_AXIS_LEFTX
  {TRANSLATE_NOOP("SDLInputSource", "LeftY"), ICON_PF_LEFT_ANALOG_UP, ICON_PF_LEFT_ANALOG_DOWN, GenericInputBinding::LeftStickUp, GenericInputBinding::LeftStickDown}, // SDL_GAMEPAD_AXIS_LEFTY
  {TRANSLATE_NOOP("SDLInputSource", "RightX"), ICON_PF_RIGHT_ANALOG_LEFT, ICON_PF_RIGHT_ANALOG_RIGHT, GenericInputBinding::RightStickLeft, GenericInputBinding::RightStickRight}, // SDL_GAMEPAD_AXIS_RIGHTX
  {TRANSLATE_NOOP("SDLInputSource", "RightY"), ICON_PF_RIGHT_ANALOG_UP, ICON_PF_RIGHT_ANALOG_DOWN, GenericInputBinding::RightStickUp, GenericInputBinding::RightStickDown}, // SDL_GAMEPAD_AXIS_RIGHTY
  {TRANSLATE_NOOP("SDLInputSource", "LeftTrigger"), nullptr, ICON_PF_LEFT_TRIGGER_LT, GenericInputBinding::Unknown, GenericInputBinding::L2}, // SDL_GAMEPAD_AXIS_LEFT_TRIGGER
  {TRANSLATE_NOOP("SDLInputSource", "RightTrigger"), nullptr, ICON_PF_RIGHT_TRIGGER_RT, GenericInputBinding::Unknown, GenericInputBinding::R2}, // SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
}};
static constexpr const std::array<AxisInfo, SDL_GAMEPAD_AXIS_COUNT> s_ps_axis_info = {{
  {TRANSLATE_NOOP("SDLInputSource", "LeftX"), ICON_PF_LEFT_ANALOG_LEFT, ICON_PF_LEFT_ANALOG_RIGHT, GenericInputBinding::LeftStickLeft, GenericInputBinding::LeftStickRight}, // SDL_GAMEPAD_AXIS_LEFTX
  {TRANSLATE_NOOP("SDLInputSource", "LeftY"), ICON_PF_LEFT_ANALOG_UP, ICON_PF_LEFT_ANALOG_DOWN, GenericInputBinding::LeftStickUp, GenericInputBinding::LeftStickDown}, // SDL_GAMEPAD_AXIS_LEFTY
  {TRANSLATE_NOOP("SDLInputSource", "RightX"), ICON_PF_RIGHT_ANALOG_LEFT, ICON_PF_RIGHT_ANALOG_RIGHT, GenericInputBinding::RightStickLeft, GenericInputBinding::RightStickRight}, // SDL_GAMEPAD_AXIS_RIGHTX
  {TRANSLATE_NOOP("SDLInputSource", "RightY"), ICON_PF_RIGHT_ANALOG_UP, ICON_PF_RIGHT_ANALOG_DOWN, GenericInputBinding::RightStickUp, GenericInputBinding::RightStickDown}, // SDL_GAMEPAD_AXIS_RIGHTY
  {TRANSLATE_NOOP("SDLInputSource", "L2"), nullptr, ICON_PF_LEFT_TRIGGER_L2, GenericInputBinding::Unknown, GenericInputBinding::L2}, // SDL_GAMEPAD_AXIS_LEFT_TRIGGER
  {TRANSLATE_NOOP("SDLInputSource", "R2"), nullptr, ICON_PF_RIGHT_TRIGGER_R2, GenericInputBinding::Unknown, GenericInputBinding::R2}, // SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
}};
// clang-format on

struct ButtonInfo
{
  const char* name;
  const char* icon;
  GenericInputBinding generic_binding;
};

// clang-format off
static constexpr const std::array<ButtonInfo, SDL_GAMEPAD_BUTTON_COUNT> s_button_info = {{
  {TRANSLATE_NOOP("SDLInputSource", "A"), ICON_PF_BUTTON_A, GenericInputBinding::Cross}, // SDL_GAMEPAD_BUTTON_SOUTH
  {TRANSLATE_NOOP("SDLInputSource", "B"), ICON_PF_BUTTON_B, GenericInputBinding::Circle}, // SDL_GAMEPAD_BUTTON_EAST
  {TRANSLATE_NOOP("SDLInputSource", "X"), ICON_PF_BUTTON_X, GenericInputBinding::Square}, // SDL_GAMEPAD_BUTTON_WEST
  {TRANSLATE_NOOP("SDLInputSource", "Y"), ICON_PF_BUTTON_Y, GenericInputBinding::Triangle}, // SDL_GAMEPAD_BUTTON_NORTH
  {TRANSLATE_NOOP("SDLInputSource", "Back"), ICON_PF_SHARE_CAPTURE, GenericInputBinding::Select}, // SDL_GAMEPAD_BUTTON_BACK
  {TRANSLATE_NOOP("SDLInputSource", "Guide"), ICON_PF_XBOX, GenericInputBinding::System}, // SDL_GAMEPAD_BUTTON_GUIDE
  {TRANSLATE_NOOP("SDLInputSource", "Start"), ICON_PF_BURGER_MENU, GenericInputBinding::Start}, // SDL_GAMEPAD_BUTTON_START
  {TRANSLATE_NOOP("SDLInputSource", "LeftStick"), ICON_PF_LEFT_ANALOG_CLICK, GenericInputBinding::L3}, // SDL_GAMEPAD_BUTTON_LEFT_STICK
  {TRANSLATE_NOOP("SDLInputSource", "RightStick"), ICON_PF_RIGHT_ANALOG_CLICK, GenericInputBinding::R3}, // SDL_GAMEPAD_BUTTON_RIGHT_STICK
  {TRANSLATE_NOOP("SDLInputSource", "LeftShoulder"), ICON_PF_LEFT_SHOULDER_LB, GenericInputBinding::L1}, // SDL_GAMEPAD_BUTTON_LEFT_SHOULDER
  {TRANSLATE_NOOP("SDLInputSource", "RightShoulder"), ICON_PF_RIGHT_SHOULDER_RB, GenericInputBinding::R1}, // SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER
  {TRANSLATE_NOOP("SDLInputSource", "DPadUp"), ICON_PF_XBOX_DPAD_UP, GenericInputBinding::DPadUp}, // SDL_GAMEPAD_BUTTON_DPAD_UP
  {TRANSLATE_NOOP("SDLInputSource", "DPadDown"), ICON_PF_XBOX_DPAD_DOWN, GenericInputBinding::DPadDown}, // SDL_GAMEPAD_BUTTON_DPAD_DOWN
  {TRANSLATE_NOOP("SDLInputSource", "DPadLeft"), ICON_PF_XBOX_DPAD_LEFT, GenericInputBinding::DPadLeft}, // SDL_GAMEPAD_BUTTON_DPAD_LEFT
  {TRANSLATE_NOOP("SDLInputSource", "DPadRight"), ICON_PF_XBOX_DPAD_RIGHT, GenericInputBinding::DPadRight}, // SDL_GAMEPAD_BUTTON_DPAD_RIGHT
  {TRANSLATE_NOOP("SDLInputSource", "Misc1"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC1
  {TRANSLATE_NOOP("SDLInputSource", "RightPaddle1"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1
  {TRANSLATE_NOOP("SDLInputSource", "LeftPaddle1"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_LEFT_PADDLE1
  {TRANSLATE_NOOP("SDLInputSource", "RightPaddle2"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2
  {TRANSLATE_NOOP("SDLInputSource", "LeftPaddle2"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_LEFT_PADDLE2
  {TRANSLATE_NOOP("SDLInputSource", "Touchpad"), ICON_PF_DUALSHOCK_TOUCHPAD, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_TOUCHPAD
  {TRANSLATE_NOOP("SDLInputSource", "Misc2"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC2
  {TRANSLATE_NOOP("SDLInputSource", "Misc3"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC3
  {TRANSLATE_NOOP("SDLInputSource", "Misc4"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC4
  {TRANSLATE_NOOP("SDLInputSource", "Misc5"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC5
  {TRANSLATE_NOOP("SDLInputSource", "Misc6"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC6
}};

static constexpr const std::array<ButtonInfo, SDL_GAMEPAD_BUTTON_COUNT> s_ps_button_info = {{
  {TRANSLATE_NOOP("SDLInputSource", "Cross"), ICON_PF_BUTTON_CROSS, GenericInputBinding::Cross}, // SDL_GAMEPAD_BUTTON_SOUTH
  {TRANSLATE_NOOP("SDLInputSource", "Circle"), ICON_PF_BUTTON_CIRCLE, GenericInputBinding::Circle}, // SDL_GAMEPAD_BUTTON_EAST
  {TRANSLATE_NOOP("SDLInputSource", "Square"), ICON_PF_BUTTON_SQUARE, GenericInputBinding::Square}, // SDL_GAMEPAD_BUTTON_WEST
  {TRANSLATE_NOOP("SDLInputSource", "Triangle"), ICON_PF_BUTTON_TRIANGLE, GenericInputBinding::Triangle}, // SDL_GAMEPAD_BUTTON_NORTH
  {TRANSLATE_NOOP("SDLInputSource", "Create"), ICON_PF_DUALSHOCK_SHARE, GenericInputBinding::Select}, // SDL_GAMEPAD_BUTTON_BACK
  {TRANSLATE_NOOP("SDLInputSource", "PS"), ICON_PF_PLAYSTATION, GenericInputBinding::System}, // SDL_GAMEPAD_BUTTON_GUIDE
  {TRANSLATE_NOOP("SDLInputSource", "Options"), ICON_PF_DUALSHOCK_OPTIONS, GenericInputBinding::Start}, // SDL_GAMEPAD_BUTTON_START
  {TRANSLATE_NOOP("SDLInputSource", "L3"), ICON_PF_LEFT_ANALOG_CLICK, GenericInputBinding::L3}, // SDL_GAMEPAD_BUTTON_LEFT_STICK
  {TRANSLATE_NOOP("SDLInputSource", "R3"), ICON_PF_RIGHT_ANALOG_CLICK, GenericInputBinding::R3}, // SDL_GAMEPAD_BUTTON_RIGHT_STICK
  {TRANSLATE_NOOP("SDLInputSource", "L1"), ICON_PF_LEFT_SHOULDER_L1, GenericInputBinding::L1}, // SDL_GAMEPAD_BUTTON_LEFT_SHOULDER
  {TRANSLATE_NOOP("SDLInputSource", "R1"), ICON_PF_RIGHT_SHOULDER_R1, GenericInputBinding::R1}, // SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER
  {TRANSLATE_NOOP("SDLInputSource", "DPadUp"), ICON_PF_DPAD_UP, GenericInputBinding::DPadUp}, // SDL_GAMEPAD_BUTTON_DPAD_UP
  {TRANSLATE_NOOP("SDLInputSource", "DPadDown"), ICON_PF_DPAD_DOWN, GenericInputBinding::DPadDown}, // SDL_GAMEPAD_BUTTON_DPAD_DOWN
  {TRANSLATE_NOOP("SDLInputSource", "DPadLeft"), ICON_PF_DPAD_LEFT, GenericInputBinding::DPadLeft}, // SDL_GAMEPAD_BUTTON_DPAD_LEFT
  {TRANSLATE_NOOP("SDLInputSource", "DPadRight"), ICON_PF_DPAD_RIGHT, GenericInputBinding::DPadRight}, // SDL_GAMEPAD_BUTTON_DPAD_RIGHT
  {TRANSLATE_NOOP("SDLInputSource", "Misc1"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC1
  {TRANSLATE_NOOP("SDLInputSource", "RightPaddle1"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1
  {TRANSLATE_NOOP("SDLInputSource", "LeftPaddle1"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_LEFT_PADDLE1
  {TRANSLATE_NOOP("SDLInputSource", "RightPaddle2"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2
  {TRANSLATE_NOOP("SDLInputSource", "LeftPaddle2"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_LEFT_PADDLE2
  {TRANSLATE_NOOP("SDLInputSource", "Touchpad"), ICON_PF_DUALSHOCK_TOUCHPAD, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_TOUCHPAD
  {TRANSLATE_NOOP("SDLInputSource", "Misc2"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC2
  {TRANSLATE_NOOP("SDLInputSource", "Misc3"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC3
  {TRANSLATE_NOOP("SDLInputSource", "Misc4"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC4
  {TRANSLATE_NOOP("SDLInputSource", "Misc5"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC5
  {TRANSLATE_NOOP("SDLInputSource", "Misc6"), nullptr, GenericInputBinding::Unknown}, // SDL_GAMEPAD_BUTTON_MISC6
}};
// clang-format on

} // namespace

static constexpr std::array<const char*, 4> s_sdl_hat_direction_names = {{
  // clang-format off
  TRANSLATE_NOOP("SDLInputSource", "North"),
  TRANSLATE_NOOP("SDLInputSource", "East"),
  TRANSLATE_NOOP("SDLInputSource", "South"),
  TRANSLATE_NOOP("SDLInputSource", "West"),
  // clang-format on
}};

static constexpr std::array<std::array<u32, 2>, 4> s_sdl_default_led_colors = {{
  {0x000070, 0x0000ff}, // SDL-0
  {0x700000, 0xff0000}, // SDL-1
  {0x007000, 0x00ff00}, // SDL-2
  {0xffff00, 0x707000}, // SDL-3
}};

static constexpr std::array<const char*, 2> s_sdl_sensor_names = {{
  TRANSLATE_NOOP("SDLInputSource", "Turn"), // Tilt left/right (roll)
  TRANSLATE_NOOP("SDLInputSource", "Tilt"), // Tilt forward/back (pitch)
}};

static constexpr const std::array s_sdl_gamepad_type_names = {
  "SDL_GAMEPAD_TYPE_UNKNOWN",
  "SDL_GAMEPAD_TYPE_STANDARD",
  "SDL_GAMEPAD_TYPE_XBOX360",
  "SDL_GAMEPAD_TYPE_XBOXONE",
  "SDL_GAMEPAD_TYPE_PS3",
  "SDL_GAMEPAD_TYPE_PS4",
  "SDL_GAMEPAD_TYPE_PS5",
  "SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO",
  "SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT",
  "SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT",
  "SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR",
  "SDL_GAMEPAD_TYPE_GAMECUBE",
  "SDL_GAMEPAD_TYPE_STEAM",
};
static_assert(s_sdl_gamepad_type_names.size() == SDL_GAMEPAD_TYPE_COUNT);

#ifdef _WIN32
static constexpr bool SDL_DEFAULT_XBOX_HIDAPI = false;
#else
static constexpr bool SDL_DEFAULT_XBOX_HIDAPI = true;
#endif

static constexpr const InputSettingInfo s_sdl_advanced_settings_info[] = {
  {InputSettingInfo::Type::Boolean, "SDLJoystickXboxHIDAPI",
   TRANSLATE_NOOP("SDLInputSource", "Enable XBox HIDAPI Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Enables the HIDAPI driver for XBox controllers."),
   SDL_DEFAULT_XBOX_HIDAPI ? "true" : "false", nullptr, nullptr, nullptr, nullptr, nullptr, 0.0f},
#if defined(_WIN32)
  {InputSettingInfo::Type::Boolean, "SDLJoystickRawInput", TRANSLATE_NOOP("SDLInputSource", "Enable Raw Input Drivers"),
   TRANSLATE_NOOP("SDLInputSource",
                  "Enables raw input joystick drivers which can improve handling of XInput-capable devices."),
   "false", nullptr, nullptr, nullptr, nullptr, nullptr, 0.0f},
  {InputSettingInfo::Type::Boolean, "SDLJoystickDirectInput",
   TRANSLATE_NOOP("SDLInputSource", "Enable DirectInput Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Enables compatibility with DirectInput controllers."), "true", nullptr, nullptr,
   nullptr, nullptr, nullptr, 0.0f},
  {InputSettingInfo::Type::Boolean, "SDLJoystickXInput", TRANSLATE_NOOP("SDLInputSource", "Enable XInput Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Enables compatibility with XInput controllers."), "true", nullptr, nullptr,
   nullptr, nullptr, nullptr, 0.0f},
  {InputSettingInfo::Type::Boolean, "SDLJoystickWGI", TRANSLATE_NOOP("SDLInputSource", "Enable WGI Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Enables compatibility with Windows.Gaming.Input controllers."), "false", nullptr,
   nullptr, nullptr, nullptr, nullptr, 0.0f},
  {InputSettingInfo::Type::Boolean, "SDLJoystickGameInput", TRANSLATE_NOOP("SDLInputSource", "Enable GameInput Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Enables compatibility with GameInput controllers."), "false", nullptr, nullptr,
   nullptr, nullptr, nullptr, 0.0f},
#elif defined(__APPLE__)
  {InputSettingInfo::Type::Boolean, "SDLIOKitDriver", TRANSLATE_NOOP("SDLInputSource", "Enable IOKit Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Allows the use of IOKit for controller handling."), "true", nullptr, nullptr,
   nullptr, nullptr, nullptr, 0.0f},
  {InputSettingInfo::Type::Boolean, "SDLMFIDriver", TRANSLATE_NOOP("SDLInputSource", "Enable MFI Driver"),
   TRANSLATE_NOOP("SDLInputSource", "Allows the use of GCController/MFI for controller handling."), "true", nullptr,
   nullptr, nullptr, nullptr, nullptr, 0.0f},
#else
  {InputSettingInfo::Type::Boolean, "SDLJoystickLinuxDigitalHats",
   TRANSLATE_NOOP("SDLInputSource", "Force Digital Hat Inputs"),
   TRANSLATE_NOOP("SDLInputSource", "Forces joysticks to always treat 'hat' axis inputs (ABS_HAT0X - ABS_HAT3Y) as "
                                    "8-way digital hats without checking whether they may be analog."),
   "false", nullptr, nullptr, nullptr, nullptr, nullptr, 0.0f},
#endif
};

static bool IsPSControllerType(u8 type)
{
  return (type >= SDL_GAMEPAD_TYPE_PS3 && type <= SDL_GAMEPAD_TYPE_PS5);
}

static std::optional<InputManager::GamepadButtonType> GetGamepadButtonType(u8 type)
{
  switch (static_cast<SDL_GamepadType>(type))
  {
    case SDL_GAMEPAD_TYPE_XBOX360:
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return InputManager::GamepadButtonType::Xbox;

    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
      return InputManager::GamepadButtonType::PlayStation;

    default:
      return InputManager::GamepadButtonType::Unknown;
  }
}

static const AxisInfo& GetAxisInfo(u8 type, u32 axis)
{
  DebugAssert(type < SDL_GAMEPAD_TYPE_COUNT && axis < SDL_GAMEPAD_AXIS_COUNT);
  return IsPSControllerType(type) ? s_ps_axis_info[axis] : s_axis_info[axis];
}

static std::string_view GetButtonLabel(u8 type, u32 button)
{
  const SDL_GamepadButtonLabel label = g_dyn_sdl.SDL_GetGamepadButtonLabelForType(
    static_cast<SDL_GamepadType>(type), static_cast<SDL_GamepadButton>(button));

  static constexpr const std::array lut = {
    static_cast<const char*>(nullptr),            // SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN
    TRANSLATE_NOOP("SDLInputSource", "A"),        // SDL_GAMEPAD_BUTTON_LABEL_A
    TRANSLATE_NOOP("SDLInputSource", "B"),        // SDL_GAMEPAD_BUTTON_LABEL_B
    TRANSLATE_NOOP("SDLInputSource", "X"),        // SDL_GAMEPAD_BUTTON_LABEL_X
    TRANSLATE_NOOP("SDLInputSource", "Y"),        // SDL_GAMEPAD_BUTTON_LABEL_Y
    TRANSLATE_NOOP("SDLInputSource", "Cross"),    // SDL_GAMEPAD_BUTTON_LABEL_CROSS
    TRANSLATE_NOOP("SDLInputSource", "Circle"),   // SDL_GAMEPAD_BUTTON_LABEL_CIRCLE
    TRANSLATE_NOOP("SDLInputSource", "Square"),   // SDL_GAMEPAD_BUTTON_LABEL_SQUARE
    TRANSLATE_NOOP("SDLInputSource", "Triangle"), // SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE
  };

  const char* str = (static_cast<u32>(label) < lut.size()) ? lut[static_cast<u32>(label)] : nullptr;
  if (!str)
    str = IsPSControllerType(type) ? s_ps_button_info[button].name : s_button_info[button].name;

  return Host::TranslateToStringView("SDLInputSource", str);
}

static const char* GetButtonIcon(u8 type, u32 button)
{
  const SDL_GamepadButtonLabel label = g_dyn_sdl.SDL_GetGamepadButtonLabelForType(
    static_cast<SDL_GamepadType>(type), static_cast<SDL_GamepadButton>(button));

  static constexpr const std::array lut = {
    static_cast<const char*>(nullptr), // SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN
    ICON_PF_BUTTON_A,                  // SDL_GAMEPAD_BUTTON_LABEL_A
    ICON_PF_BUTTON_B,                  // SDL_GAMEPAD_BUTTON_LABEL_B
    ICON_PF_BUTTON_X,                  // SDL_GAMEPAD_BUTTON_LABEL_X
    ICON_PF_BUTTON_Y,                  // SDL_GAMEPAD_BUTTON_LABEL_Y
    ICON_PF_BUTTON_CROSS,              // SDL_GAMEPAD_BUTTON_LABEL_CROSS
    ICON_PF_BUTTON_CIRCLE,             // SDL_GAMEPAD_BUTTON_LABEL_CIRCLE
    ICON_PF_BUTTON_SQUARE,             // SDL_GAMEPAD_BUTTON_LABEL_SQUARE
    ICON_PF_BUTTON_TRIANGLE,           // SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE
  };

  const char* str = (static_cast<u32>(label) < lut.size()) ? lut[static_cast<u32>(label)] : nullptr;
  if (!str)
    str = IsPSControllerType(type) ? s_ps_button_info[button].icon : s_button_info[button].icon;

  return str;
}

static bool IsDecimalString(std::string_view str)
{
  return !str.empty() && std::ranges::all_of(str, [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)); });
}

static bool IsSDLDeviceIdentifier(std::string_view device)
{
  return device.starts_with("SDL-");
}

static std::string GetPersistentIdentifier(SDL_Joystick* joystick, const SDL_GUID& joystick_guid, const char* guid)
{
  if (const char* serial = g_dyn_sdl.SDL_GetJoystickSerial(joystick); serial && serial[0] != '\0')
  {
    // Serials can contain any byte. If it does contain something not displayable/savable, hex-encode them.
    // Otherwise, save the serial as-is. e.g. dualshock/dualsense serials are mac address-like.
    const size_t serial_length = std::strlen(serial);
    if (std::all_of(serial, serial + serial_length, [](char ch) {
          return ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || (ch == '-'));
        }))
    {
      return fmt::format("{}-{}", guid, std::string_view(serial, serial_length));
    }
    else
    {
      return fmt::format("SB-{}-{}", guid, StringUtil::EncodeHex(serial, serial_length));
    }
  }

#ifdef _WIN32
  const char* path_ptr = g_dyn_sdl.SDL_GetJoystickPath(joystick);
  if (!path_ptr || path_ptr[0] == '\0')
    return {};

  // SDL doesn't expose the owning joystick backend. GameInput tags the internal GUID with 'g' and uses the
  // 32-byte APP_LOCAL_DEVICE_ID, hex encoded, as its path.
  const std::string_view path(path_ptr);
  if (joystick_guid.data[14] == 'g')
  {
    const std::optional<std::vector<u8>> app_local_device_id = StringUtil::DecodeHex(path);
    if (app_local_device_id.has_value() && app_local_device_id->size() == 32)
      return fmt::format("GameInput-{}", StringUtil::EncodeHex<u8>(app_local_device_id.value()));
  }
#endif

  return {};
}

SDLInputSource::SDLInputSource() = default;

SDLInputSource::~SDLInputSource()
{
  Assert(m_controllers.empty());
}

bool SDLInputSource::Initialize(const SettingsInterface& si, std::unique_lock<Threading::Mutex>& settings_lock)
{
  if (Error error; !g_dyn_sdl.Open(&error))
  {
    ERROR_LOG("Failed to load SDL: {}", error.GetDescription());
    return false;
  }

  LoadSettings(si);
  settings_lock.unlock();
  SetHints();
  bool result = InitializeSubsystem();
  settings_lock.lock();
  return result;
}

void SDLInputSource::UpdateSettings(const SettingsInterface& si, std::unique_lock<Threading::Mutex>& settings_lock)
{
  const u16 old_advanced_options_bits = m_advanced_options_bits;

  LoadSettings(si);

  if (m_advanced_options_bits != old_advanced_options_bits)
  {
    settings_lock.unlock();
    ShutdownSubsystem();
    SetHints();
    InitializeSubsystem();
    settings_lock.lock();
  }
}

bool SDLInputSource::ReloadDevices()
{
  // We'll get a GC added/removed event here.
  return PollEvents();
}

void SDLInputSource::Shutdown()
{
  ShutdownSubsystem();
}

void SDLInputSource::LoadSettings(const SettingsInterface& si)
{
  for (u32 i = 0; i < MAX_LED_COLORS; i++)
  {
    bool changed = false;
    for (u32 active = 0; active < 2; active++)
    {
      const u32 color = GetRGBForPlayerId(si, i, active != 0);
      changed = (changed || m_led_colors[i][active] != color);
      m_led_colors[i][active] = color;
    }

    if (changed)
    {
      const auto it = GetControllerDataForPlayerId(i);
      if (it != m_controllers.end() && it->gamepad && it->has_led)
        SetControllerRGBLED(it->gamepad, it->has_rgb_led, m_led_colors[i], it->rgb_led_intensity);
    }
  }

  // We need to hold the write lock when changing the persistent-device-identifiers setting, because
  // changing the value changes what gets returned by ConvertKeyToString().
  if (const bool use_persistent_device_identifiers =
        si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLUsePersistentDeviceIdentifiers", true);
      use_persistent_device_identifiers != m_use_persistent_device_identifiers)
  {
    const auto lock = InputManager::GetSourcesWriteLock();
    m_use_persistent_device_identifiers = use_persistent_device_identifiers;
  }
  m_controller_enhanced_mode =
    si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLControllerEnhancedMode", false);
  m_controller_ps5_player_led = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLPS5PlayerLED", false);
  m_controller_touchpad_as_pointer =
    si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLTouchpadAsPointer", false);
  m_sdl_hints = si.GetKeyValueList(HINTS_CONFIG_SECTION);

  m_joystick_xbox_hidapi =
    si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickXboxHIDAPI", SDL_DEFAULT_XBOX_HIDAPI);
#if defined(_WIN32)
  m_joystick_rawinput = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickRawInput", false);
  m_joystick_directinput = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickDirectInput", true);
  m_joystick_xinput = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickXInput", true);
  m_joystick_wgi = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickWGI", false);
  m_joystick_gameinput = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickGameInput", false);
#elif defined(__APPLE__)
  m_enable_iokit_driver = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLIOKitDriver", true);
  m_enable_mfi_driver = si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLMFIDriver", true);
#else
  m_joystick_force_hat_input =
    si.GetBoolValue(InputManager::SOURCES_CONFIG_SECTION, "SDLJoystickLinuxDigitalHats", false);
#endif
}

void InputSource::CopySDLSourceSettings(SettingsInterface* dest_si, const SettingsInterface& src_si)
{
  for (u32 i = 0; i < SDLInputSource::MAX_LED_COLORS; i++)
    dest_si->CopyStringValue(src_si, SDLInputSource::EXTRA_CONFIG_SECTION,
                             TinyString::from_format("Player{}LED", i).c_str());

  dest_si->CopyBoolValue(src_si, InputManager::SOURCES_CONFIG_SECTION, "SDLUsePersistentDeviceIdentifiers");
  dest_si->CopyBoolValue(src_si, InputManager::SOURCES_CONFIG_SECTION, "SDLControllerEnhancedMode");
  dest_si->CopyBoolValue(src_si, InputManager::SOURCES_CONFIG_SECTION, "SDLPS5PlayerLED");
  dest_si->CopyBoolValue(src_si, InputManager::SOURCES_CONFIG_SECTION, "SDLTouchpadAsPointer");
  dest_si->CopySection(src_si, SDLInputSource::HINTS_CONFIG_SECTION);

  for (const InputSettingInfo& si : s_sdl_advanced_settings_info)
    si.CopyValue(dest_si, src_si, InputManager::SOURCES_CONFIG_SECTION);
}

u32 SDLInputSource::GetRGBForPlayerId(const SettingsInterface& si, u32 player_id, bool active)
{
  return ParseRGBForPlayerId(si.GetStringValue(EXTRA_CONFIG_SECTION, TinyString::from_format("Player{}{}LED", player_id,
                                                                                             active ? "Active" : "")),
                             player_id, active);
}

u32 SDLInputSource::ParseRGBForPlayerId(std::string_view str, u32 player_id, bool active)
{
  if (player_id >= MAX_LED_COLORS)
    return 0;

  return StringUtil::FromCharsExact<u32>(str, 16).value_or(s_sdl_default_led_colors[player_id][BoolToUInt32(active)]);
}

static bool IsPS5Controller(SDL_Gamepad* gp)
{
  // https://github.com/libsdl-org/SDL/blob/4b93e7488f10f5d713cb12ef04deb2bec4c55481/src/joystick/controller_list.h#L153,L154
  static constexpr const std::pair<u16, u16> supported_controllers[] = {
    {static_cast<u16>(0x054c), static_cast<u16>(0x0ce6)}, // Sony DualSense Controller
    {static_cast<u16>(0x054c), static_cast<u16>(0x0df2)}  // Sony DualSense Edge Controller
  };
  const u16 gamepad_vendor = g_dyn_sdl.SDL_GetGamepadVendor(gp);
  const u16 gamepad_product = g_dyn_sdl.SDL_GetGamepadProduct(gp);

  bool supported = false;
  for (auto& supported_controller : supported_controllers)
  {
    supported |= (supported_controller.first == gamepad_vendor && supported_controller.second == gamepad_product);
    if (supported)
      break;
  }

  return supported;
}

void SDLInputSource::UpdateLEDState(InputBindingKey key, float intensity)
{
  DebugAssert(key.source_type == InputSourceType::SDL && key.source_subtype == InputSubclass::ControllerLED);

  auto it = GetControllerDataForPlayerId(key.source_index);
  if (it == m_controllers.end())
    return;

  if (key.data == 0)
  {
    // RGB LED
    if (!it->has_led || it->rgb_led_intensity == intensity)
      return;

    it->rgb_led_intensity = intensity;
    SetControllerRGBLED(it->gamepad, it->has_rgb_led, m_led_colors[std::min(key.source_index, MAX_LED_COLORS)],
                        intensity);
  }
  else if (key.data == 1)
  {
    // Mode LED
    const bool mode_led_enabled = (intensity > 0.0f);
    if (!it->has_mode_led || it->mode_led_state == mode_led_enabled)
      return;

    it->mode_led_state = mode_led_enabled;
    SetControllerMicMuteLED(it->gamepad, mode_led_enabled);
  }
}

void SDLInputSource::SetControllerRGBLED(SDL_Gamepad* gp, bool has_rgb_led, const std::array<u32, 2>& colors,
                                         float intensity)
{
  if (has_rgb_led)
  {
    const GSVector4 c0 = GSVector4::rgba32(colors[0]);
    const GSVector4 c1 = GSVector4::rgba32(colors[1]);
    const GSVector4 c = c0 + (c1 - c0) * GSVector4(intensity);
    const u32 color = c.rgba32();

    g_dyn_sdl.SDL_SetGamepadLED(gp, (color >> 16) & 0xff, (color >> 8) & 0xff, color & 0xff);
  }
  else
  {
    const u8 color = static_cast<u8>(std::clamp(static_cast<int>(std::round(255.0f * intensity)), 0, 255));
    g_dyn_sdl.SDL_SetGamepadLED(gp, color, color, color);
  }
}

void SDLInputSource::SetControllerMicMuteLED(SDL_Gamepad* gp, bool enabled)
{
  // https://github.com/libsdl-org/SDL/blob/1aba421bd301fa663e5bc83dc8af97caf6a6968a/src/joystick/hidapi/SDL_hidapi_ps5.c#L169
  typedef struct
  {
    Uint8 ucEnableBits1;              // 0
    Uint8 ucEnableBits2;              // 1
    Uint8 ucRumbleRight;              // 2
    Uint8 ucRumbleLeft;               // 3
    Uint8 ucHeadphoneVolume;          // 4
    Uint8 ucSpeakerVolume;            // 5
    Uint8 ucMicrophoneVolume;         // 6
    Uint8 ucAudioEnableBits;          // 7
    Uint8 ucMicLightMode;             // 8
    Uint8 ucAudioMuteBits;            // 9
    Uint8 rgucRightTriggerEffect[11]; // 10
    Uint8 rgucLeftTriggerEffect[11];  // 21
    Uint8 rgucUnknown1[6];            // 32
    Uint8 ucEnableBits3;              // 38
    Uint8 rgucUnknown2[2];            // 39
    Uint8 ucLedAnim;                  // 41
    Uint8 ucLedBrightness;            // 42
    Uint8 ucPadLights;                // 43
    Uint8 ucLedRed;                   // 44
    Uint8 ucLedGreen;                 // 45
    Uint8 ucLedBlue;                  // 46
  } DS5EffectsState_t;

  DS5EffectsState_t effects;
  SDL_zero(effects);

  // https://github.com/libsdl-org/SDL/blob/1aba421bd301fa663e5bc83dc8af97caf6a6968a/src/joystick/hidapi/SDL_hidapi_ps5.c#749
  effects.ucEnableBits2 |= 0x01; // 0x00: Block Mute LED, 0x01: Allow Mute LED
  effects.ucMicLightMode =
    static_cast<Uint8>(enabled); // 0x00: Disable Mute LED, 0x01: Enable Mute LED, 0x02: Enable Mute LED (Pulsing)

  if (!g_dyn_sdl.SDL_SendGamepadEffect(gp, &effects, sizeof(effects)))
    ERROR_LOG("Failed to set mic mute LED to {}: {}", enabled, g_dyn_sdl.SDL_GetError());
}

std::span<const InputSettingInfo> SDLInputSource::GetAdvancedSettingsInfo()
{
  return s_sdl_advanced_settings_info;
}

void SDLInputSource::SetHints()
{
  if (const std::string upath = Path::Combine(EmuFolders::DataRoot, CONTROLLER_DB_FILENAME);
      FileSystem::FileExists(upath.c_str()))
  {
    INFO_LOG("Using Controller DB from user directory: '{}'", upath);
    g_dyn_sdl.SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE, upath.c_str());
  }
  else if (const std::string rpath = EmuFolders::GetOverridableResourcePath(CONTROLLER_DB_FILENAME);
           FileSystem::FileExists(rpath.c_str()))
  {
    INFO_LOG("Using Controller DB from resources.");
    g_dyn_sdl.SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE, rpath.c_str());
  }
  else
  {
    ERROR_LOG("Controller DB not found, it should be named '{}'", CONTROLLER_DB_FILENAME);
  }

  INFO_LOG("Enhanced controller reports are {}.", m_controller_enhanced_mode ? "enabled" : "disabled");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, m_controller_enhanced_mode ? "auto" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, m_controller_ps5_player_led ? "1" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, "1");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");

  INFO_LOG("XBox HIDAPI is {}.", m_joystick_xbox_hidapi ? "enabled" : "disabled");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, m_joystick_xbox_hidapi ? "1" : "0");

#if defined(_WIN32)
  INFO_LOG("RawInput is {}, DirectInput is {}, XInput is {}, WGI is {}, GameInput is {}.",
           m_joystick_rawinput ? "enabled" : "disabled", m_joystick_directinput ? "enabled" : "disabled",
           m_joystick_xinput ? "enabled" : "disabled", m_joystick_wgi ? "enabled" : "disabled",
           m_joystick_gameinput ? "enabled" : "disabled");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, m_joystick_rawinput ? "1" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, m_joystick_directinput ? "1" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_XINPUT_ENABLED, m_joystick_xinput ? "1" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_WGI, m_joystick_wgi ? "1" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_GAMEINPUT, m_joystick_gameinput ? "1" : "0");
#elif defined(__APPLE__)
  INFO_LOG("IOKit is {}, MFI is {}.", m_enable_iokit_driver ? "enabled" : "disabled",
           m_enable_mfi_driver ? "enabled" : "disabled");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_IOKIT, m_enable_iokit_driver ? "1" : "0");
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_MFI, m_enable_mfi_driver ? "1" : "0");
#else
  g_dyn_sdl.SDL_SetHint(SDL_HINT_JOYSTICK_LINUX_DIGITAL_HATS, m_joystick_force_hat_input ? "1" : "0");
#endif

  for (const std::pair<std::string, std::string>& hint : m_sdl_hints)
    g_dyn_sdl.SDL_SetHint(hint.first.c_str(), hint.second.c_str());
}

bool SDLInputSource::InitializeSubsystem()
{
  if (Error error; !g_dyn_sdl.InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD | SDL_INIT_HAPTIC, &error))
  {
    ERROR_LOG(error.GetDescription());
    return false;
  }

  // we should open the controllers as the connected events come in, so no need to do any more here
  int mapping_count = 0;
  g_dyn_sdl.SDL_free(g_dyn_sdl.SDL_GetGamepadMappings(&mapping_count));
  INFO_LOG("{} controller mappings are loaded.", mapping_count);

  // poll once to get the connected events for stuff that is already ready
  PollEvents();

  return true;
}

void SDLInputSource::ShutdownSubsystem()
{
  while (!m_controllers.empty())
    CloseDevice(m_controllers.begin()->joystick_id);

  g_dyn_sdl.QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD | SDL_INIT_HAPTIC);
}

InputManager::DeviceList SDLInputSource::EnumerateDevices()
{
  InputManager::DeviceList ret;

  for (const ControllerData& cd : m_controllers)
  {
    std::string id = fmt::format("SDL-{}", cd.player_id);

    const InputBindingKey key = MakeGenericControllerDeviceKey(InputSourceType::SDL, cd.player_id);
    const char* name =
      cd.gamepad ? g_dyn_sdl.SDL_GetGamepadName(cd.gamepad) : g_dyn_sdl.SDL_GetJoystickName(cd.joystick);
    if (name)
      ret.emplace_back(key, std::move(id), name);
    else
      ret.emplace_back(key, std::move(id), "Unknown Device");
  }

  return ret;
}

bool SDLInputSource::ContainsDevice(std::string_view device) const
{
  return IsSDLDeviceIdentifier(device);
}

std::optional<InputBindingKey> SDLInputSource::ParseKeyString(std::string_view device, std::string_view binding)
{
  if (!IsSDLDeviceIdentifier(device) || binding.empty())
    return std::nullopt;

  std::optional<int> player_id;
  const std::string_view identifier = device.substr(4);
  if (IsDecimalString(identifier))
  {
    player_id = StringUtil::FromChars<int>(identifier);
  }
  else
  {
    const auto it = ResolveDevice(device);
    if (it != m_controllers.end())
      player_id = it->player_id;
  }
  if (!player_id.has_value())
    return std::nullopt;

  InputBindingKey key = {};
  key.source_type = InputSourceType::SDL;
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
  else if (binding.ends_with("Haptic"))
  {
    key.source_subtype = InputSubclass::ControllerHaptic;
    key.data = 0;
    return key;
  }
  else if (binding[0] == '+' || binding[0] == '-')
  {
    // likely an axis
    std::string_view axis_name(binding.substr(1));

    key.modifier = (binding[0] == '-') ? InputModifier::Negate : InputModifier::None;

    if (axis_name.starts_with("Axis"))
    {
      std::string_view end;
      if (auto value = StringUtil::FromChars<u32>(axis_name.substr(4), 10, &end))
      {
        key.source_subtype = InputSubclass::ControllerAxis;
        key.data = *value + static_cast<u32>(s_axis_info.size());
        key.modifier = (binding[0] == '-') ? InputModifier::Negate : InputModifier::None;
        key.invert = (end == "~");
        return key;
      }
    }

    if (!axis_name.empty() && axis_name.back() == '~')
    {
      axis_name = axis_name.substr(0, axis_name.size() - 1);
      key.invert = true;
    }

    for (u32 i = 0; i < static_cast<u32>(s_axis_info.size()); i++)
    {
      if (axis_name == s_axis_info[i].name)
      {
        // found an axis!
        key.source_subtype = InputSubclass::ControllerAxis;
        key.data = i;
        return key;
      }
    }

    for (u32 i = 0; i < static_cast<u32>(std::size(s_sdl_sensor_names)); i++)
    {
      if (axis_name == s_sdl_sensor_names[i])
      {
        key.source_subtype = InputSubclass::ControllerSensor;
        key.data = i;
        return key;
      }
    }
  }
  else if (binding.starts_with("FullAxis"))
  {
    std::string_view end;
    if (auto value = StringUtil::FromChars<u32>(binding.substr(8), 10, &end))
    {
      key.source_subtype = InputSubclass::ControllerAxis;
      key.data = *value + static_cast<u32>(s_axis_info.size());
      key.modifier = InputModifier::FullAxis;
      key.invert = (end == "~");
      return key;
    }
  }
  else if (binding.starts_with("Hat"))
  {
    std::string_view hat_dir;
    if (auto value = StringUtil::FromChars<u32>(binding.substr(3), 10, &hat_dir); value.has_value() && !hat_dir.empty())
    {
      for (u8 dir = 0; dir < static_cast<u8>(std::size(s_sdl_hat_direction_names)); dir++)
      {
        if (hat_dir == s_sdl_hat_direction_names[dir])
        {
          key.source_subtype = InputSubclass::ControllerHat;
          key.data = value.value() * static_cast<u32>(std::size(s_sdl_hat_direction_names)) + dir;
          return key;
        }
      }
    }
  }
  else if (binding.ends_with("LED"))
  {
    key.source_subtype = InputSubclass::ControllerLED;
    if (binding == "RGBLED")
      key.data = 0;
    else if (binding == "MuteLED")
      key.data = 1;
    else
      return std::nullopt;

    return key;
  }
  else
  {
    // must be a button
    if (binding.starts_with("Button"))
    {
      if (auto value = StringUtil::FromCharsExact<u32>(binding.substr(6)))
      {
        key.source_subtype = InputSubclass::ControllerButton;
        key.data = *value + static_cast<u32>(s_button_info.size());
        return key;
      }
    }
    for (u32 i = 0; i < static_cast<u32>(s_button_info.size()); i++)
    {
      if (binding == s_button_info[i].name)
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

SmallString SDLInputSource::ConvertKeyToString(InputBindingKey key)
{
  if (key.source_type == InputSourceType::SDL)
  {
    // This function is used to convert the hooked events to keys for saving to file.
    // If persistent identifiers are not enabled, we don't want to use them.
    const auto it = m_use_persistent_device_identifiers ?
                      GetControllerDataForPlayerId(static_cast<int>(key.source_index)) :
                      m_controllers.end();
    const TinyString device_number = TinyString::from_format("{}", static_cast<u32>(key.source_index));
    const std::string_view device = (it != m_controllers.end() && !it->persistent_identifier.empty()) ?
                                      std::string_view(it->persistent_identifier) :
                                      device_number.view();
    if (key.source_subtype == InputSubclass::ControllerAxis)
    {
      const char* modifier =
        (key.modifier == InputModifier::FullAxis ? "Full" : (key.modifier == InputModifier::Negate ? "-" : "+"));
      if (key.data < static_cast<u32>(s_axis_info.size()))
      {
        return SmallString::from_format("SDL-{}/{}{}{}", device, modifier, s_axis_info[key.data].name,
                                        key.invert ? "~" : "");
      }
      else
      {
        return SmallString::from_format("SDL-{}/{}Axis{}{}", device, modifier,
                                        key.data - static_cast<u32>(s_axis_info.size()), key.invert ? "~" : "");
      }
    }
    else if (key.source_subtype == InputSubclass::ControllerButton)
    {
      if (key.data < static_cast<u32>(s_button_info.size()))
      {
        return SmallString::from_format("SDL-{}/{}", device, s_button_info[key.data].name);
      }
      else
      {
        return SmallString::from_format("SDL-{}/Button{}", device, key.data - static_cast<u32>(s_button_info.size()));
      }
    }
    else if (key.source_subtype == InputSubclass::ControllerHat)
    {
      const u32 hat_index = key.data / static_cast<u32>(std::size(s_sdl_hat_direction_names));
      const u32 hat_direction = key.data % static_cast<u32>(std::size(s_sdl_hat_direction_names));
      return SmallString::from_format("SDL-{}/Hat{}{}", device, hat_index, s_sdl_hat_direction_names[hat_direction]);
    }
    else if (key.source_subtype == InputSubclass::ControllerMotor)
    {
      return SmallString::from_format("SDL-{}/{}Motor", device, (key.data == MOTOR_INDEX_SMALL) ? "Small" : "Large");
    }
    else if (key.source_subtype == InputSubclass::ControllerHaptic)
    {
      return SmallString::from_format("SDL-{}/Haptic", device);
    }
    else if (key.source_subtype == InputSubclass::ControllerLED)
    {
      return SmallString::from_format("SDL-{}/{}", device, (key.data != 0) ? "MuteLED" : "RGBLED");
    }
    else if (key.source_subtype == InputSubclass::ControllerSensor)
    {
      if (key.data < std::size(s_sdl_sensor_names))
      {
        const char* modifier =
          (key.modifier == InputModifier::FullAxis ? "Full" : (key.modifier == InputModifier::Negate ? "-" : "+"));
        return SmallString::from_format("SDL-{}/{}{}{}", device, modifier, s_sdl_sensor_names[key.data],
                                        key.invert ? "~" : "");
      }
    }
  }

  return {};
}

SmallString SDLInputSource::ConvertKeyToDisplayString(InputBindingKey key, bool allow_icon,
                                                      InputManager::BindingIconMappingFunction mapper)
{
  if (key.source_type == InputSourceType::SDL)
  {
    if (key.source_subtype == InputSubclass::ControllerAxis)
    {
      if (key.data < static_cast<u32>(s_axis_info.size()) && key.modifier != InputModifier::FullAxis)
      {
        const auto it = GetControllerDataForPlayerId(key.source_index);
        const AxisInfo& ai =
          GetAxisInfo((it != m_controllers.end()) ? it->gamepad_type : SDL_GAMEPAD_TYPE_UNKNOWN, key.data);
        const char* icon = (key.modifier == InputModifier::None) ? ai.icon_positive : ai.icon_negative;
        if (icon && allow_icon)
        {
          return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}  {1}"),
                                          static_cast<u32>(key.source_index), mapper(icon));
        }
        else
        {
          return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}"),
                                          static_cast<u32>(key.source_index),
                                          Host::TranslateToStringView("SDLInputSource", ai.name));
        }
      }
    }
    else if (key.source_subtype == InputSubclass::ControllerButton)
    {
      if (key.data < static_cast<u32>(s_button_info.size()))
      {
        const auto it = GetControllerDataForPlayerId(key.source_index);
        const char* icon =
          GetButtonIcon((it != m_controllers.end()) ? it->gamepad_type : SDL_GAMEPAD_TYPE_UNKNOWN, key.data);
        if (icon && allow_icon)
        {
          return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}  {1}"),
                                          static_cast<u32>(key.source_index), mapper(icon));
        }
        else
        {
          return SmallString::from_format(
            TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}"), static_cast<u32>(key.source_index),
            GetButtonLabel((it != m_controllers.end()) ? it->gamepad_type : SDL_GAMEPAD_TYPE_UNKNOWN, key.data));
        }
      }
    }
    else if (key.source_subtype == InputSubclass::ControllerHat)
    {
      const u32 hat_index = key.data / static_cast<u32>(std::size(s_sdl_hat_direction_names));
      const u32 hat_direction = key.data % static_cast<u32>(std::size(s_sdl_hat_direction_names));
      return SmallString::from_format(
        TRANSLATE_FS("SDLInputSource", "SDL-{0}/Hat{1}{2}"), static_cast<u32>(key.source_index), hat_index,
        Host::TranslateToStringView("SDLInputSource", s_sdl_hat_direction_names[hat_direction]));
    }
    else if (key.source_subtype == InputSubclass::ControllerMotor)
    {
      if (allow_icon)
      {
        return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}"),
                                        static_cast<u32>(key.source_index),
                                        (key.data == MOTOR_INDEX_SMALL) ? ICON_PF_VIBRATION : ICON_PF_VIBRATION_L);
      }
      else
      {
        return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}"),
                                        static_cast<u32>(key.source_index),
                                        (key.data == MOTOR_INDEX_SMALL) ? TRANSLATE_SV("SDLInputSource", "SmallMotor") :
                                                                          TRANSLATE_SV("SDLInputSource", "LargeMotor"));
      }
    }
    else if (key.source_subtype == InputSubclass::ControllerHaptic)
    {
      return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}"), static_cast<u32>(key.source_index),
                                      TRANSLATE_SV("SDLInputSource", "Haptic"));
    }
    else if (key.source_subtype == InputSubclass::ControllerLED)
    {
      return SmallString::from_format(TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}"), static_cast<u32>(key.source_index),
                                      (key.data != 0) ? TRANSLATE_SV("SDLInputSource", "MuteLED") :
                                                        TRANSLATE_SV("SDLInputSource", "RGBLED"));
    }
    else if (key.source_subtype == InputSubclass::ControllerSensor)
    {
      if (key.data < std::size(s_sdl_sensor_names))
      {
        const char* modifier =
          (key.modifier == InputModifier::FullAxis ? "Full" : (key.modifier == InputModifier::Negate ? "-" : "+"));
        return SmallString::from_format(
          TRANSLATE_FS("SDLInputSource", "SDL-{0}/{1}{2}{3}"), static_cast<u32>(key.source_index), modifier,
          Host::TranslateToStringView("SDLInputSource", s_sdl_sensor_names[key.data]), key.invert ? "~" : "");
      }
    }
  }

  return {};
}

void SDLInputSource::SetSubclassPollDeviceList(InputSubclass subclass, const std::span<const InputBindingKey>* devices)
{
  // only sensors are optional
  if (subclass != InputSubclass::ControllerSensor)
    return;

  for (ControllerData& cd : m_controllers)
  {
    if (!cd.has_accel)
      continue;

    const bool wants_enable =
      (!devices || std::any_of(devices->begin(), devices->end(), [&cd](const InputBindingKey& key) {
        return (key.source_type == InputSourceType::SDL && key.source_index == static_cast<u32>(cd.player_id));
      }));

    if (cd.accel_enabled == wants_enable)
      continue;

    DEV_LOG("{} accelerometer on gamepad {}", wants_enable ? "Enabling" : "Disabling", cd.player_id);
    if (g_dyn_sdl.SDL_SetGamepadSensorEnabled(cd.gamepad, SDL_SENSOR_ACCEL, wants_enable))
    {
      cd.accel_enabled = wants_enable;
    }
    else
    {
      ERROR_LOG("Failed to {} accelerometer on gamepad {}: {}", wants_enable ? "enable" : "disabled", cd.player_id,
                g_dyn_sdl.SDL_GetError());
    }
  }
}

bool SDLInputSource::PollEvents()
{
  bool topology_changed = false;
  for (;;)
  {
    SDL_Event ev;
    if (!g_dyn_sdl.SDL_PollEvent(&ev))
      break;

    switch (ev.type)
    {
      case SDL_EVENT_GAMEPAD_ADDED:
      {
        INFO_LOG("Controller {} inserted", ev.gdevice.which);
        topology_changed |= OpenDevice(ev.gdevice.which, true);
      }
      break;

      case SDL_EVENT_GAMEPAD_REMOVED:
      {
        INFO_LOG("Controller {} removed", ev.gdevice.which);
        topology_changed |= CloseDevice(ev.gdevice.which);
      }
      break;

      case SDL_EVENT_JOYSTICK_ADDED:
      {
        // Let gamepad handle.. well.. gamepads.
        if (!g_dyn_sdl.SDL_IsGamepad(ev.jdevice.which))
        {
          INFO_LOG("Joystick {} inserted", ev.jdevice.which);
          topology_changed |= OpenDevice(ev.jdevice.which, false);
        }
      }
      break;

      case SDL_EVENT_JOYSTICK_REMOVED:
      {
        if (auto it = GetControllerDataForJoystickId(ev.jdevice.which); it != m_controllers.end() && !it->gamepad)
        {
          INFO_LOG("Joystick {} removed", ev.jdevice.which);
          topology_changed |= CloseDevice(ev.jdevice.which);
        }
      }
      break;

      case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        HandleGamepadAxisMotionEvent(&ev.gaxis);
        break;

      case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      case SDL_EVENT_GAMEPAD_BUTTON_UP:
        HandleGamepadButtonEvent(&ev.gbutton);
        break;

      case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
      case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
      case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
        HandleGamepadTouchpadEvent(&ev.gtouchpad);
        break;

      case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        HandleGamepadSensorEvent(&ev.gsensor);
        break;

      case SDL_EVENT_JOYSTICK_AXIS_MOTION:
        HandleJoystickAxisEvent(&ev.jaxis);
        break;

      case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
      case SDL_EVENT_JOYSTICK_BUTTON_UP:
        HandleJoystickButtonEvent(&ev.jbutton);
        break;

      case SDL_EVENT_JOYSTICK_HAT_MOTION:
        HandleJoystickHatEvent(&ev.jhat);
        break;

      default:
        break;
    }
  }

  return topology_changed;
}

SDLInputSource::ControllerDataVector::iterator SDLInputSource::GetControllerDataForJoystickId(SDL_JoystickID id)
{
  return std::ranges::find_if(m_controllers, [id](const ControllerData& cd) { return cd.joystick_id == id; });
}

SDLInputSource::ControllerDataVector::iterator SDLInputSource::GetControllerDataForPlayerId(int id)
{
  return std::ranges::find_if(m_controllers, [id](const ControllerData& cd) { return cd.player_id == id; });
}

SDLInputSource::ControllerDataVector::iterator SDLInputSource::ResolveDevice(std::string_view device)
{
  if (!IsSDLDeviceIdentifier(device))
    return m_controllers.end();

  const std::string_view identifier = device.substr(4);
  if (IsDecimalString(identifier))
  {
    const std::optional<int> player_id = StringUtil::FromChars<int>(identifier);
    return player_id.has_value() ? GetControllerDataForPlayerId(player_id.value()) : m_controllers.end();
  }

  return std::ranges::find_if(
    m_controllers, [identifier](const ControllerData& cd) { return cd.persistent_identifier == identifier; });
}

int SDLInputSource::GetFreePlayerId() const
{
  for (int player_id = 0;; player_id++)
  {
    size_t i;
    for (i = 0; i < m_controllers.size(); i++)
    {
      if (m_controllers[i].player_id == player_id)
        break;
    }
    if (i == m_controllers.size())
      return player_id;
  }

  return 0;
}

bool SDLInputSource::OpenDevice(int index, bool is_gamecontroller)
{
  SDL_Gamepad* gamepad;
  SDL_Joystick* joystick;

  if (is_gamecontroller)
  {
    gamepad = g_dyn_sdl.SDL_OpenGamepad(index);
    joystick = gamepad ? g_dyn_sdl.SDL_GetGamepadJoystick(gamepad) : nullptr;
  }
  else
  {
    gamepad = nullptr;
    joystick = g_dyn_sdl.SDL_OpenJoystick(index);
  }

  if (!gamepad && !joystick)
  {
    ERROR_LOG("Failed to open controller {}", index);
    return false;
  }

  const SDL_JoystickID joystick_id = g_dyn_sdl.SDL_GetJoystickID(joystick);
  int player_id =
    gamepad ? g_dyn_sdl.SDL_GetGamepadPlayerIndex(gamepad) : g_dyn_sdl.SDL_GetJoystickPlayerIndex(joystick);
  if (player_id < 0 || GetControllerDataForPlayerId(player_id) != m_controllers.end())
  {
    const int free_player_id = GetFreePlayerId();
    WARNING_LOG("Controller {} (joystick {}) returned player ID {}, which is invalid or in use. Using ID {} instead.",
                index, joystick_id, player_id, free_player_id);
    player_id = free_player_id;
  }

  char guid[33];
  const SDL_GUID joystick_guid = g_dyn_sdl.SDL_GetJoystickGUID(joystick);
  g_dyn_sdl.SDL_GUIDToString(joystick_guid, guid, sizeof(guid));

  const char* name = gamepad ? g_dyn_sdl.SDL_GetGamepadName(gamepad) : g_dyn_sdl.SDL_GetJoystickName(joystick);
  if (!name)
    name = "Unknown Device";

  VERBOSE_LOG("Opened {} {} (instance id {}, player id {}, guid {}): {}",
              is_gamecontroller ? "game controller" : "joystick", index, joystick_id, player_id, guid, name);

  const SDL_PropertiesID properties =
    gamepad ? g_dyn_sdl.SDL_GetGamepadProperties(gamepad) : g_dyn_sdl.SDL_GetJoystickProperties(joystick);

  ControllerData cd = {};
  cd.player_id = player_id;
  cd.joystick_id = joystick_id;
  cd.haptic_left_right_effect = -1;
  cd.gamepad = gamepad;
  cd.joystick = joystick;
  cd.persistent_identifier = GetPersistentIdentifier(joystick, joystick_guid, guid);
  cd.last_touch_x = 0.0f;
  cd.last_touch_y = 0.0f;
  cd.gamepad_type =
    gamepad ? static_cast<u8>(std::clamp<int>(g_dyn_sdl.SDL_GetGamepadType(gamepad), 0, SDL_GAMEPAD_TYPE_COUNT - 1)) :
              SDL_GAMEPAD_TYPE_UNKNOWN;

  const u32 num_axes = static_cast<u32>(std::max(g_dyn_sdl.SDL_GetNumJoystickAxes(joystick), 0));
  const u32 num_buttons = static_cast<u32>(std::max(g_dyn_sdl.SDL_GetNumJoystickButtons(joystick), 0));
  const u32 num_hats = static_cast<u32>(std::max(g_dyn_sdl.SDL_GetNumJoystickHats(joystick), 0));

  VERBOSE_LOG("Controller {} is a {} with {} axes, {} buttons and {} hats", player_id,
              s_sdl_gamepad_type_names[cd.gamepad_type], num_axes, num_buttons, num_hats);

  cd.last_hat_state.resize(static_cast<size_t>(num_hats), u8(0));

  if (gamepad)
  {
    static constexpr auto map_desc = [](const SDL_GamepadBinding* binding) -> const char* {
      if (binding->output_type == SDL_GAMEPAD_BINDTYPE_BUTTON &&
          static_cast<u32>(binding->output.button) < SDL_GAMEPAD_BUTTON_COUNT)
      {
        return s_button_info[static_cast<u32>(binding->output.button)].name;
      }
      else if (binding->output_type == SDL_GAMEPAD_BINDTYPE_AXIS &&
               static_cast<u32>(binding->output.axis.axis) < SDL_GAMEPAD_AXIS_COUNT)
      {
        return s_axis_info[static_cast<u32>(binding->output.axis.axis)].name;
      }
      else
      {
        return "Unknown";
      }
    };

    // reserve the already-mapped gamepad inputs/outputs so that we don't duplicate events
    cd.joy_axis_used_in_gc.resize(num_axes, false);
    cd.joy_button_used_in_gc.resize(num_buttons, false);
    cd.joy_hat_used_in_gc.resize(num_hats, false);

    int binding_count = 0;
    SDL_GamepadBinding** const bindings = g_dyn_sdl.SDL_GetGamepadBindings(gamepad, &binding_count);
    for (int i = 0; i < binding_count; i++)
    {
      const SDL_GamepadBinding* binding = bindings[i];
      if (binding->input_type == SDL_GAMEPAD_BINDTYPE_BUTTON)
      {
        const u32 joy_button_index = static_cast<u32>(binding->input.button);
        if (joy_button_index < num_buttons && !cd.joy_button_used_in_gc[joy_button_index])
        {
          DEV_LOG("Controller {} button {} is mapped to gamepad {}", player_id, joy_button_index, map_desc(binding));
          cd.joy_button_used_in_gc[joy_button_index] = true;
        }
      }
      else if (binding->input_type == SDL_GAMEPAD_BINDTYPE_AXIS)
      {
        const u32 joy_axis_index = static_cast<u32>(binding->output.axis.axis);
        if (joy_axis_index < num_axes && !cd.joy_axis_used_in_gc[joy_axis_index])
        {
          DEV_LOG("Controller {} axis {} is mapped to gamepad {}", player_id, joy_axis_index, map_desc(binding));
          cd.joy_axis_used_in_gc[joy_axis_index] = true;
        }
      }
      else if (binding->input_type == SDL_GAMEPAD_BINDTYPE_HAT)
      {
        const u32 joy_hat_index = static_cast<u32>(binding->input.hat.hat);
        if (joy_hat_index < num_hats && !cd.joy_hat_used_in_gc[joy_hat_index])
        {
          DEV_LOG("Controller {} hat {} is mapped to gamepad {}", player_id, joy_hat_index, map_desc(binding));
          cd.joy_hat_used_in_gc[joy_hat_index] = true;
        }
      }
    }
    g_dyn_sdl.SDL_free(bindings);
  }

  cd.use_gamepad_rumble =
    (gamepad && g_dyn_sdl.SDL_GetBooleanProperty(properties, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false));
  if (cd.use_gamepad_rumble)
  {
    VERBOSE_LOG("Rumble is supported on '{}' via gamepad", name);
  }
  else
  {
    SDL_Haptic* haptic = g_dyn_sdl.SDL_OpenHapticFromJoystick(joystick);
    if (haptic)
    {
      SDL_HapticEffect ef = {};
      ef.leftright.type = SDL_HAPTIC_LEFTRIGHT;
      ef.leftright.length = 1000;

      int ef_id = g_dyn_sdl.SDL_CreateHapticEffect(haptic, &ef);
      if (ef_id >= 0)
      {
        cd.haptic = haptic;
        cd.haptic_left_right_effect = ef_id;
      }
      else
      {
        ERROR_LOG("Failed to create haptic left/right effect: {}", g_dyn_sdl.SDL_GetError());
        if (g_dyn_sdl.SDL_HapticRumbleSupported(haptic) && g_dyn_sdl.SDL_InitHapticRumble(haptic) != 0)
        {
          cd.haptic = haptic;
        }
        else
        {
          ERROR_LOG("No haptic rumble supported: {}", g_dyn_sdl.SDL_GetError());
          g_dyn_sdl.SDL_CloseHaptic(haptic);
        }
      }
    }

    if (cd.haptic)
      VERBOSE_LOG("Rumble is supported on '{}' via haptic", name);
  }

  if (!cd.haptic && !cd.use_gamepad_rumble)
    VERBOSE_LOG("Rumble is not supported on '{}'", name);

  // Check for LED support, reset it in case a previous instance left it enabled
  if ((cd.has_mode_led = IsPS5Controller(gamepad)))
    SetControllerMicMuteLED(gamepad, false);

  cd.has_rgb_led =
    (gamepad && g_dyn_sdl.SDL_GetBooleanProperty(properties, SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false));
  cd.has_led =
    (cd.has_rgb_led ||
     (gamepad && g_dyn_sdl.SDL_GetBooleanProperty(properties, SDL_PROP_GAMEPAD_CAP_MONO_LED_BOOLEAN, false)));
  if (cd.has_led && player_id >= 0 && static_cast<u32>(player_id) < MAX_LED_COLORS)
    SetControllerRGBLED(gamepad, cd.has_rgb_led, m_led_colors[player_id], 0.0f);

  // Create device key
  const InputBindingKey device_key = MakeGenericControllerDeviceKey(InputSourceType::SDL, player_id);

  // Check for accelerometer support. Binding reload will enable it if required.
  cd.has_accel = (gamepad && g_dyn_sdl.SDL_GamepadHasSensor(gamepad, SDL_SENSOR_ACCEL));
  cd.accel_enabled = false;
  if (cd.has_accel)
    VERBOSE_LOG("Accelerometer is supported on '{}'", name);

  std::optional<InputManager::GamepadButtonType> gamepad_button_type;
  if (gamepad)
    gamepad_button_type = GetGamepadButtonType(cd.gamepad_type);

  // Identifier should be unique, but if it isn't, we fall back to the port-based identifier.
  if (!cd.persistent_identifier.empty())
  {
    if (std::ranges::any_of(m_controllers, [&cd](const ControllerData& ocd) {
          return (cd.persistent_identifier == ocd.persistent_identifier);
        }))
    {
      WARNING_LOG("More than one device has the same persistent identifier {}. Ignoring the second device '{}'.",
                  cd.persistent_identifier, name);
      cd.persistent_identifier = {};
    }
    else
    {
      INFO_LOG("Persistent identifier for {} is {}", name, cd.persistent_identifier);
    }
  }

  // Hold the write lock for as little time as possible.
  {
    const auto lock = InputManager::GetSourcesWriteLock();
    m_controllers.push_back(std::move(cd));
  }

  InputManager::OnInputDeviceConnected(device_key, fmt::format("SDL-{}", player_id), name, gamepad_button_type);
  return true;
}

bool SDLInputSource::CloseDevice(SDL_JoystickID joystick_index)
{
  auto it = GetControllerDataForJoystickId(joystick_index);
  if (it == m_controllers.end())
    return false;

  const int player_id = it->player_id;
  SDL_Haptic* const haptic_to_close = it->haptic;
  SDL_Gamepad* const gamepad_to_close = it->gamepad;
  SDL_Joystick* const joystick_to_close = it->joystick;

  // Hold the write lock for as little time as possible.
  {
    const auto lock = InputManager::GetSourcesWriteLock();
    m_controllers.erase(it);
  }

  if (haptic_to_close)
    g_dyn_sdl.SDL_CloseHaptic(haptic_to_close);

  if (gamepad_to_close)
    g_dyn_sdl.SDL_CloseGamepad(gamepad_to_close);
  else
    g_dyn_sdl.SDL_CloseJoystick(joystick_to_close);

  InputManager::OnInputDeviceDisconnected(MakeGenericControllerDeviceKey(InputSourceType::SDL, player_id),
                                          fmt::format("SDL-{}", player_id));

  return true;
}

static float NormalizeS16(s16 value)
{
  return static_cast<float>(value) / (value < 0 ? 32768.0f : 32767.0f);
}

bool SDLInputSource::HandleGamepadAxisMotionEvent(const SDL_GamepadAxisEvent* ev)
{
  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end())
    return false;

  const InputBindingKey key(MakeGenericControllerAxisKey(InputSourceType::SDL, it->player_id, ev->axis));
  const GenericInputBinding generic_key = (ev->axis < s_axis_info.size()) ?
                                            (ev->value >= 0) ? s_axis_info[ev->axis].generic_binding_positive :
                                                               s_axis_info[ev->axis].generic_binding_negative :
                                            GenericInputBinding::Unknown;
  InputManager::InvokeEvents(key, NormalizeS16(ev->value), generic_key);
  return true;
}

bool SDLInputSource::HandleGamepadButtonEvent(const SDL_GamepadButtonEvent* ev)
{
  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end())
    return false;

  const InputBindingKey key(MakeGenericControllerButtonKey(InputSourceType::SDL, it->player_id, ev->button));
  const GenericInputBinding generic_key =
    (ev->button < s_button_info.size()) ? s_button_info[ev->button].generic_binding : GenericInputBinding::Unknown;
  InputManager::InvokeEvents(key, static_cast<float>(BoolToUInt32(ev->down)), generic_key);
  return true;
}

bool SDLInputSource::HandleGamepadTouchpadEvent(const SDL_GamepadTouchpadEvent* ev)
{
  // More than one touchpad?
  if (ev->touchpad != 0 || !m_controller_touchpad_as_pointer)
    return false;

  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end())
    return false;

  // Limited by InputManager pointers.
  const u32 pointer_index = static_cast<u32>(it->player_id);
  if (pointer_index >= InputManager::MAX_POINTER_DEVICES)
    return false;

  // Only looking at the first finger for motion for now.
  if (ev->finger == 0)
  {
    // If down event, reset the position.
    if (ev->type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN)
    {
      it->last_touch_x = ev->x;
      it->last_touch_y = ev->y;
    }

    const WindowInfo& wi = VideoThread::GetRenderWindowInfo();
    const float rel_x = (ev->x - std::exchange(it->last_touch_x, ev->x)) * static_cast<float>(wi.surface_width);
    const float rel_y = (ev->y - std::exchange(it->last_touch_y, ev->y)) * static_cast<float>(wi.surface_height);
    if (!InputManager::IsRelativeMouseModeActive())
    {
      const auto& [current_x, current_y] = InputManager::GetPointerAbsolutePosition(pointer_index);
      InputManager::UpdatePointerAbsolutePosition(pointer_index, current_x + rel_x, current_y + rel_y);
    }
    else
    {
      if (rel_x != 0.0f)
        InputManager::UpdatePointerPositionRelativeDelta(pointer_index, InputPointerAxis::X, rel_x);
      if (rel_y != 0.0f)
        InputManager::UpdatePointerPositionRelativeDelta(pointer_index, InputPointerAxis::Y, rel_y);
    }
  }

  // If down/up event, fire the clicked handler.
  if (ev->type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN || ev->type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP)
  {
    const InputBindingKey key(InputManager::MakePointerButtonKey(pointer_index, static_cast<u32>(ev->finger)));
    InputManager::InvokeEvents(key, (ev->type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP) ? 0.0f : ev->pressure);
  }

  return true;
}

bool SDLInputSource::HandleGamepadSensorEvent(const SDL_GamepadSensorEvent* ev)
{
  if (ev->sensor != SDL_SENSOR_ACCEL)
    return false;

  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end() || !it->has_accel)
    return false;

  // Accelerometer data is in m/s^2, normalize by gravity to get [-1, 1] range
  // ev->data[0] = X (left/right tilt), ev->data[1] = Y (up/down, gravity at rest), ev->data[2] = Z (forward/back tilt)

  const float turn = std::clamp(-ev->data[0] / SDL_STANDARD_GRAVITY, -1.0f, 1.0f);
  if (turn != it->last_accel_turn)
  {
    it->last_accel_turn = turn;
    InputManager::InvokeEvents(MakeGenericControllerSensorKey(InputSourceType::SDL, it->player_id, 0), turn);
  }

  const float tilt = std::clamp(-ev->data[2] / SDL_STANDARD_GRAVITY, -1.0f, 1.0f);
  if (tilt != it->last_accel_tilt)
  {
    it->last_accel_tilt = tilt;
    InputManager::InvokeEvents(MakeGenericControllerSensorKey(InputSourceType::SDL, it->player_id, 1), tilt);
  }

  return true;
}

bool SDLInputSource::HandleJoystickAxisEvent(const SDL_JoyAxisEvent* ev)
{
  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end())
    return false;
  if (ev->axis < it->joy_axis_used_in_gc.size() && it->joy_axis_used_in_gc[ev->axis])
    return false;                                                   // Will get handled by GC event
  const u32 axis = ev->axis + static_cast<u32>(s_axis_info.size()); // Ensure we don't conflict with GC axes
  const InputBindingKey key(MakeGenericControllerAxisKey(InputSourceType::SDL, it->player_id, axis));
  InputManager::InvokeEvents(key, NormalizeS16(ev->value));
  return true;
}

bool SDLInputSource::HandleJoystickButtonEvent(const SDL_JoyButtonEvent* ev)
{
  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end())
    return false;
  if (ev->button < it->joy_button_used_in_gc.size() && it->joy_button_used_in_gc[ev->button])
    return false;                                                         // Will get handled by GC event
  const u32 button = ev->button + static_cast<u32>(s_button_info.size()); // Ensure we don't conflict with GC buttons
  const InputBindingKey key(MakeGenericControllerButtonKey(InputSourceType::SDL, it->player_id, button));
  InputManager::InvokeEvents(key, static_cast<float>(BoolToUInt32(ev->down)));
  return true;
}

bool SDLInputSource::HandleJoystickHatEvent(const SDL_JoyHatEvent* ev)
{
  auto it = GetControllerDataForJoystickId(ev->which);
  if (it == m_controllers.end() || ev->hat >= it->last_hat_state.size())
    return false;
  if (ev->hat < it->joy_hat_used_in_gc.size() && it->joy_hat_used_in_gc[ev->hat])
    return false; // Will get handled by GC event

  const unsigned long last_direction = it->last_hat_state[ev->hat];
  it->last_hat_state[ev->hat] = ev->value;

  unsigned long changed_direction = last_direction ^ ev->value;
  while (changed_direction != 0)
  {
    const u32 pos = CountTrailingZeros(changed_direction);

    const unsigned long mask = (1u << pos);
    changed_direction &= ~mask;

    const InputBindingKey key(MakeGenericControllerHatKey(InputSourceType::SDL, it->player_id, ev->hat,
                                                          static_cast<u8>(pos),
                                                          static_cast<u32>(std::size(s_sdl_hat_direction_names))));
    InputManager::InvokeEvents(key, (last_direction & mask) ? 0.0f : 1.0f);
  }

  return true;
}

std::optional<float> SDLInputSource::GetCurrentValue(InputBindingKey key)
{
  if (key.source_type != InputSourceType::SDL)
    return std::nullopt;

  const auto cd = GetControllerDataForPlayerId(static_cast<int>(key.source_index));
  if (cd == m_controllers.end())
    return std::nullopt;

  if (key.source_subtype == InputSubclass::ControllerAxis)
  {
    if (cd->gamepad && key.data < s_axis_info.size())
    {
      return NormalizeS16(g_dyn_sdl.SDL_GetGamepadAxis(cd->gamepad, static_cast<SDL_GamepadAxis>(key.data)));
    }
    else if (key.data >= s_axis_info.size())
    {
      return NormalizeS16(
        g_dyn_sdl.SDL_GetJoystickAxis(cd->joystick, static_cast<int>(key.data - static_cast<u32>(s_axis_info.size()))));
    }
  }
  else if (key.source_subtype == InputSubclass::ControllerButton)
  {
    if (cd->gamepad && key.data < s_button_info.size())
    {
      return BoolToFloat(g_dyn_sdl.SDL_GetGamepadButton(cd->gamepad, static_cast<SDL_GamepadButton>(key.data)));
    }
    else if (key.data >= s_button_info.size())
    {
      return BoolToFloat(g_dyn_sdl.SDL_GetJoystickButton(
        cd->joystick, static_cast<int>(key.data - static_cast<u32>(s_button_info.size()))));
    }
  }
  else if (key.source_subtype == InputSubclass::ControllerHat)
  {
    const u32 hat_index = key.data / static_cast<u32>(std::size(s_sdl_hat_direction_names));
    const u8 hat_direction = Truncate8(key.data % static_cast<u32>(std::size(s_sdl_hat_direction_names)));
    const u8 hat_value = g_dyn_sdl.SDL_GetJoystickHat(cd->joystick, static_cast<int>(hat_index));
    return BoolToFloat((hat_value & (1u << hat_direction)) != 0);
  }
  else if (key.source_subtype == InputSubclass::ControllerSensor)
  {
    if (cd->has_accel)
    {
      // can just use the cached values, they still get updated
      if (key.data == 0)
        return cd->last_accel_turn;
      else if (key.data == 1)
        return cd->last_accel_tilt;
    }
  }

  return std::nullopt;
}

InputManager::DeviceEffectList SDLInputSource::EnumerateEffects(std::optional<InputBindingType> type,
                                                                std::optional<InputBindingKey> for_device)
{
  if (for_device.has_value() && for_device->source_type != InputSourceType::SDL)
    return {};

  InputBindingKey key = {};
  key.source_type = InputSourceType::SDL;

  InputManager::DeviceEffectList ret;
  for (ControllerData& cd : m_controllers)
  {
    if (for_device.has_value() && for_device->source_index != static_cast<u32>(cd.player_id))
      continue;

    key.source_index = cd.player_id;

    if (type.value_or(InputBindingType::Motor) == InputBindingType::Motor)
    {
      if (cd.use_gamepad_rumble || cd.haptic_left_right_effect)
      {
        // two motors
        key.source_subtype = InputSubclass::ControllerMotor;
        key.data = MOTOR_INDEX_LARGE;
        ret.emplace_back(InputBindingType::Motor, key);
        key.data = MOTOR_INDEX_SMALL;
        ret.emplace_back(InputBindingType::Motor, key);
      }
      else if (cd.haptic)
      {
        // haptic effect
        key.source_subtype = InputSubclass::ControllerHaptic;
        key.data = 0;
        ret.emplace_back(InputBindingType::Motor, key);
      }
    }

    if (type.value_or(InputBindingType::LED) == InputBindingType::LED)
    {
      if (cd.has_led)
      {
        key.source_subtype = InputSubclass::ControllerLED;
        key.data = 0;
        ret.emplace_back(InputBindingType::LED, key);
      }

      if (cd.has_mode_led)
      {
        key.source_subtype = InputSubclass::ControllerLED;
        key.data = 1;
        ret.emplace_back(InputBindingType::LED, key);
      }
    }
  }

  return ret;
}

u32 SDLInputSource::GetPollableDeviceCount() const
{
  return static_cast<u32>(m_controllers.size());
}

bool SDLInputSource::GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping)
{
  const auto it = ResolveDevice(device);
  if (it == m_controllers.end())
    return false;

  if (it->gamepad)
  {
    // assume all buttons are present.
    const TinyString device_number = TinyString::from_format("{}", static_cast<u32>(it->player_id));
    const std::string_view save_device = (m_use_persistent_device_identifiers && !it->persistent_identifier.empty()) ?
                                           std::string_view(it->persistent_identifier) :
                                           device_number.view();
    for (const AxisInfo& ai : s_axis_info)
    {
      if (ai.generic_binding_negative != GenericInputBinding::Unknown)
        mapping->emplace_back(ai.generic_binding_negative, fmt::format("SDL-{}/-{}", save_device, ai.name));
      if (ai.generic_binding_positive != GenericInputBinding::Unknown)
        mapping->emplace_back(ai.generic_binding_positive, fmt::format("SDL-{}/+{}", save_device, ai.name));
    }
    for (const ButtonInfo& bi : s_button_info)
    {
      if (bi.generic_binding != GenericInputBinding::Unknown)
        mapping->emplace_back(bi.generic_binding, fmt::format("SDL-{}/{}", save_device, bi.name));
    }

    if (it->use_gamepad_rumble || it->haptic_left_right_effect)
    {
      mapping->emplace_back(GenericInputBinding::SmallMotor, fmt::format("SDL-{}/SmallMotor", save_device));
      mapping->emplace_back(GenericInputBinding::LargeMotor, fmt::format("SDL-{}/LargeMotor", save_device));
    }
    else
    {
      mapping->emplace_back(GenericInputBinding::SmallMotor, fmt::format("SDL-{}/Haptic", save_device));
      mapping->emplace_back(GenericInputBinding::LargeMotor, fmt::format("SDL-{}/Haptic", save_device));
    }

    if (it->has_mode_led)
      mapping->emplace_back(GenericInputBinding::ModeLED, fmt::format("SDL-{}/MuteLED", save_device));
    else if (it->has_led)
      mapping->emplace_back(GenericInputBinding::ModeLED, fmt::format("SDL-{}/RGBLED", save_device));

    return true;
  }
  else
  {
    // joysticks have arbitrary axis numbers, so automapping isn't going to work here.
    return false;
  }
}

void SDLInputSource::UpdateMotorState(InputBindingKey key, float intensity)
{
  if (key.source_subtype != InputSubclass::ControllerMotor && key.source_subtype != InputSubclass::ControllerHaptic)
    return;

  auto it = GetControllerDataForPlayerId(key.source_index);
  if (it == m_controllers.end())
    return;

  it->rumble_intensity[key.data] = static_cast<u16>(intensity * 65535.0f);
  SendRumbleUpdate(&(*it));
}

void SDLInputSource::UpdateMotorState(InputBindingKey large_key, InputBindingKey small_key, float large_intensity,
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

  auto it = GetControllerDataForPlayerId(large_key.source_index);
  if (it == m_controllers.end())
    return;

  it->rumble_intensity[large_key.data] = static_cast<u16>(large_intensity * 65535.0f);
  it->rumble_intensity[small_key.data] = static_cast<u16>(small_intensity * 65535.0f);
  SendRumbleUpdate(&(*it));
}

void SDLInputSource::SendRumbleUpdate(ControllerData* cd)
{
  // we'll update before this duration is elapsed
  static constexpr u32 DURATION = 65535; // SDL_MAX_RUMBLE_DURATION_MS

  if (cd->use_gamepad_rumble)
  {
    g_dyn_sdl.SDL_RumbleGamepad(cd->gamepad, cd->rumble_intensity[0], cd->rumble_intensity[1], DURATION);
    return;
  }

  if (cd->haptic_left_right_effect >= 0)
  {
    if ((static_cast<u32>(cd->rumble_intensity[0]) + static_cast<u32>(cd->rumble_intensity[1])) > 0)
    {
      SDL_HapticEffect ef;
      ef.type = SDL_HAPTIC_LEFTRIGHT;
      ef.leftright.large_magnitude = cd->rumble_intensity[0];
      ef.leftright.small_magnitude = cd->rumble_intensity[1];
      ef.leftright.length = DURATION;
      g_dyn_sdl.SDL_UpdateHapticEffect(cd->haptic, cd->haptic_left_right_effect, &ef);
      g_dyn_sdl.SDL_RunHapticEffect(cd->haptic, cd->haptic_left_right_effect, SDL_HAPTIC_INFINITY);
    }
    else
    {
      g_dyn_sdl.SDL_StopHapticEffect(cd->haptic, cd->haptic_left_right_effect);
    }
  }
  else
  {
    const float strength =
      static_cast<float>(std::max(cd->rumble_intensity[0], cd->rumble_intensity[1])) * (1.0f / 65535.0f);
    if (strength > 0.0f)
      g_dyn_sdl.SDL_PlayHapticRumble(cd->haptic, strength, DURATION);
    else
      g_dyn_sdl.SDL_StopHapticRumble(cd->haptic);
  }
}

std::unique_ptr<InputSource> InputSource::CreateSDLSource()
{
  return std::make_unique<SDLInputSource>();
}

std::unique_ptr<ForceFeedbackDevice> SDLInputSource::CreateForceFeedbackDevice(std::string_view device, Error* error)
{
  const auto it = ResolveDevice(device);
  if (it == m_controllers.end())
  {
    Error::SetStringFmt(error, "No SDL_Joystick for {}", device);
    return nullptr;
  }

  SDL_Joystick* const joystick = it->joystick;
  SDL_Haptic* haptic = g_dyn_sdl.SDL_OpenHapticFromJoystick(joystick);
  if (!haptic)
  {
    Error::SetStringFmt(error, "Haptic is not supported on {} ({})", device, g_dyn_sdl.SDL_GetJoystickName(joystick));
    return nullptr;
  }

  return std::unique_ptr<SDLForceFeedbackDevice>(new SDLForceFeedbackDevice(joystick, haptic));
}

SDLForceFeedbackDevice::SDLForceFeedbackDevice(SDL_Joystick* joystick, SDL_Haptic* haptic) : m_haptic(haptic)
{
  std::memset(&m_constant_effect, 0, sizeof(m_constant_effect));
}

SDLForceFeedbackDevice::~SDLForceFeedbackDevice()
{
  if (m_haptic)
  {
    DestroyEffects();

    g_dyn_sdl.SDL_CloseHaptic(m_haptic);
    m_haptic = nullptr;
  }
}

void SDLForceFeedbackDevice::CreateEffects(SDL_Joystick* joystick)
{
  constexpr u32 length = 10000; // 10 seconds since NFS games seem to not issue new commands while rotating.

  const u32 features = g_dyn_sdl.SDL_GetHapticFeatures(m_haptic);
  if (features & SDL_HAPTIC_CONSTANT)
  {
    m_constant_effect.type = SDL_HAPTIC_CONSTANT;
    m_constant_effect.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
    m_constant_effect.constant.length = length;

    m_constant_effect_id = g_dyn_sdl.SDL_CreateHapticEffect(m_haptic, &m_constant_effect);
    if (m_constant_effect_id < 0)
      ERROR_LOG("SDL_HapticNewEffect() for constant failed: {}", g_dyn_sdl.SDL_GetError());
  }
  else
  {
    WARNING_LOG("Constant effect is not supported on '{}'", g_dyn_sdl.SDL_GetJoystickName(joystick));
  }
}

void SDLForceFeedbackDevice::DestroyEffects()
{
  if (m_constant_effect_id >= 0)
  {
    if (m_constant_effect_running)
    {
      g_dyn_sdl.SDL_StopHapticEffect(m_haptic, m_constant_effect_id);
      m_constant_effect_running = false;
    }
    g_dyn_sdl.SDL_DestroyHapticEffect(m_haptic, m_constant_effect_id);
    m_constant_effect_id = -1;
  }
}

template<typename T>
[[maybe_unused]] static u16 ClampU16(T val)
{
  return static_cast<u16>(std::clamp<T>(val, 0, 65535));
}

template<typename T>
[[maybe_unused]] static u16 ClampS16(T val)
{
  return static_cast<s16>(std::clamp<T>(val, -32768, 32767));
}

void SDLForceFeedbackDevice::SetConstantForce(s32 level)
{
  if (m_constant_effect_id < 0)
    return;

  const s16 new_level = ClampS16(level);
  if (m_constant_effect.constant.level != new_level)
  {
    m_constant_effect.constant.level = new_level;
    if (g_dyn_sdl.SDL_UpdateHapticEffect(m_haptic, m_constant_effect_id, &m_constant_effect) != 0)
      ERROR_LOG("SDL_HapticUpdateEffect() for constant failed: {}", g_dyn_sdl.SDL_GetError());
  }

  if (!m_constant_effect_running)
  {
    if (g_dyn_sdl.SDL_RunHapticEffect(m_haptic, m_constant_effect_id, SDL_HAPTIC_INFINITY) == 0)
      m_constant_effect_running = true;
    else
      ERROR_LOG("SDL_HapticRunEffect() for constant failed: {}", g_dyn_sdl.SDL_GetError());
  }
}

void SDLForceFeedbackDevice::DisableForce(Effect force)
{
  switch (force)
  {
    case Effect::Constant:
    {
      if (m_constant_effect_running)
      {
        g_dyn_sdl.SDL_StopHapticEffect(m_haptic, m_constant_effect_id);
        m_constant_effect_running = false;
      }
    }
    break;

    default:
      break;
  }
}
