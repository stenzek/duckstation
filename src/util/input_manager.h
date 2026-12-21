// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "common/move_only_function.h"
#include "common/settings_interface.h"
#include "common/types.h"

#include "window_info.h"

class Error;
class SmallStringBase;

struct ControllerInfo;

namespace Threading {
class Mutex;
}

/// Type of an input binding.
enum class InputBindingType : u8
{
  Unknown,
  Button,
  Axis,
  HalfAxis,
  Motor,           // Vibration motors, generic_mapping gets used for motor selection.
  LED,             // Status LEDs, e.g. analog/digital mode indicator.
  Pointer,         // Absolute pointer, does not receive any events, but is queryable.
  RelativePointer, // Receive relative mouse movement events, bind_index is offset by the axis.
  Device,          // Used for special-purpose device selection, e.g. force feedback.
  Macro,
};

enum class GenericInputBinding : u8;

struct InputBindingInfo
{
  ALWAYS_INLINE static bool IsEffectType(InputBindingType type)
  {
    return (type >= InputBindingType::Motor && type <= InputBindingType::LED);
  }

  const char* name;
  const char* display_name;
  InputBindingType bind_type;
  u16 bind_index;
  GenericInputBinding generic_mapping;
};

/// Generic input bindings. These roughly match a DualShock 4 or XBox One controller.
/// They are used for automatic binding to PS2 controller types, and for big picture mode navigation.
enum class GenericInputBinding : u8
{
  Unknown,

  DPadUp,
  DPadRight,
  DPadLeft,
  DPadDown,

  LeftStickUp,
  LeftStickRight,
  LeftStickDown,
  LeftStickLeft,
  L3,

  RightStickUp,
  RightStickRight,
  RightStickDown,
  RightStickLeft,
  R3,

  Triangle, // Y on XBox pads.
  Circle,   // B on XBox pads.
  Cross,    // A on XBox pads.
  Square,   // X on XBox pads.

  Select, // Share on DS4, View on XBox pads.
  Start,  // Options on DS4, Menu on XBox pads.
  System, // PS button on DS4, Guide button on XBox pads.

  L1, // LB on Xbox pads.
  L2, // Left trigger on XBox pads.
  R1, // RB on XBox pads.
  R2, // Right trigger on Xbox pads.

  LargeMotor, // Low frequency vibration.
  SmallMotor, // High frequency vibration.

  ModeLED, // Standard/alternate mode.

  Count,
};

struct InputSettingInfo
{
  enum class Type
  {
    Boolean,
    Integer,
    IntegerList,
    Float,
    String,
    Path,
  };

  Type type;
  const char* name;
  const char* display_name;
  const char* description;
  const char* default_value;
  const char* min_value;
  const char* max_value;
  const char* step_value;
  const char* format;
  const char* const* options;
  float multiplier;

  const char* StringDefaultValue() const;
  bool BooleanDefaultValue() const;
  s32 IntegerDefaultValue() const;
  s32 IntegerMinValue() const;
  s32 IntegerMaxValue() const;
  s32 IntegerStepValue() const;
  float FloatDefaultValue() const;
  float FloatMinValue() const;
  float FloatMaxValue() const;
  float FloatStepValue() const;

  void CopyValue(SettingsInterface* dest_si, const SettingsInterface& src_si, const char* section) const;
};

/// Class, or source of an input event.
enum class InputSourceType : u32
{
  Keyboard,
  Pointer,
#ifdef _WIN32
  DInput,
  XInput,
  RawInput,
#endif
  SDL,
  Count,
};

/// Subtype of a key for an input source.
enum class InputSubclass : u32
{
  None = 0,

  PointerButton = 0,
  PointerAxis = 1,

  ControllerButton = 0,
  ControllerAxis = 1,
  ControllerHat = 2,
  ControllerSensor = 3,
  ControllerMotor = 4,
  ControllerHaptic = 5,
  ControllerLED = 6,
};

enum class InputModifier : u32
{
  None = 0,
  Negate,   ///< Input * -1, gets the negative side of the axis
  FullAxis, ///< (Input * 0.5) + 0.5, uses both the negative and positive side of the axis together
};

