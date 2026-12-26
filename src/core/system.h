// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "settings.h"
#include "types.h"

#include "util/image.h"

#include "common/move_only_function.h"

#include <array>
#include <ctime>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Threading {
class ThreadHandle;
}

class CDImage;
class Error;
struct PerformanceStatList;
class StateWrapper;
class SocketMultiplexer;

enum class GPUVSyncMode : u8;

class Controller;

class GPUTexture;
class INISettingsInterface;
class SettingsAccessor;
class MediaCapture;
enum class MediaCaptureBackend : u8;
enum class MediaCaptureMode : u8;

namespace GameDatabase {
struct Entry;
}
namespace GameList {
struct Entry;
}

struct SystemBootParameters
{
  SystemBootParameters();
  SystemBootParameters(const SystemBootParameters&);
  SystemBootParameters(SystemBootParameters&&);
  SystemBootParameters(std::string path_);
  ~SystemBootParameters();

  std::string path;
  std::string save_state;
  std::string override_exe;
  u32 media_subimage_index = 0;

  std::optional<bool> override_fast_boot;
  std::optional<bool> override_fullscreen;
  std::optional<bool> override_start_paused;
  std::optional<MediaCaptureMode> start_media_capture;

  bool load_image_to_ram = false;
  bool ignore_missing_subchannel = false;
  bool force_software_renderer = false;
  bool disable_achievements_hardcore_mode = false;
};

struct SaveStateInfo
{
  std::string path;
  std::time_t timestamp;
  s32 slot;
  bool global;
};

struct ExtendedSaveStateInfo
{
  std::string title;
  std::string serial;
  std::string media_path;
  std::string exe_override;
  std::time_t timestamp;

  Image screenshot;

  /// Returns the path to boot to load this state: the disc, or the executable when no disc was inserted.
  ALWAYS_INLINE const std::string& GetBootPath() const { return media_path.empty() ? exe_override : media_path; }
};

struct MediaChangeEntry
{
  std::string title;
  std::string path;
  std::string icon_path;
  u32 subimage_index;
  bool is_current;
};