/// A composite type representing a full input key which is part of an event.
union InputBindingKey
{
  struct
  {
    InputSourceType source_type : 4;
    u32 source_index : 8;             ///< controller number
    InputSubclass source_subtype : 3; ///< if 1, binding is for an axis and not a button (used for controllers)
    InputModifier modifier : 2;
    u32 invert : 1; ///< if 1, value is inverted prior to being sent to the sink
    u32 : 14;
    u32 data;
  };

  u64 bits;

  bool operator==(const InputBindingKey& k) const { return bits == k.bits; }
  bool operator!=(const InputBindingKey& k) const { return bits != k.bits; }

  /// Removes the direction bit from the key, which is used to look up the bindings for it.
  /// This is because negative bindings should still fire when they reach zero again.
  InputBindingKey MaskDirection() const
  {
    InputBindingKey r;
    r.bits = bits;
    r.modifier = InputModifier::None;
    r.invert = 0;
    return r;
  }
};
static_assert(sizeof(InputBindingKey) == sizeof(u64), "Input binding key is 64 bits");

/// Hashability for InputBindingKey
struct InputBindingKeyHash
{
  static std::size_t operator()(const InputBindingKey& k) { return std::hash<u64>{}(k.bits); }
};

/// State transition passed to binary input handlers.
enum class InputButtonEvent : s8
{
  Cancelled = -1,
  Released = 0,
  Pressed = 1,
};

/// Callback type for a binary event. Usually used for hotkeys.
/// NOTE: Intentionally uses copyable functions because actions can be applied separately to multiple bindings.
using InputButtonEventHandler = std::function<void(InputButtonEvent event)>;

/// Callback types for a normalized event. Usually used for pads.
/// NOTE: Intentionally uses copyable functions because actions can be applied separately to multiple bindings.
using InputAxisEventHandler = std::function<void(float value)>;

/// ------------------------------------------------------------------------
/// Event Handler Type
/// ------------------------------------------------------------------------
/// This class acts as an adapter to convert from normalized values to
/// binary values when the callback is a binary/button handler. That way
/// you don't need to convert float->bool in your callbacks.
using InputEventHandler = std::variant<InputAxisEventHandler, InputButtonEventHandler>;

/// Hotkeys are actions (e.g. toggle frame limit) which can be bound to keys or chords.
/// The handler receives Pressed when the full chord activates, Released when a key in an active
/// chord is released, and Cancelled when input routing or a longer chord suppresses the action.
struct HotkeyInfo
{
  const char* name;
  const char* category;
  const char* display_name;
  void (*handler)(InputButtonEvent event);
  bool activate_when_captured = false;
};

using GenericInputBindingMapping = std::vector<std::pair<GenericInputBinding, std::string>>;

/// Host mouse relative axes are X, Y, wheel horizontal, wheel vertical.
enum class InputPointerAxis : u8
{
  X,
  Y,
  WheelX,
  WheelY,
  Count
};

/// External input source class.
class InputSource;

/// Force feedback interface.
class ForceFeedbackDevice
{
public:
  enum class Effect
  {
    Constant,
  };

  virtual ~ForceFeedbackDevice();

  virtual void SetConstantForce(s32 level) = 0;

  virtual void DisableForce(Effect force) = 0;
};