namespace System {

enum : s32
{
  PER_GAME_SAVE_STATE_SLOTS = 10,
  GLOBAL_SAVE_STATE_SLOTS = 10
};

enum : TickCount
{
  MASTER_CLOCK = 44100 * 0x300 // 33868800Hz or 33.8688MHz, also used as CPU clock
};

// IsValid() and IsValidOrInitializing() check ranges of this enum, keep the order.
enum class State : u8
{
  Shutdown,
  Starting,
  Running,
  Paused,
  Resetting,
  Stopping,
};

enum class BootMode : u8
{
  None,
  FullBoot,
  FastBoot,
  BootEXE,
  BootPSF,
  ReplayGPUDump,
};

enum class BootResult : u8
{
  Success,
  Failure,
  MissingBIOS,
};

enum class Taint : u8
{
  CPUOverclock,
  CDROMReadSpeedup,
  CDROMSeekSpeedup,
  ForceFrameTimings,
  ExpandedRAM,
  Cheats,
  Patches,
  MemoryCardMismatch,
  ExpandedVRAM,
  MaxCount,
};

/// Returns true if the path is a disc image that we can load.
bool IsDiscPath(std::string_view path);

/// Returns true if the path is a PlayStation executable we can inject.
bool IsExePath(std::string_view path);

/// Returns true if the path is a Portable Sound Format file we can uncompress/load.
bool IsPsfPath(std::string_view path);

/// Returns true if the path is a GPU dump that we can replay.
bool IsGPUDumpPath(std::string_view path);

/// Returns true if the path is one we can load.
bool IsLoadablePath(std::string_view path);

/// Returns true if the path is a save state.
bool IsSaveStatePath(std::string_view path);

/// Returns the preferred console type for a disc.
ConsoleRegion GetConsoleRegionForDiscRegion(DiscRegion region);

std::string GetExecutableNameForImage(CDImage* cdi, bool strip_subdirectories);
bool ReadExecutableFromImage(CDImage* cdi, std::string* out_executable_name, std::vector<u8>* out_executable_data);

std::string GetGameHashId(GameHash hash);
bool GetGameDetailsFromImage(CDImage* cdi, std::string* out_id, GameHash* out_hash,
                             std::optional<std::array<u8, 16>>* out_achievements_hash,
                             std::pair<u32, u32>* out_entry_point = nullptr);
GameHash GetGameHashFromFile(const char* path);
GameHash GetGameHashFromBuffer(const std::string_view path, const std::span<const u8> data);
DiscRegion GetRegionForSerial(const std::string_view serial);
DiscRegion GetRegionFromSystemArea(CDImage* cdi);
DiscRegion GetRegionForImage(CDImage* cdi);
DiscRegion GetRegionForExe(const char* path);
DiscRegion GetRegionForPsf(const char* path);

/// Returns the path for the game settings ini file for the specified serial.
std::string GetGameSettingsPath(std::string_view game_serial, bool ignore_disc_set);

/// Returns true if separate disc settings should be used for the specified serial.
bool ShouldUseSeparateDiscSettingsForSerial(std::string_view game_serial);

/// Returns the loaded interface for the game settings ini file for the specified serial.
/// If quiet is true, no log messages will be emitted.
bool GetGameSettingsInterface(INISettingsInterface* sif, const GameDatabase::Entry* dbentry, std::string_view serial,
                              bool quiet);
std::unique_ptr<INISettingsInterface> GetGameSettingsInterface(const GameDatabase::Entry* dbentry,
                                                               std::string_view serial, bool quiet);

/// Returns the path for the input profile ini file with the specified name (may not exist).
std::string GetInputProfilePath(std::string_view name);

State GetState();
bool IsRunning();
bool IsPaused();
bool IsShutdown();
bool IsValid();
bool IsValidOrInitializing();
bool IsExecuting();
bool IsReplayingGPUDump();
size_t GetGPUDumpFrameCount();

bool IsStartupCancelled();
void CancelPendingStartup();
void InterruptExecution();

ConsoleRegion GetRegion();
bool IsPALRegion();

/// Taints - flags that are set on the system and only cleared on reset.
std::string_view GetTaintDisplayName(Taint taint);
const char* GetTaintName(Taint taint);
bool HasTaint(Taint taint);
void SetTaint(Taint taint);

ALWAYS_INLINE_RELEASE TickCount ScaleTicksToOverclock(TickCount ticks)
{
  if (!g_settings.cpu_overclock_active)
    return ticks;

  return static_cast<TickCount>(((static_cast<u64>(static_cast<u32>(ticks)) * g_settings.cpu_overclock_numerator) +
                                 (g_settings.cpu_overclock_denominator - 1)) /
                                g_settings.cpu_overclock_denominator);
}

ALWAYS_INLINE_RELEASE TickCount UnscaleTicksToOverclock(TickCount ticks, TickCount* remainder)
{
  if (!g_settings.cpu_overclock_active)
    return ticks;

  const u64 num =
    (static_cast<u32>(ticks) * static_cast<u64>(g_settings.cpu_overclock_denominator)) + static_cast<u32>(*remainder);
  const TickCount t = static_cast<u32>(num / g_settings.cpu_overclock_numerator);
  *remainder = static_cast<u32>(num % g_settings.cpu_overclock_numerator);
  return t;
}

/// Scales base clock ticks for overclocking, saturating at the largest TickCount. Event delays are 32-bit CPU ticks,
/// so at high overclocks, multi-second delays such as CD-ROM spin-ups or the memory card save delay no longer fit.
/// Saturating only shortens those delays, and only near the overclock limit, which games don't notice.
ALWAYS_INLINE_RELEASE TickCount ScaleAndClampTicksToOverclock(TickCount ticks)
{
  if (!g_settings.cpu_overclock_active)
    return ticks;

  return static_cast<TickCount>(
    std::min<u64>(((static_cast<u64>(static_cast<u32>(ticks)) * g_settings.cpu_overclock_numerator) +
                   (g_settings.cpu_overclock_denominator - 1)) /
                    g_settings.cpu_overclock_denominator,
                  static_cast<u64>(std::numeric_limits<TickCount>::max())));
}

/// Converts CPU ticks back to base clock ticks, rounding up so that rescaling never undershoots.
ALWAYS_INLINE_RELEASE TickCount UnscaleTicksToOverclock(TickCount ticks)
{
  if (!g_settings.cpu_overclock_active)
    return ticks;

  return static_cast<TickCount>(((static_cast<u64>(static_cast<u32>(ticks)) * g_settings.cpu_overclock_denominator) +
                                 (g_settings.cpu_overclock_numerator - 1)) /
                                g_settings.cpu_overclock_numerator);
}

TickCount GetTicksPerSecond();
/// Updates everything that depends on the CPU clock speed, after g_settings changed it from the given ratio.
void UpdateOverclock(u32 old_numerator, u32 old_denominator, bool old_active);

GlobalTicks GetGlobalTickCounter();
u32 GetFrameNumber();
u32 GetInternalFrameNumber();

const std::string& GetGameTitle();
const std::string& GetGameSerial();
const std::string& GetGamePath();
const std::string& GetExeOverride();
const GameDatabase::Entry* GetGameDatabaseEntry();
GameHash GetGameHash();
bool IsRunningGameCustomTitle();
bool IsRunningUnknownGame();
bool IsUsingKnownPS1BIOS();
BootMode GetBootMode();

/// Returns true once the game's boot executable has started, i.e. the BIOS is no longer running.
bool IsGameStarted();

/// Returns the entry point of the boot executable on the current disc, or 0xFFFFFFFF if unknown.
u32 GetGameEntryPC();

/// Returns true if the specified address/instruction is the entry point of the boot executable.
bool IsGameEntryPoint(u32 pc, u32 instruction_bits);

/// Marks the game as started, called when the entry point is executed or executables are sideloaded.
void SetGameStarted();
void ChangeExeOverrideAndReset(std::string path);
bool ChangeGPUDump(std::string new_path);

/// Returns the time elapsed in the current play session.
u64 GetSessionPlayedTime();

/// Populates a game list entry struct with information from the currently-running game.
bool PopulateGameListEntryFromCurrentGame(GameList::Entry* entry, Error* error);

void GetLatencyStats(PerformanceStatList& stats);

/// Visits settings which are not stored in Settings, for restoring defaults and copying to game settings.
void SerializeSettings(SettingsAccessor& intf);

/// Reloads settings, and applies any changes present.
void ApplySettings(bool display_osd_messages);

/// Reloads settings if the given path matches any of the currently active layers.
/// If reload_post_processing is set and the path is the running game's settings, post-processing is reloaded too.
void ReloadSettingsForPath(std::string_view path, bool reload_post_processing = false);

/// Updates the variables in the EmuFolders namespace, reloading subsystems if needed.
void UpdateFolderPaths();

/// Reloads input sources.
void ReloadInputSources();

/// Reloads input bindings.
void ReloadInputBindings();

/// Reloads only controller settings.
void UpdateControllerSettings();

BootResult BootSystem(SystemBootParameters parameters, Error* error);
void PauseSystem(bool paused);
void ResetSystem();

/// Returns true if the system can be paused, i.e. not subject to achievement restrictions.
bool CanPauseSystem(bool display_message);

/// Returns the maximum size of a save state for the current configuration and hardware. Call on the core thread.
/// Memory states (rewind/runahead) exclude VRAM and the texture cache, which the GPU backend stores separately.
/// Runahead states (is_rollback) also include PGXP state.
size_t GetMaxSaveStateSize(bool memory_state, bool is_rollback);

/// Loads state from the specified path.
std::optional<bool> LoadState(const char* path, Error* error, bool save_undo_state, bool force_update_display);
bool SaveState(std::string path, Error* error, bool backup_existing_save, bool ignore_memcard_busy,
               MoveOnlyFunction<void(bool, const Error& error)> completion_callback = {});
bool SaveResumeState(Error* error);

/// Saves/load state to/from slot.
void LoadStateFromSlot(bool global, s32 slot);
void SaveStateToSlot(bool global, s32 slot);

/// State data access, use with care as the media path is not updated.
bool SaveStateDataToBuffer(std::span<u8> data, size_t* data_size, Error* error);

/// Returns true if global states should be include in the slot list.
bool AreGlobalSaveStatesEnabled();

/// Runs the VM until the CPU execution is canceled.
void Execute();

void SingleStepCPU();

/// Sets target emulation speed.
float GetTargetSpeed();
float GetAudioNominalRate();

/// Returns true if fast forwarding or slow motion is currently active.
bool IsRunningAtNonStandardSpeed();

/// Adjusts the throttle frequency, i.e. how many times we should sleep per second.
float GetVideoFrameRate();
void SetVideoFrameRate(float frequency);

// Access controllers for simulating input.
Controller* GetController(u32 slot);
bool HasMemoryCard(u32 slot);
bool IsSavingMemoryCards();

/// Swaps memory cards in slot 1/2.
void SwapMemoryCards();

/// Dumps RAM to a file.
bool DumpRAM(std::string path, Error* error);

/// Dumps video RAM to a file.
bool DumpVRAM(std::string path, Error* error);

/// Dumps sound RAM to a file.
bool DumpSPURAM(std::string path, Error* error);

/// Inserts the specified disc image, switching to the specified subimage for multi-disc images (e.g. m3u).
/// If the path is the same as the current media, only the subimage is switched.
bool InsertMedia(const char* path, u32 subimage_index = 0);
void RemoveMedia();

/// Sets whether the CD-ROM lid is manually controlled, and if so, whether it is open.
void SetCDROMLidState(bool manual_control, bool manual_state);

/// Returns the list of discs that the current media can be changed to, i.e. the subimages for multi-disc images,
/// otherwise the other discs in the game list from the same disc set. Must be called on the core thread.
std::vector<MediaChangeEntry> GetMediaChangeList(bool localized_titles);

/// Switches to the previous/next subimage or disc in the disc set, if any.
bool SwitchToPreviousDisc(bool display_osd_message);
bool SwitchToNextDisc(bool display_osd_message);

/// Updates throttler.
void UpdateSpeedLimiterState();

/// Toggles fast forward state.
bool IsFastForwardEnabled();
void SetFastForwardEnabled(bool enabled);

/// Toggles turbo state.
bool IsTurboEnabled();
void SetTurboEnabled(bool enabled);

/// Toggles rewind state. States newer than the current position are discarded when rewinding stops.
bool IsRewinding();
void SetRewindState(bool enabled);

/// Returns the current and furthest possible distance from where rewinding started, or false if not rewinding.
bool GetRewindProgress(float* seconds_behind, float* max_seconds_behind);

void FrameStep();

/// Returns the path to a save state file. Specifying an index of -1 is the "resume" save state.
std::string GetGameSaveStatePath(std::string_view serial, s32 slot);

/// Returns the path to a save state file. Specifying an index of -1 is the "resume" save state.
std::string GetGlobalSaveStatePath(s32 slot);

/// Returns the most recent resume save state.
std::string GetMostRecentResumeSaveStatePath();

/// Powers off the system, optionally saving the resume state.
void ShutdownSystem(bool save_resume_state);

/// Waits for all asynchronous state saves to complete.
void FlushSaveStates();

/// Returns true if an undo load state exists.
bool CanUndoLoadState();

/// Returns save state info for the undo slot, if present.
std::optional<ExtendedSaveStateInfo> GetUndoSaveStateInfo();

/// Undoes a load state, i.e. restores the state prior to the load.
void UndoLoadState();

/// Returns a list of save states for the specified game code.
std::vector<SaveStateInfo> GetAvailableSaveStates(std::string_view serial);

/// Returns save state info if present. If serial is null or empty, assumes global state.
std::optional<SaveStateInfo> GetSaveStateInfo(std::string_view serial, s32 slot);

/// Returns save state info from opened save state stream.
std::optional<ExtendedSaveStateInfo> GetExtendedSaveStateInfo(const char* path, Error* error,
                                                              bool* out_exists = nullptr);

/// Deletes save states for the specified game code. If resume is set, the resume state is deleted too.
void DeleteSaveStates(std::string_view serial, bool resume);

/// Returns the path to the memory card for the specified game, considering game settings.
std::string GetGameMemoryCardPath(std::string_view save_title, std::string_view serial, std::string_view path, u32 slot,
                                  MemoryCardType* out_type = nullptr);

/// Returns intended output volume considering fast forwarding.
u8 GetAudioOutputVolume();
void UpdateVolume();

/// Callback for when a screenshot has finished saving. May execute on a worker thread.
using ScreenshotSavedCallback = void (*)(void* callback_data, bool success, const std::string& path,
                                         const Error& error);

/// Saves a screenshot to the specified file. If no file name is provided, one will be generated automatically.
void SaveScreenshot(std::string path = {}, ScreenshotSavedCallback callback = nullptr, void* callback_data = nullptr);

/// Starts/stops GPU dump/trace recording.
bool StartRecordingGPUDump(const char* path = nullptr, u32 num_frames = 1);
void StopRecordingGPUDump();

/// Returns the path that a new media capture would be saved to by default. Safe to call from any thread.
std::string GetNewCapturePath(const std::string& directory, const std::string_view title, CaptureFileNameFormat format,
                              std::string_view extension);
std::string GetNewMediaCapturePath(const std::string_view title, const std::string_view container);
MediaCaptureBackend GetConfiguredMediaCaptureBackend();
std::string GetConfiguredMediaCaptureContainerForMode(MediaCaptureMode mode);

/// Socket multiplexer shared by the GDB server and serial port, created on first use. Call on the core thread.
/// Don't store the pointer, release destroys the multiplexer once there are no open sockets.
SocketMultiplexer* GetSocketMultiplexer(Error* error);
void ReleaseSocketMultiplexer();

/// Current media capture (if active).
MediaCapture* GetMediaCapture();

/// Media capture (video and/or audio). If no path is provided, one will be generated automatically.
bool StartMediaCapture(MediaCaptureMode mode, std::string path = {});
void StopMediaCapture();

/// Connects the serial port as a link cable server or client, or a raw TCP server, until it is disconnected or the
/// system is shut down. Only has an effect when the link mode in the settings is on demand. The configured address and
/// port are used if none is provided.
void StartLinkCableSession(SIOLinkMode mode, std::string address = {}, u16 port = 0);
void StopLinkCableSession();

/// Toggle Widescreen Hack and Aspect Ratio
void ToggleWidescreen();

/// Quick switch between software and hardware rendering.
void ToggleSoftwareRendering();

/// Resizes the render window to the display size, with an optional scale.
/// If the scale is set to 0, the internal resolution will be used, otherwise it is treated as a multiplier to 1x.
void RequestDisplaySize(float scale = 0.0f);

/// Returns the configured aspect ratio (not necessarily the active aspect ratio).
DisplayAspectRatio GetConfigurationAspectRatio();

/// Returns the path to a possible cover image for the current serial.
std::string GetImageForLoadingScreen(const std::string& game_path, bool fallback_to_achievement_game_icon = true);
std::string GetImageForLoadingScreen(const GameList::Entry& entry, bool fallback_to_achievement_game_icon = true);

//////////////////////////////////////////////////////////////////////////
// Memory Save States (Rewind and Runahead)
//////////////////////////////////////////////////////////////////////////
inline constexpr u32 REWIND_SCREENSHOT_WIDTH = 640;
inline constexpr u32 REWIND_SCREENSHOT_HEIGHT = 480;
inline constexpr size_t REWIND_SCREENSHOT_SIZE = REWIND_SCREENSHOT_WIDTH * REWIND_SCREENSHOT_HEIGHT * sizeof(u32);

struct RewindSlotMetadata
{
  u64 frame_number;
  std::span<u32> screenshot_data; // RGBA8
  u16 screenshot_width;
  u16 screenshot_height;
};

/// Returns the total memory used by each rewind slot, including VRAM and the screenshot. Call on the core thread.
size_t GetRewindSlotSize();

/// Returns the number of rewind slots which fit in the specified buffer size. Safe to call from any thread.
u32 GetRewindSlotCountForBufferSize(u32 buffer_size_mb, size_t slot_size);

/// Returns the total number of rewind slots.
u32 GetRewindSlotCount();

/// Returns the number of rewind slots which contain a state.
u32 GetAvailableRewindSlots();

/// Returns metadata for the given rewind slot. Slots are ordered from oldest to newest.
const RewindSlotMetadata& GetRewindSlotMetadata(u32 slot);

/// Ensures all rewind screenshots have been read back. NOTE: Must be called on the video thread.
void FlushRewindScreenshots();

/// Loads the given rewind slot, discarding any slots which are newer.
void LoadRewindSlot(u32 slot);

void ClearMemorySaveStates(bool reallocate_resources, bool recycle_textures);

/// Clears runahead states and recreates their textures, for when the internal resolution changes.
/// Rewind states only store native resolution VRAM, so they are kept.
void ReallocateRunaheadTextures(bool recycle_textures);

void SetRunaheadReplayFlag(bool is_analog_input);

} // namespace System

namespace Host {

/// Requests shut down of the current virtual machine.
void RequestSystemShutdown(bool allow_confirm, bool save_state, bool check_memcard_busy);

} // namespace Host