namespace InputManager {

/// Section that input source configuration is stored in.
extern const char* const SOURCES_CONFIG_SECTION;

/// Used to determine the icons for controller buttons.
enum class GamepadButtonType : u8
{
  Unknown,
  Xbox,
  PlayStation,
  MaxCount
};

/// Maximum number of buttons that can be part of a chord.
inline constexpr u32 MAX_KEYS_PER_BINDING = 4;

/// Maximum number of output vibration motors per pad.
inline constexpr u32 MAX_MOTORS_PER_PAD = 2;

/// Minimum interval between vibration updates when the effect is continuous.
inline constexpr double VIBRATION_UPDATE_INTERVAL_SECONDS = 0.5; // 500ms

/// Maximum number of host mouse devices.
inline constexpr u32 MAX_POINTER_DEVICES = 8;
inline constexpr u32 MAX_POINTER_BUTTONS = 3;

/// Maximum number of software cursors. We allocate an extra two for controllers with
/// positioning data from the controller instead of a mouse.
inline constexpr u32 MAX_SOFTWARE_CURSORS = MAX_POINTER_DEVICES + 2;

/// Number of macro buttons per controller.
inline constexpr u32 NUM_MACRO_BUTTONS_PER_CONTROLLER = 8;

/// Can be used as a sentinel value.
inline constexpr InputBindingKey INVALID_BINDING_KEY = {.bits = 0xFFFFFFFFFFFFFFFFULL};

/// Converts an input class to a string.
const char* InputSourceToString(InputSourceType clazz);

/// Splits a chord into its components.
std::vector<std::string_view> SplitChord(std::string_view binding);

/// Splits a binding into its device (source) and binding.
bool SplitBinding(std::string_view binding, std::string_view* source, std::string_view* sub_binding);

/// Parses a pointer device string, i.e. tells you which pointer is specified.
std::optional<u32> GetIndexFromPointerBinding(std::string_view str);

/// Returns the device name for a pointer index (e.g. Pointer-0).
TinyString GetPointerDeviceName(u32 pointer_index);

/// Converts a key code from a human-readable string to an identifier.
std::optional<u32> ConvertHostKeyboardStringToCode(std::string_view str);

/// Converts a key code from an identifier to a human-readable string.
const char* ConvertHostKeyboardCodeToString(u32 code);

/// Converts a key code from an identifier to an icon which can be drawn.
const char* ConvertHostKeyboardCodeToIcon(u32 code);

/// Converts a native host key code to a USB key code.
std::optional<u32> ConvertHostNativeKeyCodeToKeyCode(u32 native_code);

/// Creates a key for a host-specific key code.
InputBindingKey MakeHostKeyboardKey(u32 key_code);

/// Creates a key for a host-specific button.
InputBindingKey MakePointerButtonKey(u32 index, u32 button_index);

/// Creates a key for a host-specific mouse relative event
/// (axis 0 = horizontal, 1 = vertical, 2 = wheel horizontal, 3 = wheel vertical).
InputBindingKey MakePointerAxisKey(u32 index, InputPointerAxis axis);

/// Converts a input key to a string.
SmallString ConvertInputBindingKeyToString(InputBindingType binding_type, InputBindingKey key);

/// Converts a chord of binding keys to a string.
SmallString ConvertInputBindingKeysToString(InputBindingType binding_type, const InputBindingKey* keys,
                                            size_t num_keys);

/// Represents a binding with icon fonts, if available.
/// Optionally maps icon fonts to a different style, e.g. xbox icons -> PS buttons.
using BindingIconMappingFunction = std::string_view (*)(std::string_view);
bool PrettifyInputBinding(SmallStringBase& binding, bool allow_icon, BindingIconMappingFunction mapper = nullptr);

/// Enumerates available devices. Returns a pair of the prefix (e.g. SDL-0) and the device name.
using DeviceList = std::vector<std::tuple<InputBindingKey, std::string, std::string>>;
DeviceList EnumerateDevices();

/// Enumerates available vibration motors at the time of call.
using DeviceEffectList = std::vector<std::pair<InputBindingType, InputBindingKey>>;
DeviceEffectList EnumerateDeviceEffects(std::optional<InputBindingType> type = std::nullopt,
                                        std::optional<InputBindingKey> for_device = std::nullopt);

/// Returns the number of pollable devices across all input sources.
u32 GetPollableDeviceCount();

/// Retrieves bindings that match the generic bindings for the specified device.
bool GetGenericBindingMapping(std::string_view device, GenericInputBindingMapping* mapping, Error* error = nullptr);

/// Synchronizes handlers with the current state of all registered bindings.
void SynchronizeBindingHandlerState();

/// Updates which devices poll their sensors, after the system starts or stops. Sensors with bindings are only polled
/// while a game is loaded, or every sensor while a binding capture with sensor mapping is running.
void UpdateSensorPolling();

/// Re-parses the config and registers all hotkey and pad bindings.
void ReloadBindings(const SettingsInterface& binding_si, const SettingsInterface& hotkey_binding_si);

/// Re-parses the sources part of the config and initializes any backends.
void ReloadSourcesAndBindings(const SettingsInterface& sources_si, const SettingsInterface& binding_si,
                              const SettingsInterface& hotkey_binding_si,
                              std::unique_lock<Threading::Mutex>& settings_lock);

/// Shuts down any enabled input sources.
void CloseSources();

/// Polls input sources for events (e.g. external controllers).
void PollSources();

/// Returns true if any bindings exist for the specified key.
/// Must be called on the core thread.
bool HasAnyBindingsForKey(InputBindingKey key);

/// Returns true if any bindings exist for the specified source + index.
/// Must be called on the core thread.
bool HasAnyBindingsForSource(InputBindingKey key);

/// Clears internal state for any binds with a matching source/index.
void ClearBindStateFromSource(InputBindingKey key);

/// Receives the progress of a binding capture on the core thread: the inputs in the binding so far, in the order they
/// joined, and whether the binding is complete.
using BindingCaptureCallback = MoveOnlyFunction<void(std::span<const InputBindingKey> keys, bool completed)>;

/// Captures a binding from the next input events, before the normal bindings see them, the same way for each frontend.
/// Inputs moved past a threshold join the binding as a chord, which is complete when one of them returns to rest. The
/// callback is called when an input joins, and when the binding is complete. Once complete, the capture keeps
/// tracking inputs until it's stopped. With continue_sequence, as for each step of binding several inputs in turn,
/// inputs still held from the previous capture are then ignored until they're released. Sensors are only polled and
/// captured when sensor mapping is enabled. Pointer events are only captured when mouse mapping is enabled and
/// capture_pointer is set, otherwise passing through, e.g. so the UI asking for a sequence can still be clicked. Only
/// one capture runs at a time, so this replaces any capture in progress. Core thread only.
void StartBindingCapture(BindingCaptureCallback callback, bool continue_sequence = false, bool capture_pointer = true);

/// Adds an input from a UI event, like a keyboard key, to the capture's binding. Core thread only.
void AddBindingCaptureKey(InputBindingKey key);

/// Completes the capture's binding now, as when an input from a UI event is released. Core thread only.
void CompleteBindingCapture();

/// Stops the capture. It can be called from the capture's callback. Core thread only.
void StopBindingCapture();

struct MacroSequenceAction;

/// Receives changes to pad binds on the core thread while recording a macro. The action's frames are counted from the
/// start of the recording, in frames of the running game, or 60hz if there isn't one. Tiny analog changes are dropped.
using MacroRecordingCallback = MoveOnlyFunction<void(const MacroSequenceAction& action)>;

/// Starts recording a macro. All input events except pointers are swallowed before the normal bindings see them, and
/// those matching the pad's binds are passed to the callback as bind values. Chord bindings are ignored. Replaces any
/// recording in progress. Can be called from any thread.
///
/// The bindings of the pad's binds are read from the settings interface now, and copied, because the recording happens
/// on the core thread, which can't safely read a settings interface owned by the caller (the editing layer in Qt, or
/// the base layer, which needs the settings lock). The interface is not used after this returns.
void StartMacroRecording(const SettingsInterface& si, std::string_view section, const ControllerInfo& cinfo,
                         MacroRecordingCallback callback);

/// Adds an input from a UI event, like a keyboard key, to the recording. Core thread only.
void AddMacroRecordingEvent(InputBindingKey key, float value, u64 timestamp);

/// Stops recording a macro. Can be called from any thread.
void StopMacroRecording();

/// Internal method used by pads to dispatch LED updates to input sources.
void SetPadLEDState(u32 pad_index, float intensity);

/// Internal method used by pads to dispatch vibration updates to input sources.
/// Intensity is normalized from 0 to 1.
void SetPadVibrationIntensity(u32 pad_index, u32 bind_index, float intensity);

/// Zeros all vibration intensities. Call when pausing.
/// The pad vibration state will internally remain, so that when emulation is unpaused, the effect resumes.
void PauseVibration();

/// Disables all vibration and LED effects. Call when stopping emulation.
void ClearEffects();

/// Forgets that the system was paused due to a controller disconnection. Call when resuming or stopping emulation.
void ClearPausingController();

/// Returns the number of currently-connected pointer devices.
u32 GetPointerCount();

/// Reads absolute pointer position.
std::pair<float, float> GetPointerAbsolutePosition(u32 index);

/// Updates absolute pointer position. Can call from UI thread, use when the host only reports absolute coordinates.
void UpdatePointerAbsolutePosition(u32 index, float x, float y, bool raw_input = false);

/// Resets the accumulated pointer movement. Use when pointer tracking was interrupted.
void ResetPointerRelativeDelta(u32 index);

/// Updates relative pointer position. Can call from the UI thread, use when host supports relative coordinate
/// reporting.
void UpdatePointerPositionRelativeDelta(u32 index, InputPointerAxis axis, float d);
void UpdatePointerWheelRelativeDelta(u32 index, InputPointerAxis axis, float d);

/// Updates host mouse mode (relative/cursor hiding).
void UpdateRelativeMouseMode();
void UpdateHostMouseMode();
bool IsRelativeMouseModeActive();

/// Returns the type of the last gamepad that was connected.
GamepadButtonType GetLastGamepadButtonType();

/// Sets the state of the specified macro button.
void SetMacroButtonState(u32 pad, u32 index, bool state);

/// One action of a macro sequence: either sets a bind to a value, or waits for a number of frames.
struct MacroSequenceAction
{
  static constexpr u32 WAIT_BIND_INDEX = 0xFFFFFFFFu;

  u32 bind_index; ///< Controller bind index to set, or WAIT_BIND_INDEX to wait.
  u32 frames;     ///< Number of frames to wait for.
  float value;    ///< Value to set the bind to.
};

/// Parses a macro sequence string, e.g. "Cross 4 Cross:0 Square:0.5". Invalid tokens are skipped.
std::vector<MacroSequenceAction> ParseMacroSequence(std::string_view str, const ControllerInfo& cinfo);

/// Converts a list of macro actions back to a string.
std::string FormatMacroSequence(std::span<const MacroSequenceAction> actions, const ControllerInfo& cinfo);

/// Converts bind changes from a recording, with frames counted from its start, to a sequence starting at the first
/// change. With release_held, binds which are still held at the end are released.
std::vector<MacroSequenceAction> ConvertRecordedMacroActions(std::span<const MacroSequenceAction> recorded,
                                                             bool release_held);

/// Converts the pre-sequence macro settings (binds joined with '&', pressure, toggle frequency) to a sequence.
/// The resulting sequence should be looped while the macro is active.
std::vector<MacroSequenceAction> ConvertLegacyMacroToSequence(std::string_view binds, float pressure, u32 frequency,
                                                              const ControllerInfo& cinfo);

/// Returns true if the raw input source is being used.
bool IsUsingRawInput();

/// Called when the application window gains or loses focus.
void OnApplicationBackgroundStateChanged(bool in_background);
bool IsApplicationInBackground();
void UpdateInputIgnoreState();

/// Restores default configuration.
void SetDefaultSourceConfig(SettingsInterface& si);

/// Clears all bindings for a given port.
void ClearPortBindings(SettingsInterface& si, u32 port);

/// Copies pad configuration from one interface (ini) to another.
void CopyConfiguration(SettingsInterface* dest_si, const SettingsInterface& src_si, bool copy_pad_config = true,
                       bool copy_source_config = true, bool copy_pad_bindings = true, bool copy_hotkey_bindings = true);

/// Performs automatic controller mapping with the provided list of generic mappings.
bool MapController(SettingsInterface& si, u32 controller, const GenericInputBindingMapping& mapping,
                   bool clear_existing_mappings, Error* error = nullptr);

/// Returns the name of the first physical device mapped to the emulated controller, "None", or "Multiple Devices".
std::string GetPhysicalDeviceForController(SettingsInterface& si, u32 controller);

/// Returns a list of input profiles available.
std::vector<std::string> GetInputProfileNames();

/// Creates a force feedback device interface for the specified source and device.
std::unique_ptr<ForceFeedbackDevice> CreateForceFeedbackDevice(const std::string_view device, Error* error = nullptr);

} // namespace InputManager

namespace Core {

/// Returns a list of all hotkeys.
std::span<const HotkeyInfo> GetHotkeyList();

} // namespace Core