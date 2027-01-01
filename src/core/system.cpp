// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "system.h"
#include "achievements.h"
#include "bios.h"
#include "bus.h"
#include "cdrom.h"
#include "cheats.h"
#include "controller.h"
#include "core.h"
#include "core_audio_stream.h"
#include "core_private.h"
#include "cpu_code_cache.h"
#include "cpu_core.h"
#include "cpu_pgxp.h"
#include "discord_presence.h"
#include "dma.h"
#include "fullscreenui.h"
#include "game_database.h"
#include "game_list.h"
#include "gdb_server.h"
#include "gpu.h"
#include "gpu_backend.h"
#include "gpu_dump.h"
#include "gpu_hw_texture_cache.h"
#include "gte.h"
#include "host.h"
#include "imgui_overlays.h"
#include "interrupt_controller.h"
#include "mdec.h"
#include "memory_card.h"
#include "pad.h"
#include "pcdrv.h"
#include "performance_counters.h"
#include "pio.h"
#include "psf_loader.h"
#include "save_state_version.h"
#include "sio.h"
#include "sound_effect_manager.h"
#include "spu.h"
#include "system_private.h"
#include "timers.h"
#include "video_presenter.h"
#include "video_thread.h"

#include "util/cd_image.h"
#include "util/compress_helpers.h"
#include "util/gpu_device.h"
#include "util/http_downloader.h"
#include "util/imgui_manager.h"
#include "util/ini_settings_interface.h"
#include "util/input_manager.h"
#include "util/iso_reader.h"
#include "util/media_capture.h"
#include "util/postprocessing.h"
#include "util/sockets.h"
#include "util/state_wrapper.h"
#include "util/translation.h"

#include "common/align.h"
#include "common/binary_reader_writer.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/layered_settings_interface.h"
#include "common/log.h"
#include "common/md5_digest.h"
#include "common/memmap.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/threading.h"
#include "common/time_helpers.h"
#include "common/timer.h"

#include "IconsEmoji.h"
#include "IconsFontAwesome.h"
#include "IconsPromptFont.h"

#include "fmt/chrono.h"
#include "fmt/format.h"
#include "xxhash.h"

#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <limits>

LOG_CHANNEL(System);

// #define PROFILE_MEMORY_SAVE_STATES 1

SystemBootParameters::SystemBootParameters() = default;

SystemBootParameters::SystemBootParameters(const SystemBootParameters&) = default;

SystemBootParameters::SystemBootParameters(SystemBootParameters&& other) = default;

SystemBootParameters::SystemBootParameters(std::string path_) : path(std::move(path_))
{
}

SystemBootParameters::~SystemBootParameters() = default;

namespace System {

static constexpr float PRE_FRAME_SLEEP_UPDATE_INTERVAL = 1.0f;
static constexpr double VSYNC_PRESENT_MARGIN_MS = 2.0; // Initial target gap between a frame's present time and vblank.
static constexpr double VSYNC_PRESENT_MARGIN_STEP_MS = 1.0; // Margin increase for each missed vblank.
static constexpr u32 VSYNC_MISS_PENALTY = 30;               // Added for each vblank missed at the maximum margin.
static constexpr u32 VSYNC_MISS_LIMIT = 300;                // Switches to mailbox at this value, drops by 1 per frame.
static constexpr double VSYNC_PHASE_LOCK_TIMEOUT = 1.0;     // Ignore vblank times older than this, in seconds.
static constexpr const char FALLBACK_EXE_NAME[] = "PSX.EXE";
static constexpr u32 MAX_SKIPPED_DUPLICATE_FRAME_COUNT = 2; // 20fps minimum
static constexpr u32 MAX_SKIPPED_TIMEOUT_FRAME_COUNT = 1;   // 30fps minimum
static constexpr u8 MEMORY_CARD_FAST_FORWARD_FRAMES = 30;
static constexpr u8 LOADING_FAST_FORWARD_ENTER_FRAMES = 15; // Frames without a flip before fast forwarding.
static constexpr u8 LOADING_FAST_FORWARD_IDLE_FRAMES = 120; // Frames without CD data before giving up.
static constexpr u32 INVALID_GAME_ENTRY_PC = 0xFFFFFFFFu;

namespace {

struct SaveStateBuffer
{
  std::string serial;
  std::string title;
  std::string media_path;
  std::string exe_override;
  u32 media_subimage_index;
  u32 version;
  Image screenshot;
  DynamicHeapArray<u8> state_data;
  size_t state_size;
};

struct UndoSaveStateBuffer : public SaveStateBuffer
{
  time_t timestamp;
};

struct RewindScreenshotDownloadTexture
{
  std::unique_ptr<GPUDownloadTexture> texture;
  u32 destination_slot = INVALID_REWIND_SLOT;
};

struct RewindVideoThreadState
{
  static constexpr size_t NUM_DOWNLOAD_TEXTURES = 4;

  std::unique_ptr<GPUTexture> render_texture;
  std::array<RewindScreenshotDownloadTexture, NUM_DOWNLOAD_TEXTURES> download_textures;
  u8 next_download_texture = 0;
};

} // namespace

static const SettingsInterface& GetInputSourceSettingsLayer(std::unique_lock<Threading::Mutex>& lock);
static const SettingsInterface& GetControllerSettingsLayer(std::unique_lock<Threading::Mutex>& lock);
static const SettingsInterface& GetHotkeySettingsLayer(std::unique_lock<Threading::Mutex>& lock);

static std::string GetExecutableNameForImage(IsoReader& iso, bool strip_subdirectories);
static bool ReadExecutableFromImage(IsoReader& iso, std::string* out_executable_name,
                                    std::vector<u8>* out_executable_data);
static GameHash GetGameHashFromBuffer(std::string_view exe_name, std::span<const u8> exe_buffer,
                                      const IsoReader::ISOPrimaryVolumeDescriptor& iso_pvd, u32 track_1_length);

/// Returns the achievements game hash for a given executable.
static std::optional<Achievements::GameHash> GetAchievementsHash(const std::string& executable_name,
                                                                 const std::vector<u8>& executable_data);

/// Settings that are looked up on demand.
static bool ShouldStartFullscreen();
static bool ShouldStartPaused();

/// Checks for settings changes, std::move() the old settings away for comparing beforehand.
static void CheckForSettingsChanges(const Settings& old_settings);
static void CheckForMemorySizeChanges(bool booting);
static void SetTaintsFromSettings();
static void WarnAboutStateTaints(u32 state_taints);
static void WarnAboutUnsafeSettings();
static void LogUnsafeSettingsToConsole(const SmallStringBase& messages);

static bool Initialize(std::unique_ptr<CDImage> disc, DiscRegion disc_region, bool force_software_renderer,
                       std::optional<bool> start_fullscreen, Error* error);
static bool LoadBIOS(bool* using_auto_select, Error* error);
static std::string GetBIOSTitle();
static bool SetBootMode(BootMode new_boot_mode, DiscRegion disc_region, bool* missing_bios, Error* error);
static void ResetGameStarted();
static void ClearRunningGame();
static void DestroySystem();

static bool StartMediaCapture(MediaCaptureMode mode, std::string path, u32 video_width, u32 video_height);
static void StopMediaCapture(std::unique_ptr<MediaCapture> cap);

/// Returns true if boot is being fast forwarded.
static bool IsFastForwardingBoot();

/// Updates the throttle period, call when target emulation speed changes.
static void UpdateThrottlePeriod();
static void ResetThrottler();

/// Throttles the system, i.e. sleeps until it's time to execute the next frame.
static void Throttle(Timer::Value current_time, Timer::Value sleep_until);
static void AccumulatePreFrameSleepTime(Timer::Value current_time);

/// Adjusts the throttler so that frames are presented shortly before vblank, when using blocking vsync.
/// See the comment above the implementation for how this works.
static void LockThrottlerToVBlank(Timer::Value current_time);

static void UpdateDisplayVSync();
static void InhibitScreensaver(bool inhibit);

static void ClearSettingsLayers();
static bool UpdateGameSettingsLayer(std::unique_lock<Threading::Mutex> lock);
static void UpdateInputSettingsLayer(std::string input_profile_name, std::unique_lock<Threading::Mutex> lock);
static void UpdateRunningGame(const std::string& path, CDImage* image, bool booting);
static bool CheckForRequiredSubQ(Error* error);
static bool ChangeMedia(const std::string& path, u32 subimage_index, Error* error);
static bool SwitchDiscFromSet(s32 direction, bool show_osd_message);
static std::string_view GetCurrentGameSaveTitle();

static void UpdateControllers();
static void ResetControllers();
static void UpdateMemoryCards();
static std::string GetMemoryCardPathForSlot(u32 slot, MemoryCardType type);
static void UpdateMultitaps();

static std::string GetBootPathFromSaveState(const char* path);
static bool SaveUndoLoadState();
static void UpdateMemorySaveStateSettings(bool recycle_textures);
static size_t GetMaxGPUMemoryStateSize();
static bool AllocateMemorySaveStates(u32 rewind_count, u32 runahead_count, Error* error);
static bool AllocateRunaheadTextures(bool recycle_old_textures);
static void FreeMemorySaveStateStorage(bool recycle_textures);
static void LoadMemoryState(MemorySaveState& mss, bool is_rollback, bool update_display);
static void SaveMemoryState(MemorySaveState& mss, bool is_rollback);
static MemorySaveState& AllocateRunaheadSaveState();
static MemorySaveState& GetFirstRunaheadSaveState();
static void ClearRunaheadSaveStates();
static void ClearRewindSaveStates();
static void UpdateRewindSaveInterval();
static u32 GetRewindSlotIndex(u32 slot);
static void SaveRewindState();
static void ResaveRewindStateForCurrentFrame();
static void DiscardRewindStatesAfter(u32 slot);
static void DoRewind();
static void AllocateRewindVideoThreadResources();
static void DestroyRewindVideoThreadResources();
static void ClearRewindScreenshot(u32 slot);
static void FlushRewindScreenshot(RewindScreenshotDownloadTexture& tex);
static bool LoadStateFromBuffer(const SaveStateBuffer& buffer, Error* error, bool update_display);
static bool LoadStateBufferFromFile(SaveStateBuffer* buffer, std::FILE* fp, Error* error, bool read_title,
                                    bool read_media_path, bool read_screenshot, bool read_data);
static bool ReadAndDecompressStateData(std::FILE* fp, std::span<u8> dst, u32 file_offset, size_t compressed_size,
                                       SAVE_STATE_HEADER::CompressionType method, Error* error);
static bool SaveStateToBuffer(SaveStateBuffer* buffer, Error* error, u32 screenshot_size = 256);
static bool SaveStateBufferToFile(const SaveStateBuffer& buffer, std::FILE* fp, Error* error,
                                  SaveStateCompressionMode compression_mode);
static u32 CompressAndWriteStateData(std::FILE* fp, std::span<const u8> src, SaveStateCompressionMode method,
                                     u32* header_type, Error* error);
static bool DoState(StateWrapper& sw, bool update_display);
static void DoMemoryState(StateWrapper& sw, MemorySaveState& mss, bool is_rollback, bool update_display);

static bool IsExecutionInterrupted();

static bool DoRunahead();

static void UpdateSessionTime(const std::string& prev_serial);

namespace {

struct StateVars
{
  TickCount ticks_per_second = 0;

  u32 frame_number = 0;
  u32 internal_frame_number = 0;

  ConsoleRegion region = ConsoleRegion::NTSC_U;
  State state = State::Shutdown;
  BootMode boot_mode = BootMode::None;

  bool system_executing = false;
  bool system_interrupted = false;
  bool frame_step_request = false;

  SIOLinkMode link_cable_session_mode = SIOLinkMode::OnDemand;
  u16 link_cable_session_port = 0;
  std::string link_cable_session_address;

  bool throttler_enabled = false;
  bool optimal_frame_pacing = false;
  bool skip_presenting_duplicate_frames = false;
  bool pre_frame_sleep = false;
  bool vsync_phase_lock = false;
  bool vsync_phase_snap = false;
  bool vsync_mailbox_fallback = false; // FIFO can't keep up, use mailbox until the system is shut down.
  u32 vsync_missed_vblank_count = 0;
  u32 vsync_miss_score = 0;
  u32 vsync_presents_per_frame = 1; // Host refreshes per frame when syncing to host.
  Timer::Value vsync_present_margin = 0;

  bool can_sync_to_host = false;
  bool syncing_to_host = false;

  bool fast_forward_enabled = false;
  bool turbo_enabled = false;

  bool runahead_replay_pending = false;
  u8 memory_card_fast_forward_frames = 0;
  bool loading_fast_forward = false;
  u8 frames_since_flip = 0;
  u8 frames_since_cd_data_read = 0;

  u32 skipped_frame_count = 0;
  u32 last_presented_internal_frame_number = 0;

  float video_frame_rate = 0.0f;
  float target_speed = 0.0f;

  Timer::Value frame_period = 0;
  Timer::Value next_frame_time = 0;

  Timer::Value frame_start_time = 0;
  Timer::Value last_active_frame_time = 0;
  Timer::Value pre_frame_sleep_time = 0;
  Timer::Value max_active_frame_time = 0;
  Timer::Value last_pre_frame_sleep_update_time = 0;

  std::unique_ptr<MediaCapture> media_capture;
  std::unique_ptr<GPUDump::Player> gpu_dump_player;

  u32 runahead_frames = 0;
  u32 runahead_replay_frames = 0;

  // Single allocation which backs all rewind and runahead states, including rewind screenshots.
  Common::unique_aligned_ptr<u8[]> memory_save_state_buffer;

  std::vector<MemorySaveState> runahead_save_states;
  u32 runahead_save_state_front = 0;
  u32 runahead_save_state_count = 0;

  // Number of frames between rewind saves, zero if rewind is inactive.
  u32 rewind_save_interval = 0;
  u32 rewind_save_counter = 0;
  bool rewind_screenshot_requested = false;

  std::vector<MemorySaveState> rewind_save_states;
  std::vector<RewindSlotMetadata> rewind_slot_metadata;
  u32 rewind_save_state_front = 0;
  u32 rewind_save_state_count = 0;

  // Only valid while the rewind hotkey is held. Newer states are kept until it is released.
  bool rewinding = false;
  u32 rewind_current_slot = 0;
  u32 rewind_start_frame_number = 0;
  u32 rewind_oldest_frame_number = 0;
  float rewind_position = 0.0f; // fractional slot
  Timer::Value rewind_start_time = 0;
  Timer::Value rewind_update_time = 0;

  const BIOS::ImageInfo* bios_image_info = nullptr;
  BIOS::ImageInfo::Hash bios_hash = {};
  ConsoleRegion auto_region = ConsoleRegion::NTSC_U;
  u32 taints = 0;

  std::string running_game_path;
  std::string running_game_serial;
  std::string running_game_title;
  std::string exe_override;
  const GameDatabase::Entry* running_game_entry = nullptr;
  GameHash running_game_hash = 0;
  bool running_game_custom_title = false;
  bool game_started = false;
  u32 game_entry_pc = INVALID_GAME_ENTRY_PC;
  u32 game_entry_instruction = 0;

  std::atomic_bool startup_cancelled{false};

  INISettingsInterface game_settings_interface;
  INISettingsInterface input_settings_interface;
  std::string input_profile_name;

  // temporary save state, created when loading, used to undo load state
  std::optional<UndoSaveStateBuffer> undo_load_state;

  // Used to track play time. We use a monotonic timer here, in case of clock changes.
  Timer::Value session_start_time = 0;

  std::unique_ptr<SocketMultiplexer> socket_multiplexer;

  // internal async task counters
  std::atomic_uint32_t outstanding_save_state_tasks{0};
};

} // namespace

ALIGN_TO_CACHE_LINE static StateVars s_state;

// Owned by the video thread.
ALIGN_TO_CACHE_LINE static RewindVideoThreadState s_rewind_video_state;

} // namespace System

bool System::AllocatePersistentMemory(Error* error)
{
  Timer timer;

  // Allocate JIT memory as soon as possible.
  if (!CPU::CodeCache::ProcessStartup(error))
    return false;

  // g_settings is not valid at this point, query global config directly.
  const bool export_shared_memory =
    Core::GetBoolSettingValue(Settings::HACKS_SECTION_NAME, "ExportSharedMemory", false);

  // Fastmem alloc *must* come after JIT alloc, otherwise it tends to eat the 4GB region after the executable on MacOS.
  if (!Bus::AllocateMemory(export_shared_memory, error))
  {
    CPU::CodeCache::ProcessShutdown();
    return false;
  }

  VERBOSE_LOG("Memory allocation took {} ms.", timer.GetTimeMilliseconds());
  return true;
}

void System::ReleasePersistentMemory()
{
  Bus::ReleaseMemory();
  CPU::CodeCache::ProcessShutdown();
}

System::State System::GetState()
{
  return s_state.state;
}

bool System::IsRunning()
{
  return s_state.state == State::Running;
}

ALWAYS_INLINE bool System::IsExecutionInterrupted()
{
  return s_state.state != State::Running || s_state.system_interrupted;
}

void System::CheckForAndExitExecution()
{
  if (IsExecutionInterrupted()) [[unlikely]]
  {
    s_state.system_interrupted = false;

    TimingEvents::CancelRunningEvent();
    CPU::ExitExecution();
  }
}

bool System::IsPaused()
{
  return s_state.state == State::Paused;
}

bool System::IsShutdown()
{
  return s_state.state == State::Shutdown;
}

bool System::IsValid()
{
  return (s_state.state >= State::Running && s_state.state <= State::Resetting);
}

bool System::IsValidOrInitializing()
{
  return (s_state.state >= State::Starting && s_state.state <= State::Resetting);
}

bool System::IsExecuting()
{
  DebugAssert(s_state.state != State::Shutdown);
  return s_state.system_executing;
}

bool System::IsReplayingGPUDump()
{
  return static_cast<bool>(s_state.gpu_dump_player);
}

size_t System::GetGPUDumpFrameCount()
{
  return s_state.gpu_dump_player ? s_state.gpu_dump_player->GetFrameCount() : 0;
}

bool System::IsStartupCancelled()
{
  return s_state.startup_cancelled.load(std::memory_order_acquire);
}

void System::CancelPendingStartup()
{
  if (s_state.state == State::Starting)
    s_state.startup_cancelled.store(true, std::memory_order_release);
}

void System::InterruptExecution()
{
  if (s_state.system_executing)
    s_state.system_interrupted = true;
}

ConsoleRegion System::GetRegion()
{
  return s_state.region;
}

bool System::IsPALRegion()
{
  return s_state.region == ConsoleRegion::PAL;
}

std::string_view System::GetTaintDisplayName(Taint taint)
{
  static constexpr const std::array<const char*, static_cast<size_t>(Taint::MaxCount)> names = {{
    TRANSLATE_DISAMBIG_NOOP("System", "CPU Overclock", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "CD-ROM Read Speedup", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "CD-ROM Seek Speedup", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "Force Frame Timings", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "Expanded RAM", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "Cheats", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "Game Patches", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "Memory Card Mismatch", "Taint"),
    TRANSLATE_DISAMBIG_NOOP("System", "Expanded VRAM", "Taint"),
  }};

  return Host::TranslateToStringView("System", names[static_cast<size_t>(taint)], "Taint");
}

const char* System::GetTaintName(Taint taint)
{
  static constexpr const std::array<const char*, static_cast<size_t>(Taint::MaxCount)> names = {{
    "CPUOverclock",
    "CDROMReadSpeedup",
    "CDROMSeekSpeedup",
    "ForceFrameTimings",
    "ExpandedRAM",
    "Cheats",
    "Patches",
    "MemoryCardMismatch",
    "ExpandedVRAM",
  }};

  return names[static_cast<size_t>(taint)];
}

bool System::HasTaint(Taint taint)
{
  return (s_state.taints & (1u << static_cast<u8>(taint))) != 0u;
}

void System::SetTaint(Taint taint)
{
  if (!HasTaint(taint))
    WARNING_LOG("Setting system taint: {}", GetTaintName(taint));

  s_state.taints |= (1u << static_cast<u8>(taint));
}

TickCount System::GetTicksPerSecond()
{
  return s_state.ticks_per_second;
}

void System::UpdateOverclock(u32 old_numerator, u32 old_denominator, bool old_active)
{
  // g_settings already holds the new clock speed. Swap the old one back in while everything that accumulates CPU ticks
  // is brought up to date, so the time since each last update is converted at the speed it actually passed at.
  const u32 new_numerator = g_settings.cpu_overclock_numerator;
  const u32 new_denominator = g_settings.cpu_overclock_denominator;
  const bool new_active = g_settings.cpu_overclock_active;
  g_settings.cpu_overclock_numerator = old_numerator;
  g_settings.cpu_overclock_denominator = old_denominator;
  g_settings.cpu_overclock_active = old_active;
  Timers::SynchronizeSysClk();
  SPU::GeneratePendingSamples();

  // When changing the clock from FrameDone(), the CRTC has already advanced to vblank.
  // Pending DMA ticks could otherwise cause us to recursively invoke the CRTC event.
  if (!TimingEvents::IsRunningEvents())
    GPU::SynchronizeCRTC();

  g_settings.cpu_overclock_numerator = new_numerator;
  g_settings.cpu_overclock_denominator = new_denominator;
  g_settings.cpu_overclock_active = new_active;

  s_state.ticks_per_second = ScaleTicksToOverclock(MASTER_CLOCK);
  SPU::CPUClockChanged();
  CDROM::CPUClockChanged(old_numerator, old_denominator, old_active);
  GPU::CPUClockChanged();
  Timers::CPUClocksChanged();
  UpdateThrottlePeriod();
}

GlobalTicks System::GetGlobalTickCounter()
{
  // When running events, the counter actually goes backwards, because the pending ticks are added in chunks.
  // So, we need to return the counter with all pending ticks added in such cases.
  return TimingEvents::IsRunningEvents() ? TimingEvents::GetEventRunTickCounter() :
                                           (TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks());
}

u32 System::GetFrameNumber()
{
  return s_state.frame_number;
}

u32 System::GetInternalFrameNumber()
{
  return s_state.internal_frame_number;
}

const std::string& System::GetGameTitle()
{
  return s_state.running_game_title;
}

const std::string& System::GetGameSerial()
{
  return s_state.running_game_serial;
}

const std::string& System::GetGamePath()
{
  return s_state.running_game_path;
}

const std::string& System::GetExeOverride()
{
  return s_state.exe_override;
}

const GameDatabase::Entry* System::GetGameDatabaseEntry()
{
  return s_state.running_game_entry;
}

GameHash System::GetGameHash()
{
  return s_state.running_game_hash;
}

bool System::IsRunningGameCustomTitle()
{
  return s_state.running_game_custom_title;
}

bool System::IsRunningUnknownGame()
{
  return !s_state.running_game_entry;
}

System::BootMode System::GetBootMode()
{
  return s_state.boot_mode;
}

bool System::IsGameStarted()
{
  return s_state.game_started;
}

u32 System::GetGameEntryPC()
{
  return s_state.game_entry_pc;
}

bool System::IsGameEntryPoint(u32 pc, u32 instruction_bits)
{
  return (pc == s_state.game_entry_pc && instruction_bits == s_state.game_entry_instruction);
}

void System::SetGameStarted()
{
  if (s_state.game_started)
    return;

  INFO_LOG("Game started at entry point 0x{:08X}.",
           s_state.exe_override.empty() ? s_state.game_entry_pc : CPU::g_state.pc);
  s_state.game_started = true;

  // Display offsets aren't applied until the game starts.
  GPU::UpdateCRTCDisplayParameters();

  // Some games don't initialize the SPU, leaving the shell's reverb buffer looping. Make it look like a fast boot.
  if (g_settings.bios_reset_spu_on_game_start)
    SPU::Reset();
}

void System::ResetGameStarted()
{
  // Discs are started when the entry point is reached, EXEs/PSFs when they're sideloaded.
  // Anything else (no disc, audio CDs, entry point not found) is always considered started. Swapping to a game disc
  // from the shell afterwards won't be detected, but that's very unlikely.
  s_state.game_started = (s_state.game_entry_pc == INVALID_GAME_ENTRY_PC && s_state.exe_override.empty());

  // The entry point may have changed.
  CPU::UpdateDebugDispatcherFlag();
}

void System::ChangeExeOverrideAndReset(std::string path)
{
  Assert(IsValid());

  // Clearing exe override?
  if (path.empty())
  {
    s_state.exe_override = {};
    s_state.boot_mode = BootMode::FullBoot;
    Host::OnSystemGameChanged(s_state.running_game_path, s_state.running_game_serial, s_state.running_game_title,
                              s_state.running_game_hash, s_state.exe_override);
    ResetSystem();
    return;
  }

  // Did we boot the executable, or override it?
  const bool booted_exe = (!s_state.exe_override.empty() && s_state.running_game_path == s_state.exe_override);

  // Achievements hardcode mode should be disabled.
  Achievements::DisableHardcoreMode(true, false);

  // Boot mode also needs to be changed if we're now overridding.
  s_state.boot_mode = IsPsfPath(path) ? BootMode::BootPSF : BootMode::BootEXE;
  s_state.exe_override = std::move(path);

  // Update the running game too if we booted the executable, otherwise only the override changed.
  if (booted_exe)
  {
    UpdateRunningGame(s_state.exe_override, nullptr, false);
  }
  else
  {
    Host::OnSystemGameChanged(s_state.running_game_path, s_state.running_game_serial, s_state.running_game_title,
                              s_state.running_game_hash, s_state.exe_override);
  }

  ResetSystem();
}

bool System::IsUsingKnownPS1BIOS()
{
  return (s_state.bios_image_info && s_state.bios_image_info->fastboot_patch == BIOS::ImageInfo::FastBootPatch::Type1);
}

bool System::IsDiscPath(std::string_view path)
{
  return (StringUtil::EndsWithNoCase(path, ".bin") || StringUtil::EndsWithNoCase(path, ".cue") ||
          StringUtil::EndsWithNoCase(path, ".img") || StringUtil::EndsWithNoCase(path, ".iso") ||
          StringUtil::EndsWithNoCase(path, ".chd") || StringUtil::EndsWithNoCase(path, ".ecm") ||
          StringUtil::EndsWithNoCase(path, ".mds") || StringUtil::EndsWithNoCase(path, ".pbp") ||
          StringUtil::EndsWithNoCase(path, ".ccd") || StringUtil::EndsWithNoCase(path, ".m3u"));
}

bool System::IsExePath(std::string_view path)
{
  return (StringUtil::EndsWithNoCase(path, ".exe") || StringUtil::EndsWithNoCase(path, ".psexe") ||
          StringUtil::EndsWithNoCase(path, ".ps-exe") || StringUtil::EndsWithNoCase(path, ".psx") ||
          StringUtil::EndsWithNoCase(path, ".cpe") || StringUtil::EndsWithNoCase(path, ".elf"));
}

bool System::IsPsfPath(std::string_view path)
{
  return (StringUtil::EndsWithNoCase(path, ".psf") || StringUtil::EndsWithNoCase(path, ".minipsf"));
}

bool System::IsGPUDumpPath(std::string_view path)
{
  return (StringUtil::EndsWithNoCase(path, ".psxgpu") || StringUtil::EndsWithNoCase(path, ".psxgpu.zst") ||
          StringUtil::EndsWithNoCase(path, ".psxgpu.xz"));
}

bool System::IsLoadablePath(std::string_view path)
{
  return (IsDiscPath(path) || IsExePath(path) || IsPsfPath(path) || IsGPUDumpPath(path));
}

bool System::IsSaveStatePath(std::string_view path)
{
  return StringUtil::EndsWithNoCase(path, ".sav");
}

ConsoleRegion System::GetConsoleRegionForDiscRegion(DiscRegion region)
{
  switch (region)
  {
    case DiscRegion::NTSC_J:
      return ConsoleRegion::NTSC_J;

    case DiscRegion::NTSC_U:
    case DiscRegion::Other:
    case DiscRegion::NonPS1:
    default:
      return ConsoleRegion::NTSC_U;

    case DiscRegion::PAL:
      return ConsoleRegion::PAL;
  }
}

std::string System::GetGameHashId(GameHash hash)
{
  return fmt::format("HASH-{:X}", hash);
}

bool System::GetGameDetailsFromImage(CDImage* cdi, std::string* out_id, GameHash* out_hash,
                                     std::optional<std::array<u8, 16>>* out_achievements_hash,
                                     std::pair<u32, u32>* out_entry_point)
{
  IsoReader iso;
  std::string id;
  std::string exe_name;
  std::vector<u8> exe_buffer;
  if (!iso.Open(cdi, 1) || !ReadExecutableFromImage(iso, &exe_name, &exe_buffer))
  {
    if (out_id)
      out_id->clear();
    if (out_hash)
      *out_hash = 0;
    if (out_achievements_hash)
      out_achievements_hash->reset();
    if (out_entry_point)
      *out_entry_point = {INVALID_GAME_ENTRY_PC, 0};
    return false;
  }

  // Always compute the hash.
  const GameHash hash = GetGameHashFromBuffer(exe_name, exe_buffer, iso.GetPVD(), cdi->GetTrackLength(1));
  DEV_LOG("Hash for '{}' - {:016X}", exe_name, hash);

  if (exe_name != FALLBACK_EXE_NAME)
  {
    // Strip off any subdirectories.
    const std::string::size_type slash = exe_name.rfind('\\');
    if (slash != std::string::npos)
      id = std::string_view(exe_name).substr(slash + 1);
    else
      id = exe_name;

    // SCES_123.45 -> SCES-12345
    for (std::string::size_type pos = 0; pos < id.size();)
    {
      if (id[pos] == '.')
      {
        id.erase(pos, 1);
        continue;
      }

      if (id[pos] == '_')
        id[pos] = '-';
      else
        id[pos] = static_cast<char>(std::toupper(id[pos]));

      pos++;
    }
  }

  if (out_id)
  {
    if (id.empty())
      *out_id = GetGameHashId(hash);
    else
      *out_id = std::move(id);
  }

  if (out_hash)
    *out_hash = hash;
  if (out_achievements_hash)
    *out_achievements_hash = GetAchievementsHash(exe_name, exe_buffer);

  if (out_entry_point)
  {
    // Need the first instruction as well, in case the shell happens to execute the same address.
    *out_entry_point = {INVALID_GAME_ENTRY_PC, 0};
    const BIOS::PSEXEHeader* header = reinterpret_cast<const BIOS::PSEXEHeader*>(exe_buffer.data());
    if (exe_buffer.size() >= sizeof(BIOS::PSEXEHeader) && BIOS::IsValidPSExeHeader(*header, exe_buffer.size()))
    {
      const u32 offset = header->initial_pc - header->load_address;
      const size_t data_size = exe_buffer.size() - sizeof(BIOS::PSEXEHeader);
      if ((offset % sizeof(u32)) == 0 && offset < data_size && (data_size - offset) >= sizeof(u32))
      {
        u32 instruction;
        std::memcpy(&instruction, &exe_buffer[sizeof(BIOS::PSEXEHeader) + offset], sizeof(instruction));
        *out_entry_point = {header->initial_pc, instruction};
      }
    }
  }

  return true;
}

GameHash System::GetGameHashFromFile(const char* path)
{
  const std::optional<DynamicHeapArray<u8>> data = FileSystem::ReadBinaryFile(path);
  if (!data)
    return 0;

  return GetGameHashFromBuffer(Path::GetFileName(path), data->cspan());
}

GameHash System::GetGameHashFromBuffer(const std::string_view path, const std::span<const u8> data)
{
  return GetGameHashFromBuffer(path, data, IsoReader::ISOPrimaryVolumeDescriptor{}, 0);
}

std::string System::GetExecutableNameForImage(IsoReader& iso, bool strip_subdirectories)
{
  std::string code;

  // Read SYSTEM.CNF
  std::vector<u8> system_cnf_data;
  if (!iso.ReadFile("SYSTEM.CNF", &system_cnf_data, IsoReader::ReadMode::Data))
  {
    code = FALLBACK_EXE_NAME;
    return code;
  }

  // Parse lines
  std::vector<std::pair<std::string, std::string>> lines;
  std::pair<std::string, std::string> current_line;
  bool reading_value = false;
  for (size_t pos = 0; pos < system_cnf_data.size(); pos++)
  {
    const char ch = static_cast<char>(system_cnf_data[pos]);
    if (ch == '\r' || ch == '\n')
    {
      if (!current_line.first.empty())
      {
        lines.push_back(std::move(current_line));
        current_line = {};
        reading_value = false;
      }
    }
    else if (ch == ' ' || (ch >= 0x09 && ch <= 0x0D))
    {
      continue;
    }
    else if (ch == '=' && !reading_value)
    {
      reading_value = true;
    }
    else
    {
      if (reading_value)
        current_line.second.push_back(ch);
      else
        current_line.first.push_back(ch);
    }
  }

  if (!current_line.first.empty())
    lines.push_back(std::move(current_line));

  // Find the BOOT line
  auto iter = std::find_if(lines.begin(), lines.end(),
                           [](const auto& it) { return StringUtil::Strcasecmp(it.first.c_str(), "boot") == 0; });
  if (iter == lines.end())
  {
    // Fallback to PSX.EXE
    code = FALLBACK_EXE_NAME;
    return code;
  }

  code = iter->second;
  std::string::size_type pos;
  if (strip_subdirectories)
  {
    // cdrom:\SCES_123.45;1
    pos = code.rfind('\\');
    if (pos != std::string::npos)
    {
      code.erase(0, pos + 1);
    }
    else
    {
      // cdrom:SCES_123.45;1
      pos = code.rfind(':');
      if (pos != std::string::npos)
        code.erase(0, pos + 1);
    }
  }
  else
  {
    if (code.compare(0, 6, "cdrom:") == 0)
      code.erase(0, 6);
    else
      WARNING_LOG("Unknown prefix in executable path: '{}'", code);

    // remove leading slashes
    while (code[0] == '/' || code[0] == '\\')
      code.erase(0, 1);
  }

  // strip off ; or version number
  pos = code.rfind(';');
  if (pos != std::string::npos)
    code.erase(pos);

  return code;
}

std::string System::GetExecutableNameForImage(CDImage* cdi, bool strip_subdirectories)
{
  IsoReader iso;
  if (!iso.Open(cdi, 1))
    return {};

  return GetExecutableNameForImage(iso, strip_subdirectories);
}

bool System::ReadExecutableFromImage(CDImage* cdi, std::string* out_executable_name,
                                     std::vector<u8>* out_executable_data)
{
  IsoReader iso;
  if (!iso.Open(cdi, 1))
    return false;

  return ReadExecutableFromImage(iso, out_executable_name, out_executable_data);
}

bool System::ReadExecutableFromImage(IsoReader& iso, std::string* out_executable_name,
                                     std::vector<u8>* out_executable_data)
{
  std::string executable_path = GetExecutableNameForImage(iso, false);
  DEV_LOG("Executable path: '{}'", executable_path);
  if (!executable_path.empty() && out_executable_data)
  {
    if (!iso.ReadFile(executable_path, out_executable_data, IsoReader::ReadMode::Data))
    {
      ERROR_LOG("Failed to read executable '{}' from disc", executable_path);
      return false;
    }
  }

  if (out_executable_name)
    *out_executable_name = std::move(executable_path);

  return true;
}

GameHash System::GetGameHashFromBuffer(std::string_view exe_name, std::span<const u8> exe_buffer,
                                       const IsoReader::ISOPrimaryVolumeDescriptor& iso_pvd, u32 track_1_length)
{
  XXH64_state_t* state = XXH64_createState();
  XXH64_reset(state, 0x4242D00C);
  XXH64_update(state, exe_name.data(), exe_name.size());
  XXH64_update(state, exe_buffer.data(), exe_buffer.size());
  XXH64_update(state, &iso_pvd, sizeof(IsoReader::ISOPrimaryVolumeDescriptor));
  XXH64_update(state, &track_1_length, sizeof(track_1_length));
  const GameHash hash = XXH64_digest(state);
  XXH64_freeState(state);
  return hash;
}

std::optional<Achievements::GameHash> System::GetAchievementsHash(const std::string& executable_name,
                                                                  const std::vector<u8>& executable_data)
{
  // NOTE: Assumes executable_data is aligned to 4 bytes at least.. it should be.
  const BIOS::PSEXEHeader* header = reinterpret_cast<const BIOS::PSEXEHeader*>(executable_data.data());
  if (executable_data.size() < sizeof(BIOS::PSEXEHeader) || !BIOS::IsValidPSExeHeader(*header, executable_data.size()))
  {
    ERROR_LOG("PS-EXE header is invalid in '{}' ({} bytes)", executable_name, executable_data.size());
    return std::nullopt;
  }

  const u32 hash_size = std::min(header->file_size + 2048, static_cast<u32>(executable_data.size()));

  MD5Digest digest;
  digest.Update(executable_name.data(), static_cast<u32>(executable_name.size()));
  if (hash_size > 0)
    digest.Update(executable_data.data(), hash_size);

  std::optional<Achievements::GameHash> ret;
  digest.Final(ret.emplace());

  DEV_LOG("RA Hash for '{}': {} ({} bytes hashed)", executable_name, Achievements::GameHashToString(ret), hash_size);
  return ret;
}

DiscRegion System::GetRegionForSerial(const std::string_view serial)
{
  static constexpr const std::pair<const char*, DiscRegion> region_prefixes[] = {
    {"sces", DiscRegion::PAL},    {"sced", DiscRegion::PAL},    {"sles", DiscRegion::PAL},
    {"sled", DiscRegion::PAL},

    {"scps", DiscRegion::NTSC_J}, {"slps", DiscRegion::NTSC_J}, {"slpm", DiscRegion::NTSC_J},
    {"sczs", DiscRegion::NTSC_J}, {"papx", DiscRegion::NTSC_J},

    {"scus", DiscRegion::NTSC_U}, {"slus", DiscRegion::NTSC_U},
  };

  for (const auto& [prefix, region] : region_prefixes)
  {
    if (StringUtil::StartsWithNoCase(serial, prefix))
      return region;
  }

  return DiscRegion::Other;
}

DiscRegion System::GetRegionFromSystemArea(CDImage* cdi)
{
  // The license code is on sector 4 of the disc.
  std::array<u8, CDImage::RAW_SECTOR_SIZE> sector;
  std::span<const u8> sector_data;
  if (cdi->GetTrackMode(1) == CDImage::TrackMode::Audio || !cdi->Seek(1, 4) ||
      !cdi->ReadRawSector(sector.data(), nullptr) ||
      (sector_data = IsoReader::ExtractSectorData(sector, IsoReader::ReadMode::Data, nullptr)).empty())
  {
    return DiscRegion::Other;
  }

  static constexpr char ntsc_u_string[] = "          Licensed  by          Sony Computer Entertainment Amer  ica ";
  static constexpr char ntsc_j_string[] = "          Licensed  by          Sony Computer Entertainment Inc.";
  static constexpr char pal_string[] = "          Licensed  by          Sony Computer Entertainment Euro pe";

  // subtract one for the terminating null
  if (std::memcmp(sector_data.data(), ntsc_u_string, std::size(ntsc_u_string) - 1) == 0)
    return DiscRegion::NTSC_U;
  else if (std::memcmp(sector_data.data(), ntsc_j_string, std::size(ntsc_j_string) - 1) == 0)
    return DiscRegion::NTSC_J;
  else if (std::memcmp(sector_data.data(), pal_string, std::size(pal_string) - 1) == 0)
    return DiscRegion::PAL;
  else
    return DiscRegion::Other;
}

DiscRegion System::GetRegionForImage(CDImage* cdi)
{
  const DiscRegion system_area_region = GetRegionFromSystemArea(cdi);
  if (system_area_region != DiscRegion::Other)
    return system_area_region;

  IsoReader iso;
  if (!iso.Open(cdi, 1))
    return DiscRegion::NonPS1;

  // The executable must exist, because this just returns PSX.EXE if it doesn't.
  const std::string exename = GetExecutableNameForImage(iso, false);
  if (exename.empty() || !iso.FileExists(exename.c_str()))
    return DiscRegion::NonPS1;

  // Strip off any subdirectories.
  const std::string::size_type slash = exename.rfind('\\');
  if (slash != std::string::npos)
    return GetRegionForSerial(std::string_view(exename).substr(slash + 1));
  else
    return GetRegionForSerial(exename);
}

DiscRegion System::GetRegionForExe(const char* path)
{
  auto fp = FileSystem::OpenManagedCFile(path, "rb");
  if (!fp)
    return DiscRegion::Other;

  BIOS::PSEXEHeader header;
  if (std::fread(&header, sizeof(header), 1, fp.get()) != 1)
    return DiscRegion::Other;

  return BIOS::GetPSExeDiscRegion(header);
}

DiscRegion System::GetRegionForPsf(const char* path)
{
  PSFLoader::File psf;
  if (!psf.Load(path, nullptr))
    return DiscRegion::Other;

  return psf.GetRegion();
}

void System::RecreateGPU(GPURenderer renderer, std::optional<bool> enable_2mb_vram)
{
  FreeMemorySaveStateStorage(false);
  StopMediaCapture();

  Error error;
  if (!VideoThread::CreateGPUBackend(renderer, enable_2mb_vram, true, std::nullopt, &error))
  {
    ERROR_LOG("Failed to switch to {} renderer: {}", Settings::GetRendererName(renderer), error.GetDescription());
    Panic("Failed to switch renderer.");
  }

  ClearMemorySaveStates(true, false);

  GPU::UpdateDisplay(false);
  if (IsPaused())
    VideoThread::PresentCurrentFrame();
}

void System::LoadSettings(bool display_osd_messages)
{
  auto lock = Core::GetSettingsLock();
  const SettingsInterface& si = *Core::GetSettingsInterface();
  const SettingsInterface& controller_si = GetControllerSettingsLayer(lock);
  const bool previous_safe_mode = g_settings.disable_all_enhancements;
  g_settings.Load(si, controller_si);

  // Global safe mode overrides game settings.
  g_settings.disable_all_enhancements =
    (g_settings.disable_all_enhancements ||
     Core::GetBaseSettingsLayer()->GetBoolValue(Settings::INTERFACE_SECTION_NAME, "DisableAllEnhancements", false));

  // Fix up automatic resolution scale, yuck.
  if (g_settings.gpu_automatic_resolution_scale && IsValid())
    g_settings.gpu_resolution_scale = GPU::CalculateAutomaticResolutionScale();

  // show safe mode warning if it's toggled on, or on startup
  if (IsValidOrInitializing() && (display_osd_messages || (!previous_safe_mode && g_settings.disable_all_enhancements)))
    WarnAboutUnsafeSettings();

  // safe mode, cheevos hardcore mode, etc.
  g_settings.ApplySettingRestrictions();

  Settings::UpdateLogConfig(si);
  InputManager::ReloadSourcesAndBindings(GetInputSourceSettingsLayer(lock), controller_si, GetHotkeySettingsLayer(lock),
                                         lock);

  // apply compatibility settings
  if (g_settings.apply_compatibility_settings && s_state.running_game_entry)
    s_state.running_game_entry->ApplySettings(g_settings, display_osd_messages);

  // patch overrides take precedence over compat settings
  Cheats::ApplySettingOverrides();

  // GPU dumps recorded with 2MB VRAM need it to replay.
  if (s_state.gpu_dump_player && s_state.gpu_dump_player->Is2MBVRAM() &&
      g_settings.gpu_vram_size == GPUVRAMSize::Default)
  {
    g_settings.gpu_vram_size = GPUVRAMSize::Expanded2MB;
  }

  // Link cable sessions started from the UI aren't stored in the config.
  if (g_settings.sio_link_mode == SIOLinkMode::OnDemand)
  {
    g_settings.sio_link_mode = s_state.link_cable_session_mode;
    if (!s_state.link_cable_session_address.empty())
    {
      g_settings.sio_link_address = s_state.link_cable_session_address;
      g_settings.sio_link_port = s_state.link_cable_session_port;
    }
  }
  else
  {
    // Don't start the session again if the config is changed back later.
    s_state.link_cable_session_mode = SIOLinkMode::OnDemand;
    s_state.link_cable_session_address = {};
    s_state.link_cable_session_port = 0;
  }

  g_settings.FixIncompatibleSettings(si, display_osd_messages);
}

void System::ReloadInputSources()
{
  auto lock = Core::GetSettingsLock();
  InputManager::ReloadSourcesAndBindings(GetInputSourceSettingsLayer(lock), GetControllerSettingsLayer(lock),
                                         GetHotkeySettingsLayer(lock), lock);
}

void System::ReloadInputBindings()
{
  // skip loading bindings if we're not running, since it'll get done on startup anyway
  if (!IsValid())
    return;

  auto lock = Core::GetSettingsLock();
  InputManager::ReloadBindings(GetControllerSettingsLayer(lock), GetHotkeySettingsLayer(lock));
}

const SettingsInterface& System::GetInputSourceSettingsLayer(std::unique_lock<Threading::Mutex>& lock)
{
  // Select input profile _or_ game settings, not both.
  if (const SettingsInterface* isi = Core::GetInputSettingsLayer();
      isi && isi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileInputSources", false))
  {
    return *isi;
  }
  else if (const SettingsInterface* gsi = Core::GetGameSettingsLayer();
           gsi && gsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseGameSettingsForController", false) &&
           gsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileInputSources", false))
  {
    return *gsi;
  }
  else
  {
    return *Core::GetBaseSettingsLayer();
  }
}

const SettingsInterface& System::GetControllerSettingsLayer(std::unique_lock<Threading::Mutex>& lock)
{
  // Select input profile _or_ game settings, not both.
  if (const SettingsInterface* isi = Core::GetInputSettingsLayer())
  {
    return *isi;
  }
  else if (const SettingsInterface* gsi = Core::GetGameSettingsLayer();
           gsi && gsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseGameSettingsForController", false))
  {
    return *gsi;
  }
  else
  {
    return *Core::GetBaseSettingsLayer();
  }
}

const SettingsInterface& System::GetHotkeySettingsLayer(std::unique_lock<Threading::Mutex>& lock)
{
  // Only add input profile layer if the option is enabled.
  if (const SettingsInterface* isi = Core::GetInputSettingsLayer();
      isi && isi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileHotkeyBindings", false))
  {
    return *isi;
  }
  else if (const SettingsInterface* gsi = Core::GetGameSettingsLayer();
           gsi && gsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseGameSettingsForController", false) &&
           gsi->GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "UseProfileHotkeyBindings", false))
  {
    return *gsi;
  }
  else
  {
    return *Core::GetBaseSettingsLayer();
  }
}

void System::SerializeSettings(SettingsAccessor& intf)
{
  intf.Key(Settings::INTERFACE_SECTION_NAME, "StartPaused");
  intf.Key(Settings::INTERFACE_SECTION_NAME, "StartFullscreen");
  intf.Key(Settings::INTERFACE_SECTION_NAME, "EnableGlobalStates", SettingFlags::NoCopy);
  intf.Key(Settings::INTERFACE_SECTION_NAME, "StartFullscreenUI", SettingFlags::NoCopy | SettingFlags::UserPreference);
  intf.Key(Settings::INTERFACE_SECTION_NAME, "ShowDebugMenu", SettingFlags::NoCopy | SettingFlags::UserPreference);

  Settings::SerializeLogConfig(intf);

  intf.Key(Settings::CDROM_SECTION_NAME, "IgnoreHostSubcode", SettingFlags::NoCopy);
  intf.Key(Settings::CDROM_SECTION_NAME, "HostReadSpeed", SettingFlags::NoCopy);
  intf.Key(Settings::CDROM_SECTION_NAME, "AllowBootingWithoutSBIFile");
  intf.Key(Settings::GPU_SECTION_NAME, "DumpCompressionMode");
  intf.Key(Settings::GPU_SECTION_NAME, "FullscreenMode");
#ifdef _WIN32
  intf.Key(Settings::DISPLAY_SECTION_NAME, "UseBlitSwapChain");
#endif
  intf.Key(Settings::DEBUG_SECTION_NAME, "DumpSPUVoices", SettingFlags::NoCopy);

  intf.Section(Settings::BORDER_OVERLAY_SECTION_NAME, SettingFlags::PostProcessing);

  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "Backend", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "FilenameFormat", SettingFlags::NoCopy);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoContainer", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoWidth", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoHeight", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoAutoSize", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoBitrate", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoCodec", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoCodecUseArgs", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "VideoCodecArgs", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "AudioContainer", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "AudioBitrate", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "AudioCodec", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "AudioCodecUseArgs", SettingFlags::MediaCapture);
  intf.Key(MediaCapture::CONFIG_SECTION_NAME, "AudioCodecArgs", SettingFlags::MediaCapture);
}

void System::ApplySettings(bool display_osd_messages)
{
  DEV_LOG("Applying settings...");

  // copy safe mode setting, so the osd check in LoadSettings() works
  const Settings old_settings = std::move(g_settings);
  g_settings = Settings();
  g_settings.disable_all_enhancements = old_settings.disable_all_enhancements;
  LoadSettings(display_osd_messages);

  // If we've disabled/enabled game settings, we need to reload without it.
  if (g_settings.apply_game_settings != old_settings.apply_game_settings)
  {
    UpdateGameSettingsLayer(Core::GetSettingsLock());
    LoadSettings(display_osd_messages);
  }
  else if (g_settings.achievements_hardcore_mode != old_settings.achievements_hardcore_mode)
  {
    // Hardcore mode enabled/disabled. May need to disable restrictions.
    Achievements::UpdateSettings(old_settings);
    LoadSettings(display_osd_messages);
  }

  if (IsValid())
  {
    // If safe mode is changed, patches need to be disabled and settings potentially reloaded.
    if (g_settings.disable_all_enhancements != old_settings.disable_all_enhancements)
    {
      const bool had_setting_overrides = Cheats::HasAnySettingOverrides();
      Cheats::ReloadCheats(false, true, false, false, true, true);
      if (had_setting_overrides != Cheats::HasAnySettingOverrides())
        LoadSettings(false);
    }

    // Reload patches if PGXP, its depth buffer, widescreen rendering, or a patch option is toggled.
    if (g_settings.auto_enable_patches != old_settings.auto_enable_patches ||
        g_settings.apply_patches_without_restart != old_settings.apply_patches_without_restart ||
        (g_settings.auto_enable_patches &&
         (g_settings.gpu_pgxp_enable != old_settings.gpu_pgxp_enable ||
          (g_settings.gpu_pgxp_enable && g_settings.gpu_pgxp_depth_buffer != old_settings.gpu_pgxp_depth_buffer))) ||
        g_settings.gpu_widescreen_rendering != old_settings.gpu_widescreen_rendering ||
        (g_settings.gpu_widescreen_rendering && g_settings.display_aspect_ratio != old_settings.display_aspect_ratio) ||
        (Cheats::IsWidescreenPatchActive() && GetConfigurationAspectRatio() != g_settings.display_aspect_ratio))
    {
      const bool had_setting_overrides = Cheats::HasAnySettingOverrides();
      Cheats::ReloadCheats(false, true, false, false, true, true);
      if (had_setting_overrides || Cheats::HasAnySettingOverrides() ||
          g_settings.display_aspect_ratio != old_settings.display_aspect_ratio)
      {
        LoadSettings(false);
      }
    }
  }

  CheckForSettingsChanges(old_settings);
  Host::OnSettingsReloaded();
}

void System::ReloadSettingsForPath(std::string_view path, bool reload_post_processing /* = false */)
{
  if (path.empty())
    return;

  auto lock = Core::GetSettingsLock();

  // protected by settings lock if called off-thread
  if (s_state.game_settings_interface.GetPath() == path)
  {
    if (Host::IsOnCoreThread())
    {
      if (IsValid() && UpdateGameSettingsLayer(std::move(lock)))
      {
        if (!IsReplayingGPUDump())
          Cheats::ReloadCheats(false, true, false, false, true, true);

        ApplySettings(false);

        if (reload_post_processing)
          VideoPresenter::ReloadPostProcessingSettings(true, true, false);
      }
    }
    else
    {
      Host::RunOnCoreThread([reload_post_processing]() {
        if (IsValid() && UpdateGameSettingsLayer(Core::GetSettingsLock()))
        {
          if (!IsReplayingGPUDump())
            Cheats::ReloadCheats(false, true, false, false, true, true);

          ApplySettings(false);

          if (reload_post_processing)
            VideoPresenter::ReloadPostProcessingSettings(true, true, false);
        }
      });
    }

    return;
  }

  if (s_state.input_settings_interface.GetPath() == path)
  {
    if (Host::IsOnCoreThread())
    {
      if (IsValid())
      {
        UpdateInputSettingsLayer(s_state.input_profile_name, std::move(lock));
        ApplySettings(false);
      }
    }
    else
    {
      Host::RunOnCoreThread([]() {
        if (IsValid())
        {
          UpdateInputSettingsLayer(s_state.input_profile_name, Core::GetSettingsLock());
          ApplySettings(false);
        }
      });
    }

    return;
  }
}

void System::UpdateFolderPaths()
{
  if (!IsValid())
  {
    // easier when not running
    const auto lock = Core::GetSettingsLock();
    EmuFolders::LoadConfig(*Core::GetBaseSettingsLayer());
    EmuFolders::EnsureFoldersExist();
    return;
  }

  const std::string old_cheats = EmuFolders::Cheats;
  const std::string old_patches = EmuFolders::Patches;
  const std::string old_gamesettings = EmuFolders::GameSettings;
  const std::string old_inputprofiles = EmuFolders::InputProfiles;
  const std::string old_memorycards = EmuFolders::MemoryCards;

  // have to manually grab the lock here, because of the ReloadGameSettings() below.
  {
    const auto lock = Core::GetSettingsLock();
    EmuFolders::LoadConfig(*Core::GetBaseSettingsLayer());
    EmuFolders::EnsureFoldersExist();
  }

  if (IsValid())
  {
    if (old_gamesettings != EmuFolders::GameSettings && UpdateGameSettingsLayer(Core::GetSettingsLock()))
    {
      if (!IsReplayingGPUDump())
      {
        Cheats::ReloadCheats(old_cheats != EmuFolders::Cheats || old_patches != EmuFolders::Patches, true, false, false,
                             true, false);
      }

      ApplySettings(false);
    }
    else if (old_cheats != EmuFolders::Cheats || old_patches != EmuFolders::Patches)
    {
      if (!IsReplayingGPUDump())
        Cheats::ReloadCheats(true, false, false, false, true, false);
    }

    if (!s_state.input_profile_name.empty() && old_inputprofiles != EmuFolders::InputProfiles)
    {
      UpdateInputSettingsLayer(s_state.input_profile_name, Core::GetSettingsLock());
      ApplySettings(false);
    }

    if (old_memorycards != EmuFolders::MemoryCards)
      UpdateMemoryCards();
  }
}

void System::ClearSettingsLayers()
{
  {
    auto lock = Core::GetSettingsLock();
    Core::SetInputSettingsLayer(nullptr, lock);
    Core::SetGameSettingsLayer(nullptr, lock);
    s_state.input_settings_interface.ClearPathAndContents();
    s_state.game_settings_interface.ClearPathAndContents();
  }

  ApplySettings(false);
}

std::string System::GetInputProfilePath(std::string_view name)
{
  return Path::Combine(EmuFolders::InputProfiles, fmt::format("{}.ini", name));
}

std::string System::GetGameSettingsPath(std::string_view game_serial, bool ignore_disc_set)
{
  // multi-disc games => always use the first disc
  const GameDatabase::Entry* entry = ignore_disc_set ? nullptr : GameDatabase::GetEntryForSerial(game_serial);
  const std::string_view serial_for_path = (entry && entry->disc_set) ? entry->disc_set->GetFirstSerial() : game_serial;
  return Path::Combine(EmuFolders::GameSettings, fmt::format("{}.ini", Path::SanitizeFileName(serial_for_path)));
}

bool System::ShouldUseSeparateDiscSettingsForSerial(std::string_view game_serial)
{
  const std::string path = GetGameSettingsPath(game_serial, false);
  INISettingsInterface ini(path);
  ini.Load();
  return ini.GetBoolValue(Settings::INTERFACE_SECTION_NAME, "UseSeparateConfigForDiscSet", false);
}

bool System::GetGameSettingsInterface(INISettingsInterface* sif, const GameDatabase::Entry* dbentry,
                                      std::string_view serial, bool quiet)
{
  if (std::string path = GetGameSettingsPath(serial, false); sif->GetPath() != path)
    sif->SetPath(std::move(path));

  if (FileSystem::FileExists(sif->GetPath().c_str()))
  {
    if (!quiet)
      INFO_COLOR_LOG(StrongCyan, "Loading game settings from '{}'...", Path::GetFileName(sif->GetPath()));

    Error error;
    if (sif->Load(&error))
    {
      // Check for separate disc configuration.
      if (dbentry && !dbentry->IsFirstDiscInSet())
      {
        if (sif->GetBoolValue(Settings::INTERFACE_SECTION_NAME, "UseSeparateConfigForDiscSet", false))
        {
          if (!quiet)
          {
            INFO_COLOR_LOG(StrongCyan, "Using separate disc game settings serial {} for disc set {}", serial,
                           dbentry->disc_set->title);
          }

          // Load the disc specific ini.
          sif->SetPath(GetGameSettingsPath(serial, true));
          if (FileSystem::FileExists(sif->GetPath().c_str()))
          {
            if (!sif->Load(&error))
            {
              ERROR_LOG("Failed to parse separate disc game settings ini '{}': {}", Path::GetFileName(sif->GetPath()),
                        error.GetDescription());

              sif->ClearContentsAndDirty(true);
              return false;
            }
          }
          else
          {
            if (!quiet)
              INFO_COLOR_LOG(StrongCyan, "No separate disc game settings found (tried '{}')",
                             Path::GetFileName(sif->GetPath()));

            // return empty ini struct?
            sif->ClearContentsAndDirty(true);
            return false;
          }
        }
      }
    }
    else
    {
      ERROR_LOG("Failed to parse game settings ini '{}': {}", Path::GetFileName(sif->GetPath()),
                error.GetDescription());

      sif->ClearContentsAndDirty(true);
      return false;
    }
  }
  else
  {
    if (!quiet)
      INFO_COLOR_LOG(StrongCyan, "No game settings found (tried '{}')", Path::GetFileName(sif->GetPath()));

    // return empty ini struct?
    sif->ClearContentsAndDirty(true);
    return false;
  }

  return true;
}

std::unique_ptr<INISettingsInterface> System::GetGameSettingsInterface(const GameDatabase::Entry* dbentry,
                                                                       std::string_view serial, bool quiet)
{
  std::unique_ptr<INISettingsInterface> ini = std::make_unique<INISettingsInterface>();
  GetGameSettingsInterface(ini.get(), dbentry, serial, quiet);
  return ini;
}

bool System::UpdateGameSettingsLayer(std::unique_lock<Threading::Mutex> lock)
{
  const bool was_valid = (Core::GetGameSettingsLayer() == &s_state.game_settings_interface);

  bool valid;
  if (g_settings.apply_game_settings && !s_state.running_game_serial.empty())
  {
    // ignore empty files
    valid = (GetGameSettingsInterface(&s_state.game_settings_interface, s_state.running_game_entry,
                                      s_state.running_game_serial, false) &&
             !s_state.game_settings_interface.IsEmpty());
  }
  else
  {
    s_state.game_settings_interface.ClearPathAndContents();
    valid = false;
  }

  std::string input_profile_name;
  if (valid)
  {
    if (!s_state.game_settings_interface.GetBoolValue(Settings::CONTROLLER_PORTS_SECTION_NAME,
                                                      "UseGameSettingsForController", false))
      input_profile_name =
        s_state.game_settings_interface.GetStringValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "InputProfileName");
  }

  if (!valid && !was_valid && s_state.input_profile_name == input_profile_name)
    return false;

  if (valid != was_valid)
    VERBOSE_LOG("Game settings layer is now {}", valid ? "active" : "inactive");

  Core::SetGameSettingsLayer(valid ? &s_state.game_settings_interface : nullptr, lock);
  UpdateInputSettingsLayer(std::move(input_profile_name), std::move(lock));
  return true;
}

void System::UpdateInputSettingsLayer(std::string input_profile_name, std::unique_lock<Threading::Mutex> lock)
{
  if (!input_profile_name.empty())
  {
    if (std::string path = GetInputProfilePath(input_profile_name); s_state.input_settings_interface.GetPath() != path)
      s_state.input_settings_interface.SetPath(std::move(path));

    if (FileSystem::FileExists(s_state.input_settings_interface.GetPath().c_str()))
    {
      INFO_LOG("Loading input profile from '{}'...", Path::GetFileName(s_state.input_settings_interface.GetPath()));
      if (Error error; !s_state.input_settings_interface.Load(&error))
      {
        ERROR_LOG("Failed to parse input profile ini '{}': {}",
                  Path::GetFileName(s_state.input_settings_interface.GetPath()), error.GetDescription());
        s_state.input_settings_interface.ClearContentsAndDirty(true);
      }
    }
    else
    {
      WARNING_LOG("No input profile found (tried '{}')", Path::GetFileName(s_state.input_settings_interface.GetPath()));
      s_state.input_settings_interface.ClearContentsAndDirty(true);
    }
  }
  else
  {
    s_state.input_settings_interface.ClearPathAndContents();
  }

  const bool was_valid = (Core::GetInputSettingsLayer() == &s_state.input_settings_interface);
  const bool valid = !s_state.input_settings_interface.IsEmpty();
  if (valid != was_valid)
    VERBOSE_LOG("Input settings layer is now {}", valid ? "active" : "inactive");

  Core::SetInputSettingsLayer(valid ? &s_state.input_settings_interface : nullptr, lock);
  s_state.input_profile_name = std::move(input_profile_name);
}

void System::ResetSystem()
{
  if (!IsValid())
    return;

  // Leave the event callback and CPU dispatcher before applying patches or resetting devices.
  if (s_state.system_executing)
  {
    // Paused inside the callback (frame step, or a pause earlier in this pump). Resume like FrameStep() does, so the
    // system pauses again at the end of the first frame after the reset.
    if (IsPaused())
    {
      s_state.frame_step_request = true;
      PauseSystem(false);
    }

    s_state.state = State::Resetting;
    return;
  }

  SaveUndoLoadState();
  ClearMemorySaveStates(false, false);

  // Patches that need a restart are enabled or disabled on reset, which can change the memory size.
  Cheats::OnSystemReset();

  TimingEvents::Reset();
  ResetGameStarted();
  CPU::Reset();
  CPU::CodeCache::Reset();
  if (g_settings.gpu_pgxp_enable)
    CPU::PGXP::Reset();

  const u32 old_ram_size = g_bus.ram_size;
  const u32 old_vram_height = GPU::GetVRAMHeight();
  Bus::Reset();

  // PGXP memory is sized from the RAM size, and the reset can change it.
  if (g_settings.gpu_pgxp_enable && g_bus.ram_size != old_ram_size) [[unlikely]]
  {
    CPU::PGXP::Shutdown();
    CPU::PGXP::Initialize();
  }

  PIO::Reset();
  DMA::Reset();
  InterruptController::Reset();
  Timers::Reset();
  GPU::Reset(true);
  CDROM::Reset();
  Pad::Reset();
  SPU::Reset();
  MDEC::Reset();
  SIO::Reset();
  PCDrv::Reset();
  Achievements::OnSystemReset();

  // Memory state buffers are sized for the previous RAM/VRAM size, and patches may need the new size.
  if (g_bus.ram_size != old_ram_size || GPU::GetVRAMHeight() != old_vram_height) [[unlikely]]
  {
    ClearMemorySaveStates(true, false);

    SmallString details;
    if (g_bus.ram_size != old_ram_size)
    {
      details.append(" " ICON_EMOJI_BULLET " ");
      details.append_format(TRANSLATE_FS("System", "RAM changed to {}."),
                            Settings::GetCPURAMSizeDisplayName(g_settings.cpu_ram_size));
      details.append('\n');
    }
    if (GPU::GetVRAMHeight() != old_vram_height)
    {
      details.append(" " ICON_EMOJI_BULLET " ");
      details.append_format(TRANSLATE_FS("System", "VRAM changed to {}."),
                            Settings::GetGPUVRAMSizeDisplayName(g_settings.gpu_vram_size));
      details.append('\n');
    }
    details.pop_back();

    Host::AddIconOSDMessage(OSDMessageType::Info, "MemorySizeChanged", ICON_FA_MEMORY,
                            TRANSLATE_STR("System", "Memory size changed."), std::string(details.view()));
  }

  // Reset and clear taints. Must come after the overrides from any newly-enabled patches are applied.
  SetTaintsFromSettings();

  s_state.frame_number = 1;
  s_state.internal_frame_number = 0;

  // Reset boot mode/reload BIOS if needed. Preserve exe/psf boot.
  const BootMode new_boot_mode = (s_state.boot_mode == BootMode::BootEXE || s_state.boot_mode == BootMode::BootPSF) ?
                                   s_state.boot_mode :
                                   (g_settings.bios_patch_fast_boot ? BootMode::FastBoot : BootMode::FullBoot);
  if (Error error; !SetBootMode(new_boot_mode, CDROM::GetDiscRegion(), nullptr, &error))
    ERROR_LOG("Failed to reload BIOS on boot mode change, the system may be unstable: {}", error.GetDescription());

  // Have to turn on turbo if fast forwarding boot.
  if (IsFastForwardingBoot())
    UpdateSpeedLimiterState();

  Host::AddIconOSDMessage(OSDMessageType::Quick, "GameRestarted", ICON_FA_POWER_OFF,
                          TRANSLATE_STR("OSDMessage", "Game restarted."));

  PerformanceCounters::Reset();
  ResetThrottler();
}

void System::PauseSystem(bool paused)
{
  if (paused == IsPaused() || !IsValid())
    return;

  // Pausing now would drop the pending reset. Instead, borrow frame stepping: the reset runs,
  // then the system pauses at the end of the next frame.
  if (s_state.state == State::Resetting)
  {
    s_state.frame_step_request = true;
    return;
  }

  // Stay at the current state, the hotkey has to be pressed again after resuming.
  if (paused)
    SetRewindState(false);

  s_state.state = (paused ? State::Paused : State::Running);
  SPU::GetOutputStream().SetPaused(paused);
  VideoThread::RunOnThread(
    [paused]() { VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::SystemPaused, paused); });

  if (paused)
  {
    FullscreenUI::OnSystemPaused();

    InputManager::PauseVibration();
    InputManager::UpdateHostMouseMode();

    if (g_settings.inhibit_screensaver)
      InhibitScreensaver(false);

    GDBServer::OnSystemPaused();

    Host::OnSystemPaused();
    UpdateDisplayVSync();
    VideoThread::PresentCurrentFrame();
  }
  else
  {
    FullscreenUI::OnSystemResumed();

    InputManager::ClearPausingController();
    InputManager::UpdateHostMouseMode();

    if (g_settings.inhibit_screensaver)
      InhibitScreensaver(true);

    GDBServer::OnSystemResumed();

    Host::OnSystemResumed();
    UpdateDisplayVSync();
    PerformanceCounters::Reset();
    ResetThrottler();
  }
}

bool System::CanPauseSystem(bool display_message)
{
  // Don't add to the pause timer when we're already paused.
  if (IsPaused())
    return true;

  const u32 frames_until_pause_allowed = Achievements::GetPauseThrottleFrames();
  if (frames_until_pause_allowed == 0)
    return true;

  if (display_message)
  {
    const float time_until_pause_allowed = static_cast<float>(frames_until_pause_allowed) / System::GetVideoFrameRate();
    const int seconds_until_pause_allowed = static_cast<int>(std::ceil(time_until_pause_allowed));
    Host::AddIconOSDMessage(OSDMessageType::Quick, "PauseCooldown", ICON_FA_HOURGLASS_HALF,
                            TRANSLATE_PLURAL_STR("System", "You cannot pause until another %n second(s) have passed.",
                                                 "", seconds_until_pause_allowed));
  }

  return false;
}

bool System::SaveResumeState(Error* error)
{
  if (s_state.running_game_serial.empty())
  {
    Error::SetStringView(error, "Cannot save resume state without serial.");
    return false;
  }

  std::string path(GetGameSaveStatePath(s_state.running_game_serial, -1));
  return SaveState(std::move(path), error, false, true);
}

System::BootResult System::BootSystem(SystemBootParameters parameters, Error* error)
{
  Timer boot_timer;

  if (!parameters.save_state.empty())
  {
    // loading a state, so pull the media/exe path from the save state to avoid a double change
    std::string state_media(GetBootPathFromSaveState(parameters.save_state.c_str()));
    if (FileSystem::FileExists(state_media.c_str()))
      parameters.path = std::move(state_media);
  }

  if (parameters.path.empty())
    INFO_LOG("Boot Path: <BIOS/Shell>");
  else
    INFO_LOG("Boot Path: {}", parameters.path);

  // Load CD image up and detect region.
  std::unique_ptr<CDImage> disc;
  ConsoleRegion auto_console_region = ConsoleRegion::NTSC_U;
  DiscRegion disc_region = DiscRegion::NonPS1;
  BootMode boot_mode = BootMode::FullBoot;
  std::string exe_override;
  std::unique_ptr<GPUDump::Player> gpu_dump;
  if (!parameters.path.empty())
  {
    if (IsExePath(parameters.path))
    {
      boot_mode = BootMode::BootEXE;
      exe_override = parameters.path;
    }
    else if (IsPsfPath(parameters.path))
    {
      boot_mode = BootMode::BootPSF;
      exe_override = parameters.path;
    }
    else if (IsGPUDumpPath(parameters.path))
    {
      gpu_dump = GPUDump::Player::Open(parameters.path, error);
      if (!gpu_dump)
        return BootResult::Failure;

      boot_mode = BootMode::ReplayGPUDump;
    }

    if (boot_mode == BootMode::BootEXE || boot_mode == BootMode::BootPSF)
    {
      const DiscRegion file_region = ((boot_mode == BootMode::BootEXE) ? GetRegionForExe(parameters.path.c_str()) :
                                                                         GetRegionForPsf(parameters.path.c_str()));
      INFO_LOG("EXE/PSF Region: {}", Settings::GetDiscRegionName(file_region));
      auto_console_region = GetConsoleRegionForDiscRegion(file_region);
    }
    else if (boot_mode != BootMode::ReplayGPUDump)
    {
      INFO_LOG("Loading CD image '{}'...", Path::GetFileName(parameters.path));
      disc = CDImage::Open(parameters.path.c_str(), g_settings.cdrom_load_image_patches, error);
      if (!disc)
      {
        Error::AddPrefixFmt(error, "Failed to open CD image '{}':\n", Path::GetFileName(parameters.path));
        return BootResult::Failure;
      }

      disc_region = GameList::GetCustomRegionForPath(parameters.path).value_or(GetRegionForImage(disc.get()));
      auto_console_region = GetConsoleRegionForDiscRegion(disc_region);
      INFO_LOG("Auto-detected console {} region for '{}' (region {})",
               Settings::GetConsoleRegionName(auto_console_region), parameters.path,
               Settings::GetDiscRegionName(disc_region));
    }
  }

  // Switch subimage.
  if (disc && parameters.media_subimage_index != 0 && !disc->SwitchSubImage(parameters.media_subimage_index, error))
  {
    Error::AddPrefixFmt(error, "Failed to switch to subimage {} in '{}':\n", parameters.media_subimage_index,
                        Path::GetFileName(parameters.path));
    return BootResult::Failure;
  }

  // Can't early cancel without destroying past this point.
  Assert(s_state.state == State::Shutdown);
  s_state.state = State::Starting;
  s_state.region = auto_console_region;
  s_state.auto_region = auto_console_region;
  s_state.startup_cancelled.store(false, std::memory_order_relaxed);
  s_state.gpu_dump_player = std::move(gpu_dump);
  Host::OnSystemStarting();
  FullscreenUI::OnSystemStarting();

  // Update running game, which also loads the gamesetings ini.
  UpdateRunningGame(disc ? disc->GetPath() : parameters.path, disc.get(), true);

  // Must be done after loading game settings, because they can override hardcore mode.
  // Settings need to be reloaded if it was enabled, so that the restrictions are picked up before Initialize().
  // NOTE: We can get away with a LoadSettings() here instead of ApplySettings() because no components have been
  // created at this point, and it's only going to be applying hardcore restrictions.
  Achievements::OnSystemStarting(parameters.disable_achievements_hardcore_mode);
  if (Achievements::IsHardcoreModeActive())
    LoadSettings(true);

  // Determine console region. Has to be done here, because gamesettings can override it.
  s_state.region = (g_settings.region == ConsoleRegion::Auto) ? auto_console_region : g_settings.region;
  INFO_LOG("Console Region: {}", Settings::GetConsoleRegionDisplayName(s_state.region));

  // Get boot EXE override.
  if (!parameters.override_exe.empty())
  {
    if (!FileSystem::FileExists(parameters.override_exe.c_str()) || !IsExePath(parameters.override_exe))
    {
      Error::SetStringFmt(error, "File '{}' is not a valid executable to boot.",
                          Path::GetFileName(parameters.override_exe));
      Host::OnSystemStopping();
      DestroySystem();
      return BootResult::Failure;
    }

    INFO_LOG("Overriding boot executable: '{}'", parameters.override_exe);
    boot_mode = BootMode::BootEXE;
    exe_override = std::move(parameters.override_exe);
  }

  // Achievement hardcore checks before committing to anything.
  if (disc)
  {
    if ((!parameters.save_state.empty() || !exe_override.empty()) && Achievements::IsHardcoreModeActive())
    {
      const std::string_view message = !parameters.save_state.empty() ?
                                         TRANSLATE_SV("Achievements", "Resuming state") :
                                         TRANSLATE_SV("Achievements", "Overriding executable");
      Achievements::ConfirmHardcoreModeDisableAsync(message,
                                                    [parameters = std::move(parameters)](bool approved) mutable {
                                                      if (approved)
                                                      {
                                                        parameters.disable_achievements_hardcore_mode = true;
                                                        BootSystem(std::move(parameters), nullptr);
                                                      }
                                                    });

      // Technically a failure, but user-initiated. Returning false here would try to display a non-existent error.
      Host::OnSystemStopping();
      DestroySystem();
      return BootResult::Success;
    }
  }

  // Are we fast booting? Must be checked after updating game settings.
  if (boot_mode == BootMode::FullBoot && disc_region != DiscRegion::NonPS1 &&
      parameters.override_fast_boot.value_or(static_cast<bool>(g_settings.bios_patch_fast_boot)))
  {
    boot_mode = BootMode::FastBoot;
  }

  // Load BIOS image.
  const std::optional<bool> start_fullscreen = parameters.override_fullscreen.has_value() ?
                                                 std::optional<bool>(parameters.override_fullscreen.value()) :
                                                 (ShouldStartFullscreen() ? std::optional<bool>(true) : std::nullopt);
  if (bool missing_bios = false; !SetBootMode(boot_mode, disc_region, &missing_bios, error))
  {
    Host::OnSystemStopping();
    DestroySystem();
    return missing_bios ? BootResult::MissingBIOS : BootResult::Failure;
  }

  // Component setup.
  if (!Initialize(std::move(disc), disc_region, parameters.force_software_renderer, start_fullscreen, error))
  {
    Host::OnSystemStopping();
    DestroySystem();
    return BootResult::Failure;
  }

  // Check for required subchannel data.
  // Annoyingly we can't do this before initializing, because subchannel data can be loaded from outside the image.
  if (!parameters.ignore_missing_subchannel && !CheckForRequiredSubQ(error))
  {
    BootResult result = BootResult::Failure;
    if (Core::GetBoolSettingValue(Settings::CDROM_SECTION_NAME, "AllowBootingWithoutSBIFile", false))
    {
      Host::ConfirmMessageAsync(
        "images/warning.svg", "Confirm Unsupported Configuration",
        fmt::format(TRANSLATE_FS("System",
                                 "You are attempting to run a libcrypt protected game without an SBI file:\n\n{0}: "
                                 "{1}\n\nThe game will likely not run properly.\n\nPlease check the README for "
                                 "instructions on how to add an SBI file.\n\nDo you wish to continue?"),
                    s_state.running_game_serial, s_state.running_game_title),
        [parameters = std::move(parameters)](bool result) mutable {
          if (result)
          {
            Host::RunOnCoreThread([parameters = std::move(parameters)]() mutable {
              parameters.ignore_missing_subchannel = true;
              BootSystem(std::move(parameters), nullptr);
            });
          }
        });

      // Prevent this boot from going through, but don't treat it as a failure. The user can choose to continue or not.
      result = BootResult::Success;
    }

    Host::OnSystemStopping();
    DestroySystem();
    return result;
  }

  s_state.exe_override = std::move(exe_override);

  UpdateControllers();
  ResetControllers();
  UpdateMemoryCards();
  UpdateMultitaps();

  // Components were reset to power-on state in Initialize(), controllers need to apply force analog on reset.
  SetTaintsFromSettings();
  ResetGameStarted();

  // Good to go.
  s_state.state = State::Running;
  UpdateGTEAspectRatio();
  SPU::GetOutputStream().SetPaused(false);

  // Immediately pausing?
  const bool start_paused = (ShouldStartPaused() || parameters.override_start_paused.value_or(false));

  // Achievement game load request must come before state load, otherwise we can't load state.
  Achievements::OnSystemStarted();

  // try to load the state, if it fails, bail out
  if (!parameters.save_state.empty() &&
      !LoadState(parameters.save_state.c_str(), error, false, start_paused).value_or(false))
  {
    Error::AddPrefixFmt(error, "Failed to load save state file '{}' for booting:\n",
                        Path::GetFileName(parameters.save_state));
    Host::OnSystemStopping();
    DestroySystem();
    return BootResult::Failure;
  }

  // Must be done after state because it can change RAM size.
  CheckForMemorySizeChanges(true);

  InputManager::UpdateHostMouseMode();
  InputManager::SynchronizeBindingHandlerState();

  if (g_settings.inhibit_screensaver)
    InhibitScreensaver(true);

  if (g_settings.enable_gdb_server)
    GDBServer::Initialize(g_settings.gdb_server_port);

  Host::OnSystemStarted(s_state.running_game_path, s_state.running_game_serial, s_state.running_game_title,
                        s_state.running_game_hash, s_state.exe_override);
  DiscordPresence::Update(true);

  if (parameters.load_image_to_ram || g_settings.cdrom_load_image_to_ram)
    CDROM::PrecacheMedia();

  if (parameters.start_media_capture.has_value())
    StartMediaCapture(parameters.start_media_capture.value());

  if (start_paused)
    PauseSystem(true);

  UpdateMemorySaveStateSettings(false);
  UpdateSpeedLimiterState();

  INFO_LOG("System booted in {:.2f}ms", boot_timer.GetTimeMilliseconds());
  PerformanceCounters::Clear();
  ResetThrottler();
  return BootResult::Success;
}

bool System::Initialize(std::unique_ptr<CDImage> disc, DiscRegion disc_region, bool force_software_renderer,
                        std::optional<bool> start_fullscreen, Error* error)
{
  // Cheats have to be loaded first, otherwise we don't apply settings that are used below.
  if (!IsReplayingGPUDump())
  {
    Cheats::ReloadCheats(true, true, true, false, true, true);
    if (Cheats::HasAnySettingOverrides())
      LoadSettings(true);
  }

  s_state.ticks_per_second = ScaleTicksToOverclock(MASTER_CLOCK);
  s_state.frame_number = 1;
  s_state.internal_frame_number = 0;

  s_state.target_speed = g_settings.emulation_speed;
  s_state.video_frame_rate = 0.0f; // Set by GPU::UpdateCRTCConfig()
  s_state.frame_period = 0;
  s_state.next_frame_time = 0;
  s_state.turbo_enabled = false;
  s_state.fast_forward_enabled = false;
  s_state.loading_fast_forward = false;
  s_state.frames_since_flip = 0;
  s_state.frames_since_cd_data_read = LOADING_FAST_FORWARD_IDLE_FRAMES;

  s_state.runahead_frames = 0;
  s_state.rewind_save_interval = 0;
  s_state.rewind_save_counter = 0;
  s_state.rewind_screenshot_requested = false;

  // Game info must be set prior to backend creation because of texture replacements.
  // We don't do it in UpdateRunningGame() when booting because it can fail in a number of locations.
  VideoThread::UpdateGameInfo(s_state.running_game_title, s_state.running_game_serial, s_state.running_game_path,
                              s_state.running_game_hash, false);

  // The backend is created first, so that components can send commands to it when they reset.
  // This can fail due to the application being closed during startup.
  if (!VideoThread::CreateGPUBackend(force_software_renderer ? GPURenderer::Software : g_settings.gpu_renderer,
                                     (g_settings.gpu_vram_size != GPUVRAMSize::Default), false, start_fullscreen,
                                     error))
  {
    // Game info has to be manually cleared since the backend won't shutdown naturally.
    VideoThread::ClearGameInfo();
    return false;
  }

  // Components reset themselves on initialization. Ordering matters, as GPU reset sets timer gates and DMA requests.
  TimingEvents::Initialize();
  Bus::Initialize();
  if (!CPU::CodeCache::Initialize(error))
    return false;

  CPU::Initialize();
  InterruptController::Reset();
  DMA::Initialize();
  Timers::Initialize();

  // CDROM before GPU, that way we don't modeswitch.
  if (!CDROM::Initialize(std::move(disc), disc_region, s_state.running_game_serial, s_state.running_game_title,
                         GetCurrentGameSaveTitle(), error))
  {
    return false;
  }

  if (!PIO::Initialize(error))
    return false;

  GPU::Initialize();

  if (g_settings.gpu_pgxp_enable)
    CPU::PGXP::Initialize();

  Pad::Initialize();
  SPU::Initialize();
  MDEC::Initialize();
  SIO::Initialize();
  PCDrv::Initialize();
  return true;
}

void System::DestroySystem()
{
  DebugAssert(!s_state.system_executing);
  if (s_state.state == State::Shutdown)
    return;

  if (s_state.media_capture)
    StopMediaCapture();

  s_state.gpu_dump_player.reset();

  s_state.undo_load_state.reset();

  GDBServer::Shutdown();

  VideoThread::RunOnThread([]() {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::SystemPaused, false);
    Host::ClearOSDMessages();
  });

  InputManager::ClearEffects();
  InputManager::ClearPausingController();
  InputManager::UpdateHostMouseMode();

  if (g_settings.inhibit_screensaver)
    InhibitScreensaver(false);

  FreeMemorySaveStateStorage(false);

  // unless fsui is running, we don't need sound effects anymore
  if (!VideoThread::IsFullscreenUIRequested())
    SoundEffectManager::Shutdown();

  VideoThread::DestroyGPUBackend();

  Cheats::UnloadAll();
  PCDrv::Shutdown();
  SIO::Shutdown();
  MDEC::Shutdown();
  SPU::Shutdown();
  Timers::Shutdown();
  Pad::Shutdown();
  CDROM::Shutdown();
  GPU::Shutdown();
  DMA::Shutdown();
  PIO::Shutdown();
  CPU::CodeCache::Shutdown();
  CPU::PGXP::Shutdown();
  CPU::Shutdown();
  Bus::Shutdown();
  TimingEvents::Shutdown();
  Achievements::OnSystemDestroyed();
  ClearRunningGame();

  s_state.taints = 0;
  s_state.bios_hash = {};
  s_state.bios_image_info = nullptr;
  s_state.exe_override = {};
  s_state.boot_mode = BootMode::None;
  s_state.vsync_mailbox_fallback = false;
  s_state.frame_step_request = false;
  s_state.link_cable_session_mode = SIOLinkMode::OnDemand;
  s_state.link_cable_session_port = 0;
  s_state.link_cable_session_address = {};

  s_state.state = State::Shutdown;

  // NOTE: Must come after DestroyGPUBackend(), otherwise landing page will display.
  FullscreenUI::OnSystemDestroyed();

  Host::OnSystemDestroyed();

  // Revert to global settings.
  ClearSettingsLayers();
}

void System::AbnormalShutdown(const std::string_view reason)
{
  if (!IsValid())
    return;

  ERROR_LOG("Abnormal shutdown: {}", reason);

  Host::OnSystemAbnormalShutdown(reason);

  // Immediately switch to destroying and exit execution to get out of here.
  s_state.state = State::Stopping;
  Host::OnSystemStopping();
  if (s_state.system_executing)
    InterruptExecution();
  else
    DestroySystem();
}

void System::ClearRunningGame()
{
  UpdateSessionTime(s_state.running_game_serial);

  s_state.running_game_serial.clear();
  s_state.running_game_path.clear();
  s_state.running_game_title.clear();
  s_state.running_game_entry = nullptr;
  s_state.running_game_hash = 0;

  DiscordPresence::Update(true);
}

void System::Execute()
{
  for (;;)
  {
    switch (s_state.state)
    {
      case State::Running:
      {
        s_state.system_executing = true;

        TimingEvents::CommitLeftoverTicks();

        if (s_state.gpu_dump_player) [[unlikely]]
          s_state.gpu_dump_player->Execute();
        else if (s_state.rewinding) [[unlikely]]
          DoRewind();
        else
          CPU::Execute();

        s_state.system_executing = false;
        continue;
      }

      case State::Resetting:
      {
        s_state.state = State::Running;
        ResetSystem();
        continue;
      }

      case State::Stopping:
      {
        DestroySystem();
        return;
      }

      case State::Paused:
      default:
        return;
    }
  }
}

void System::FrameDone()
{
  // Generate any pending samples from the SPU before sleeping, this way we reduce the chances of underruns.
  // TODO: when running ahead, we can skip this (and the flush above)
  if (!IsReplayingGPUDump()) [[likely]]
  {
    MDEC::EndFrame();

    SPU::GeneratePendingSamples();

    Cheats::ApplyFrameEndCodes();

    HTTPDownloader::PollRequests();

    if (Achievements::IsActive())
    {
      // Don't process achievements while the BIOS is booting/loading the game, memory is meaningless.
      if (s_state.game_started)
        Achievements::FrameUpdate();
      else
        Achievements::IdleUpdate();
    }
  }

  DiscordPresence::Poll();

  // Save states for runahead.
  if (s_state.runahead_frames > 0)
  {
    // We don't want to poll during replay, because otherwise we'll lose frames.
    if (s_state.runahead_replay_frames == 0)
    {
      // For runahead, poll input early, that way we can use the remainder of this frame to replay.
      // *technically* this means higher input latency (by less than a frame), but runahead itself
      // counter-acts that.
      Host::PumpMessagesOnCoreThread();
      InputManager::PollSources();
      CheckForAndExitExecution();
    }

    if (DoRunahead())
    {
      // running ahead, get it done as soon as possible
      return;
    }

    // Late submission of frame. This is needed because the input poll can determine whether we need to rewind.
    GPU::QueuePresentCurrentFrame();

    SaveMemoryState(AllocateRunaheadSaveState(), true);
  }

  // Save states for rewind. This is not reached when replaying frames for runahead.
  if (s_state.rewind_save_interval > 0)
  {
    if (s_state.rewind_save_counter == 0)
      SaveRewindState();
    else
      s_state.rewind_save_counter--;
  }

  Timer::Value current_time = Timer::GetCurrentValue();
  GTE::UpdateFreecam(current_time);

  // memory card fast forward
  if (s_state.memory_card_fast_forward_frames > 0)
  {
    s_state.memory_card_fast_forward_frames--;
    if (s_state.memory_card_fast_forward_frames == 0)
      UpdateSpeedLimiterState();
  }

  // fast forward while loading: no flips for a while, but the CD is still delivering data
  s_state.frames_since_flip += (s_state.frames_since_flip != 0xFF);
  s_state.frames_since_cd_data_read += (s_state.frames_since_cd_data_read != 0xFF);
  if (!s_state.loading_fast_forward)
  {
    if (g_settings.fast_forward_loading && s_state.frames_since_flip >= LOADING_FAST_FORWARD_ENTER_FRAMES &&
        s_state.frames_since_cd_data_read < s_state.frames_since_flip &&
        s_state.frames_since_cd_data_read < LOADING_FAST_FORWARD_IDLE_FRAMES) [[unlikely]]
    {
      DEV_LOG("Loading fast forward started at frame {} after {} frames without flip.", s_state.frame_number,
              s_state.frames_since_flip);
      s_state.loading_fast_forward = true;
      UpdateSpeedLimiterState();
    }
  }
  else if (!g_settings.fast_forward_loading || s_state.frames_since_cd_data_read >= LOADING_FAST_FORWARD_IDLE_FRAMES)
  {
    DEV_LOG("Loading fast forward ended by CD idle at frame {}.", s_state.frame_number);
    s_state.loading_fast_forward = false;
    UpdateSpeedLimiterState();
  }

  // Frame step after runahead, otherwise the pause takes precedence and the replay never happens.
  if (s_state.frame_step_request)
  {
    s_state.frame_step_request = false;
    PauseSystem(true);
  }

  // Keep the frame schedule in phase with vblank. This has to happen before the pre-frame sleep calculation below,
  // since that uses next_frame_time, and it covers every path that advances next_frame_time.
  LockThrottlerToVBlank(current_time);

  // pre-frame sleep accounting (input lag reduction)
  const Timer::Value pre_frame_sleep_until = s_state.next_frame_time + s_state.pre_frame_sleep_time;
  s_state.last_active_frame_time = current_time - s_state.frame_start_time;
  if (s_state.pre_frame_sleep)
    AccumulatePreFrameSleepTime(current_time);

  // pre-frame sleep (input lag reduction)
  // if we're running over, then fall through to the normal Throttle() case which will fix up next_frame_time.
  if (s_state.pre_frame_sleep && pre_frame_sleep_until > current_time)
  {
    // don't sleep if it's under 1ms, because we're just going to overshoot (or spin).
    if (Timer::ConvertValueToMilliseconds(pre_frame_sleep_until - current_time) >= 1)
    {
      Throttle(current_time, pre_frame_sleep_until);
      current_time = Timer::GetCurrentValue();
    }
    else
    {
      // still need to update next_frame_time
      s_state.next_frame_time += s_state.frame_period;
    }
  }
  else
  {
    if (s_state.throttler_enabled)
      Throttle(current_time, s_state.next_frame_time);
  }

  s_state.frame_start_time = current_time;

  // Input poll already done above
  if (s_state.runahead_frames == 0)
  {
    Host::PumpMessagesOnCoreThread();
    InputManager::PollSources();
  }

  // Frame step can still trigger exit
  CheckForAndExitExecution();

  // Update input OSD if we're running
  if (g_settings.display_show_inputs)
    ImGuiManager::UpdateInputOverlay();
}

bool System::GetFramePresentationParameters(GPUBackendFramePresentationParameters* frame)
{
  const Timer::Value current_time = Timer::GetCurrentValue();

  frame->frame_number = s_state.frame_number;
  frame->internal_frame_number = s_state.internal_frame_number;

  // explicit present (frame pacing)
  const bool is_unique_frame = (s_state.last_presented_internal_frame_number != s_state.internal_frame_number);
  s_state.last_presented_internal_frame_number = s_state.internal_frame_number;

  const bool is_duplicate_frame = (s_state.skip_presenting_duplicate_frames && !is_unique_frame &&
                                   s_state.skipped_frame_count < MAX_SKIPPED_DUPLICATE_FRAME_COUNT);
  const bool skip_this_frame =
    ((is_duplicate_frame || (!s_state.optimal_frame_pacing && current_time > s_state.next_frame_time &&
                             s_state.skipped_frame_count < MAX_SKIPPED_TIMEOUT_FRAME_COUNT)) &&
     !IsExecutionInterrupted());
  frame->update_performance_counters = !is_duplicate_frame;
  frame->present_frame = !skip_this_frame;
  frame->present_time = (s_state.optimal_frame_pacing && s_state.throttler_enabled && !IsExecutionInterrupted()) ?
                          s_state.next_frame_time :
                          0;
  frame->present_period = (s_state.throttler_enabled && !IsExecutionInterrupted()) ? s_state.frame_period : 0;

  // Video capture setup.
  frame->media_capture = nullptr;
  if (MediaCapture* cap = s_state.media_capture.get(); cap && cap->IsCapturingVideo())
  {
    frame->media_capture = cap;

    if (cap->GetVideoFPS() != s_state.video_frame_rate) [[unlikely]]
    {
      std::string next_capture_path = cap->GetNextCapturePath();
      const u32 video_width = cap->GetVideoWidth();
      const u32 video_height = cap->GetVideoHeight();
      INFO_LOG("Video frame rate changed, switching to new capture file {}", Path::GetFileName(next_capture_path));

      const MediaCaptureMode mode = cap->GetCaptureMode();
      StopMediaCapture();
      StartMediaCapture(mode, std::move(next_capture_path), video_width, video_height);
      frame->media_capture = s_state.media_capture.get();
    }
  }

  if (!skip_this_frame)
  {
    s_state.skipped_frame_count = 0;
  }
  else
  {
    DEBUG_LOG("Skipping displaying frame");
    s_state.skipped_frame_count++;
  }

  // Rewind screenshot, the state gets saved to the front slot at the end of this frame.
  frame->rewind_screenshot_slot = INVALID_REWIND_SLOT;
  if (s_state.rewind_save_interval > 0 && s_state.rewind_save_counter == 0)
  {
    frame->rewind_screenshot_slot = s_state.rewind_save_state_front;
    s_state.rewind_screenshot_requested = true;
  }

  // Still need to submit frame if we're capturing, even if it's a dupe.
  return (!is_duplicate_frame || frame->media_capture || frame->rewind_screenshot_slot != INVALID_REWIND_SLOT);
}

float System::GetVideoFrameRate()
{
  return s_state.video_frame_rate;
}

void System::SetVideoFrameRate(float frequency)
{
  if (s_state.video_frame_rate == frequency)
    return;

  VERBOSE_COLOR_LOG(StrongOrange, "Video frame rate changed from {:.2f} to {:.2f} fps", s_state.video_frame_rate,
                    frequency);
  s_state.video_frame_rate = frequency;
  UpdateThrottlePeriod();
  UpdateRewindSaveInterval();
}

void System::UpdateThrottlePeriod()
{
  if (s_state.target_speed > std::numeric_limits<double>::epsilon())
  {
    const double target_speed =
      std::max(static_cast<double>(s_state.target_speed), std::numeric_limits<double>::epsilon());
    s_state.frame_period =
      Timer::ConvertSecondsToValue(1.0 / (static_cast<double>(s_state.video_frame_rate) * target_speed));
  }
  else
  {
    s_state.frame_period = 1;
  }

  ResetThrottler();
}

void System::ResetThrottler()
{
  const Timer::Value current_time = Timer::GetCurrentValue();
  s_state.next_frame_time = current_time + s_state.frame_period;
  s_state.pre_frame_sleep_time = 0;

  // The new schedule is relative to now, which is a random phase relative to vblank. Snap it into phase immediately,
  // otherwise the first frames could be presented up to a frame later than necessary.
  s_state.vsync_phase_snap = true;
  LockThrottlerToVBlank(current_time);
}

void System::Throttle(Timer::Value current_time, Timer::Value sleep_until)
{
  // If we're running too slow, advance the next frame time based on the time we lost. Effectively skips
  // running those frames at the intended time, because otherwise if we pause in the debugger, we'll run
  // hundreds of frames when we resume.
  if (current_time > sleep_until)
  {
    const Timer::Value diff = static_cast<s64>(current_time) - static_cast<s64>(s_state.next_frame_time);
    s_state.next_frame_time += (diff / s_state.frame_period) * s_state.frame_period + s_state.frame_period;
    return;
  }

  // If we are running the GDB server and have clients, process events while we wait instead of only sleeping.
  // That way in a query->response->query->response chain, we don't process only one message per frame.
  // Host event loops generally have millisecond precision, so stop waiting slightly early and sleep the remainder.
  if (GDBServer::HasAnyClients())
  {
    const Timer::Value event_wait_until = sleep_until - Timer::ConvertMillisecondsToValue(1.0);
    while (System::IsRunning() && Timer::GetCurrentValue() < event_wait_until)
      Host::PumpMessagesOnCoreThread(event_wait_until);

    if (!System::IsRunning())
      return;
  }

  // Only need an exact sleep for pre-frame sleep, since the frame is scheduled to finish just in time.
  // Otherwise waking slightly late is harmless, the video thread handles the presentation timing.
  // In the worst case, input would get polled up to 0.5ms later than originally expected which isn't
  // going to hurt anything. If you have that little frame budget, disable optimal frame pacing.
  Timer::SleepUntil(sleep_until, s_state.pre_frame_sleep);

#if 0
  const Timer::Value time_after_sleep = Timer::GetCurrentValue();
  DEV_LOG("Asked for {:.2f} ms, slept for {:.2f} ms, {:.2f} ms {}",
          Timer::ConvertValueToMilliseconds(s_state.next_frame_time - current_time),
          Timer::ConvertValueToMilliseconds(time_after_sleep - current_time),
          Timer::ConvertValueToMilliseconds((time_after_sleep < s_state.next_frame_time) ?
                                              (s_state.next_frame_time - time_after_sleep) :
                                              (time_after_sleep - s_state.next_frame_time)),
          (time_after_sleep < s_state.next_frame_time) ? "early" : "late");
#endif

  s_state.next_frame_time += s_state.frame_period;
}

void System::LockThrottlerToVBlank(Timer::Value current_time)
{
  // VSync phase lock
  // ================
  //
  // With optimal frame pacing, each frame is queued to the video thread with present_time = next_frame_time, i.e. the
  // time the core thread starts the following frame. The video thread renders it, sleeps until present_time, and then
  // presents. With blocking (FIFO) vsync the present call doesn't return until the frame has flipped, so
  // VideoPresenter records the time it returns as the time of the most recent vblank
  // (VideoPresenter::GetLastVBlankTime). On D3D11/D3D12, the frame latency waitable object, or waiting for vblank in
  // exclusive fullscreen on D3D11, provides the same blocking, see D3DCommon::PresentSwapChain().
  //
  // When syncing to the host refresh rate, frame_period is the host refresh period (or a multiple of it, when the host
  // refresh rate is a multiple of the console's, or with subframes, which are presented one refresh apart), so
  // emulation and display run at the same rate, but the throttler's schedule starts at an arbitrary point
  // (ResetThrottler() uses the current time). The offset between present_time (P below) and the following vblank can be
  // anywhere in the period, and every frame waits that long to be displayed. If it's very small, a little jitter makes
  // a frame miss its vblank:
  //
  //                 vblank                          vblank
  //                   |                               |
  //    wanted:        |                        P----->|  displayed after the margin
  //    random phase:  |   P-------------------------->|  displayed after most of a period
  //    just missed:   |                               |P------------------------------> next vblank, a period late
  //
  // This function shifts next_frame_time so that present_time lands vsync_present_margin before a vblank. Because
  // the periods match, only the phase needs correcting: the error is taken modulo the refresh period and wrapped to
  // [-period/2, period/2), so the schedule moves whichever way is shorter. When resetting the throttler, the full
  // correction is applied at once, since nothing is running yet. Every frame after that, a small fraction is applied,
  // clamped to frame_period/64, to track drift between the reported and actual host refresh rates without audibly
  // changing emulation speed.
  //
  // If there's no recent vblank time when resetting, e.g. at boot, or after a pause where nothing was presented, the
  // full correction is applied on the first frame that has one instead. Slewing there from a random phase would be
  // unsafe: moving earlier across a vblank shifts frames to the following vblank one fraction at a time, so the gap
  // from present_time to vblank grows gradually instead of jumping, and VideoPresenter can't tell that a frame has
  // been queued.
  //
  // This doesn't recover from a missed vblank by itself. A frame that misses keeps the video thread blocked past the
  // next frame's present_time, and from then on every frame is displayed one vblank late, because the queue never
  // drains at matched rates. VideoPresenter::ShouldPresentFrame() detects that and drops one frame. Since we're still
  // in phase, the frame after that makes its vblank again. When each frame spans several refreshes, a frame that misses
  // its vblank is still displayed before the next frame's present_time, so there's no backlog to recover from. That
  // isn't true for subframes, so VideoPresenter::ShouldPresentSubframe() skips a late subframe instead.
  //
  // The margin is how long the frame has to be rendered and displayed. It starts at VSYNC_PRESENT_MARGIN_MS, which is
  // enough for most setups, but some need longer, e.g. exclusive fullscreen on D3D. If a frame which was presented on
  // time still misses its vblank, the margin is increased by VSYNC_PRESENT_MARGIN_STEP_MS, up to a quarter of a
  // refresh. Frames which were presented late, e.g. because emulation or rendering took too long, don't count, since a
  // larger margin wouldn't have helped them. It resets when the speed limiter settings are updated.
  //
  // If frames keep missing with the largest margin, the GPU can't finish them in time. Since a blocking present also
  // stops the next frame from being rendered until this one is displayed, that halves the frame rate, even when the GPU
  // could keep up with frames overlapping. So we switch to mailbox, which doesn't block, unless the user disabled it.
  //
  // Only enabled when syncing to host (the periods must match), with optimal frame pacing (we need present_time), and
  // with vsync enabled (we need blocking presents for vblank times).

  if (!s_state.vsync_phase_lock)
    return;

  // Don't use stale vblank times, e.g. if the window was hidden.
  const Timer::Value vblank_time = VideoPresenter::GetLastVBlankTime();
  if (vblank_time == 0 || static_cast<s64>(current_time - vblank_time) >
                            static_cast<s64>(Timer::ConvertSecondsToValue(VSYNC_PHASE_LOCK_TIMEOUT)))
  {
    s_state.vsync_phase_snap = true;
    return;
  }

  const s64 frame_period = static_cast<s64>(s_state.frame_period);
  const s64 period = frame_period / s_state.vsync_presents_per_frame;
  const u32 missed_vblank_count = VideoPresenter::GetMissedVBlankCount();
  if (missed_vblank_count != s_state.vsync_missed_vblank_count)
  {
    s_state.vsync_missed_vblank_count = missed_vblank_count;
    if (s_state.vsync_present_margin >= static_cast<Timer::Value>(period / 4))
    {
      s_state.vsync_miss_score += VSYNC_MISS_PENALTY;
      if (s_state.vsync_miss_score >= VSYNC_MISS_LIMIT && !s_state.vsync_mailbox_fallback &&
          g_settings.display_mailbox_presentation == SettingOverrideMode::Automatic)
      {
        WARNING_LOG("Frames are repeatedly missing vblank with FIFO, requesting Mailbox.");
        s_state.vsync_mailbox_fallback = true;
        UpdateDisplayVSync();
        return;
      }
    }

    s_state.vsync_present_margin =
      std::max(s_state.vsync_present_margin,
               std::min(s_state.vsync_present_margin + Timer::ConvertMillisecondsToValue(VSYNC_PRESENT_MARGIN_STEP_MS),
                        static_cast<Timer::Value>(period / 4)));
    DEV_LOG("Frame missed vblank, increasing present margin to {:.2f} ms",
            Timer::ConvertValueToMilliseconds(s_state.vsync_present_margin));
  }
  else if (s_state.vsync_miss_score > 0)
  {
    s_state.vsync_miss_score--;
  }

  // Frames are presented at the next frame time, we want that to be just before vblank. Any vblank works as a
  // reference, including those of subframes, since they're all a multiple of the refresh period apart. Wrap the error
  // to within half a period, so we move in whichever direction is closer.
  const s64 target_time = static_cast<s64>(vblank_time) - static_cast<s64>(s_state.vsync_present_margin);
  s64 error = (target_time - static_cast<s64>(s_state.next_frame_time)) % period;
  if (error >= (period / 2))
    error -= period;
  else if (error < -(period / 2))
    error += period;

  // Unless snapping, only nudge it, so that emulation speed changes by less than 2%.
  if (!std::exchange(s_state.vsync_phase_snap, false))
    error = std::clamp<s64>(error / 8, -(frame_period / 64), frame_period / 64);

  s_state.next_frame_time = static_cast<Timer::Value>(static_cast<s64>(s_state.next_frame_time) + error);
}

void System::SingleStepCPU()
{
  CPU::SetSingleStepFlag();

  // If this gets called when the system is executing, we're not going to end up here..
  if (IsPaused())
    PauseSystem(false);
}

void System::IncrementFrameNumber()
{
  s_state.frame_number++;
}

void System::IncrementInternalFrameNumber()
{
  if (IsFastForwardingBoot()) [[unlikely]]
  {
    // Need to turn off present throttle.
    s_state.internal_frame_number++;
    UpdateSpeedLimiterState();
    return;
  }

  s_state.internal_frame_number++;
  s_state.frames_since_flip = 0;
  if (s_state.loading_fast_forward) [[unlikely]]
  {
    DEV_LOG("Loading fast forward ended by flip at frame {}.", s_state.frame_number);
    s_state.loading_fast_forward = false;
    UpdateSpeedLimiterState();
  }
}

bool System::DoState(StateWrapper& sw, bool update_display)
{
  if (!sw.DoMarker("System"))
    return false;

  ConsoleRegion state_region = s_state.region;
  if (sw.GetVersion() < 74) [[unlikely]]
  {
    u32 region32 = static_cast<u32>(s_state.region);
    sw.Do(&region32);
    state_region = static_cast<ConsoleRegion>(region32);
  }
  else
  {
    sw.Do(&state_region, ConsoleRegion::PAL);
  }
  if (sw.IsReading() && state_region != s_state.region) [[unlikely]]
  {
    WARNING_LOG("Region mismatch: System: {} | State: {}", Settings::GetConsoleRegionName(s_state.region),
                Settings::GetConsoleRegionName(state_region));
    Host::AddIconOSDMessage(
      OSDMessageType::Error, "StateRegionMismatch", ICON_EMOJI_WARNING,
      TRANSLATE_STR("System", "This save state was created with a different console region, and may be unstable."));
  }

  u32 state_taints = s_state.taints;
  sw.DoEx(&state_taints, 75, static_cast<u32>(0));
  if (state_taints != s_state.taints) [[unlikely]]
  {
    WarnAboutStateTaints(state_taints);
    s_state.taints |= state_taints;
  }

  sw.Do(&s_state.frame_number);
  sw.Do(&s_state.internal_frame_number);
  sw.DoEx(&s_state.game_started, 93, true);

  // Current media might not have a detectable entry point, in which case it should always be started.
  if (sw.IsReading() && !s_state.game_started)
    ResetGameStarted();

  BIOS::ImageInfo::Hash bios_hash = s_state.bios_hash;
  sw.DoBytesEx(bios_hash.data(), BIOS::ImageInfo::HASH_SIZE, 58, s_state.bios_hash.data());
  if (sw.IsReading() && bios_hash != s_state.bios_hash) [[unlikely]]
  {
    WARNING_LOG("BIOS hash mismatch: System: {} | State: {}", BIOS::ImageInfo::GetHashString(s_state.bios_hash),
                BIOS::ImageInfo::GetHashString(bios_hash));
    Host::AddIconOSDMessage(
      OSDMessageType::Error, "StateBIOSMismatch", ICON_EMOJI_WARNING,
      TRANSLATE_STR("System", "This save state was created with a different BIOS. This may cause stability issues."));
  }

  if (!sw.DoMarker("CPU") || !CPU::DoState(sw))
    return false;

  if (sw.IsReading())
  {
    CPU::CodeCache::Reset();
    if (g_settings.gpu_pgxp_enable)
      CPU::PGXP::Reset();
  }

  const u32 old_ram_size = g_bus.ram_size;
  if (!sw.DoMarker("Bus") || !Bus::DoState(sw))
    return false;

  // PGXP memory is sized from the RAM size, and the state can change it.
  if (g_settings.gpu_pgxp_enable && g_bus.ram_size != old_ram_size)
  {
    CPU::PGXP::Shutdown();
    CPU::PGXP::Initialize();
  }

  if (!sw.DoMarker("DMA") || !DMA::DoState(sw))
    return false;

  if (!sw.DoMarker("InterruptController") || !InterruptController::DoState(sw))
    return false;

  if (!sw.DoMarker("GPU") || !GPU::DoState(sw))
    return false;

  if (!sw.DoMarker("CDROM") || !CDROM::DoState(sw))
    return false;

  if (!sw.DoMarker("Pad") || !Pad::DoState(sw, false, false))
    return false;

  if (!sw.DoMarker("Timers") || !Timers::DoState(sw))
    return false;

  if (!sw.DoMarker("SPU") || !SPU::DoState(sw))
    return false;

  if (!sw.DoMarker("MDEC") || !MDEC::DoState(sw))
    return false;

  if (!sw.DoMarker("SIO") || !SIO::DoState(sw))
    return false;

  if (sw.GetVersion() >= 77)
  {
    if (!sw.DoMarker("PIO") || !PIO::DoState(sw))
      return false;
  }

  if (!sw.DoMarker("Events") || !TimingEvents::DoState(sw))
    return false;

  if (sw.IsReading())
    SIO::RescheduleAfterStateLoad();

  if (!sw.DoMarker("Overclock"))
    return false;

  bool cpu_overclock_active = g_settings.cpu_overclock_active;
  u32 cpu_overclock_numerator = g_settings.cpu_overclock_numerator;
  u32 cpu_overclock_denominator = g_settings.cpu_overclock_denominator;
  sw.Do(&cpu_overclock_active);
  sw.Do(&cpu_overclock_numerator);
  sw.Do(&cpu_overclock_denominator);

  // Same limit as Settings, the SPU's tick divider (numerator * 768) overflows above it.
  if (cpu_overclock_numerator == 0 || cpu_overclock_denominator == 0 ||
      cpu_overclock_numerator > static_cast<u32>(std::numeric_limits<TickCount>::max() / 768)) [[unlikely]]
  {
    ERROR_LOG("Invalid CPU overclock in save state: {}/{}", cpu_overclock_numerator, cpu_overclock_denominator);
    return false;
  }

  if (sw.IsReading() && (cpu_overclock_active != g_settings.cpu_overclock_active ||
                         (cpu_overclock_active && (g_settings.cpu_overclock_numerator != cpu_overclock_numerator ||
                                                   g_settings.cpu_overclock_denominator != cpu_overclock_denominator))))
  {
    WARNING_LOG("Save state overclock does not match current configuration (state: {}%, current: {}%)",
                cpu_overclock_active ?
                  Settings::CPUOverclockFractionToPercent(cpu_overclock_numerator, cpu_overclock_denominator) :
                  100u,
                g_settings.cpu_overclock_enable ? g_settings.GetCPUOverclockPercent() : 100u);
    UpdateOverclock(cpu_overclock_numerator, cpu_overclock_denominator, cpu_overclock_active);
  }

  if (!sw.DoMarkerEx("Cheevos", 56) || !Achievements::DoState(sw))
    return false;

  if (sw.HasError())
    return false;

  // If we're paused, need to update the display FB.
  if (update_display)
    GPU::UpdateDisplay(false);

  return true;
}

System::MemorySaveState& System::AllocateRunaheadSaveState()
{
  const u32 max_count = static_cast<u32>(s_state.runahead_save_states.size());
  DebugAssert(s_state.runahead_save_state_count <= max_count);
  if (s_state.runahead_save_state_count < max_count)
    s_state.runahead_save_state_count++;

  MemorySaveState& ret = s_state.runahead_save_states[s_state.runahead_save_state_front];
  s_state.runahead_save_state_front = (s_state.runahead_save_state_front + 1) % max_count;
  return ret;
}

System::MemorySaveState& System::GetFirstRunaheadSaveState()
{
  const u32 max_count = static_cast<u32>(s_state.runahead_save_states.size());
  DebugAssert(s_state.runahead_save_state_count > 0);

  const s32 front =
    static_cast<s32>(s_state.runahead_save_state_front) - static_cast<s32>(s_state.runahead_save_state_count);
  const u32 idx = static_cast<u32>((front < 0) ? (front + static_cast<s32>(max_count)) : front);
  return s_state.runahead_save_states[idx];
}

size_t System::GetMaxGPUMemoryStateSize()
{
  const bool vram_2mb = IsValid() ? GPU::Is2MBVRAMEnabled() : (g_settings.gpu_vram_size != GPUVRAMSize::Default);
  return (vram_2mb ? VRAM_2MB_SIZE : VRAM_1MB_SIZE) + (sizeof(u16) * GPU_CLUT_SIZE) + sizeof(GPUTextureCacheLines) +
         (g_settings.gpu_texture_cache ? GPUTextureCache::MAX_SAVE_STATE_DATA_SIZE : 0);
}

size_t System::GetRewindSlotSize()
{
  return Common::AlignUpPow2(GetMaxSaveStateSize(true, false), HOST_CACHE_LINE_SIZE) +
         Common::AlignUpPow2(GetMaxGPUMemoryStateSize(), HOST_CACHE_LINE_SIZE) +
         Common::AlignUpPow2(REWIND_SCREENSHOT_SIZE, HOST_CACHE_LINE_SIZE);
}

bool System::AllocateMemorySaveStates(u32 rewind_count, u32 runahead_count, Error* error)
{
  const size_t rewind_state_size = GetMaxSaveStateSize(true, false);
  const size_t runahead_state_size = GetMaxSaveStateSize(true, true);
  const size_t gpu_state_size = GetMaxGPUMemoryStateSize();
  const u64 total_size = static_cast<u64>(GetRewindSlotSize()) * rewind_count +
                         static_cast<u64>(Common::AlignUpPow2(runahead_state_size, HOST_CACHE_LINE_SIZE) +
                                          Common::AlignUpPow2(gpu_state_size, HOST_CACHE_LINE_SIZE)) *
                           runahead_count;
  DEV_LOG("Allocating {} bytes for {} rewind and {} runahead states", total_size, rewind_count, runahead_count);

  if (total_size <= std::numeric_limits<size_t>::max())
  {
    s_state.memory_save_state_buffer =
      Common::make_unique_aligned_for_overwrite<u8[]>(HOST_CACHE_LINE_SIZE, static_cast<size_t>(total_size));
  }
  if (!s_state.memory_save_state_buffer)
  {
    Error::SetStringFmt(error, "Failed to allocate {} MB of memory.", total_size / 1048576);
    return false;
  }

  u8* ptr = s_state.memory_save_state_buffer.get();
  const auto take = [&ptr](size_t size) {
    return std::span<u8>(std::exchange(ptr, ptr + Common::AlignUpPow2(size, HOST_CACHE_LINE_SIZE)), size);
  };

  s_state.rewind_save_states.resize(rewind_count);
  s_state.rewind_slot_metadata.resize(rewind_count);
  for (u32 i = 0; i < rewind_count; i++)
  {
    s_state.rewind_save_states[i].state_data = take(rewind_state_size);
    s_state.rewind_save_states[i].gpu_state_data = take(gpu_state_size);
    s_state.rewind_slot_metadata[i].screenshot_data =
      std::span<u32>(reinterpret_cast<u32*>(take(REWIND_SCREENSHOT_SIZE).data()), REWIND_SCREENSHOT_SIZE / sizeof(u32));
  }

  s_state.runahead_save_states.resize(runahead_count);
  for (MemorySaveState& mss : s_state.runahead_save_states)
  {
    mss.state_data = take(runahead_state_size);
    mss.gpu_state_data = take(gpu_state_size);
  }

  DebugAssert(ptr == s_state.memory_save_state_buffer.get() + total_size);
  return true;
}

bool System::AllocateRunaheadTextures(bool recycle_old_textures)
{
  Error error;
  if (GPUBackend::AllocateRunaheadSaveStates(s_state.runahead_save_states, recycle_old_textures, &error))
    return true;

  ERROR_LOG("Failed to allocate {} runahead save states: {}", s_state.runahead_save_states.size(),
            error.GetDescription());
  Host::AddIconOSDMessage(
    OSDMessageType::Error, "RunaheadError", ICON_EMOJI_NO_ENTRY_SIGN, TRANSLATE_STR("System", "Runahead Disabled"),
    fmt::format(TRANSLATE_FS("System", "Failed to allocate runahead states: {}"), error.GetDescription()));
  s_state.runahead_save_states = std::vector<MemorySaveState>();
  if (s_state.rewind_save_states.empty())
    s_state.memory_save_state_buffer.reset();
  s_state.runahead_frames = 0;
  s_state.runahead_replay_frames = 0;
  s_state.runahead_replay_pending = false;
  return false;
}

void System::FreeMemorySaveStateStorage(bool recycle_textures)
{
  // Clear counts first, so that the rewind window doesn't try to access any slots after the sync below.
  ClearRunaheadSaveStates();
  ClearRewindSaveStates();

  if (!s_state.memory_save_state_buffer)
    return;

  // The video thread writes VRAM and screenshots to the buffer, so it has to be finished before we free it.
  VideoThread::RunOnThreadAndSync([recycle_textures]() {
    DestroyRewindVideoThreadResources();
    for (MemorySaveState& mss : s_state.runahead_save_states)
    {
      if (recycle_textures && g_gpu_device)
        g_gpu_device->RecycleTexture(std::move(mss.vram_texture));
      else
        mss.vram_texture.reset();
    }
  });

  s_state.runahead_save_states = std::vector<MemorySaveState>();
  s_state.rewind_save_states = std::vector<MemorySaveState>();
  s_state.rewind_slot_metadata = std::vector<RewindSlotMetadata>();
  s_state.memory_save_state_buffer.reset();
}

void System::ClearRunaheadSaveStates()
{
  s_state.runahead_save_state_front = 0;
  s_state.runahead_save_state_count = 0;
}

void System::ClearRewindSaveStates()
{
  s_state.rewind_save_state_front = 0;
  s_state.rewind_save_state_count = 0;
  s_state.rewinding = false;

  // immediately save a rewind state next frame
  s_state.rewind_save_counter = 0;
  s_state.rewind_screenshot_requested = false;
}

void System::ClearMemorySaveStates(bool reallocate_resources, bool recycle_textures)
{
  ClearRunaheadSaveStates();
  ClearRewindSaveStates();

  // Sizes may have changed, so the number of slots has to be recomputed too.
  if (reallocate_resources && (s_state.rewind_save_interval > 0 || s_state.runahead_frames > 0))
    UpdateMemorySaveStateSettings(recycle_textures);
}

void System::ReallocateRunaheadTextures(bool recycle_textures)
{
  ClearRunaheadSaveStates();
  if (!s_state.runahead_save_states.empty())
    AllocateRunaheadTextures(recycle_textures);
}

void System::LoadMemoryState(MemorySaveState& mss, bool is_rollback, bool update_display)
{
#ifdef PROFILE_MEMORY_SAVE_STATES
  Timer load_timer;
#endif

  StateWrapper sw(mss.state_data.first(mss.state_size), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
  DoMemoryState(sw, mss, is_rollback, update_display);
  DebugAssert(!sw.HasError());

#ifdef PROFILE_MEMORY_SAVE_STATES
  DEV_LOG("Loaded frame {} from memory state took {:.4f} ms", s_state.frame_number, load_timer.GetTimeMilliseconds());
#else
  DEBUG_LOG("Loaded frame {} from memory state", s_state.frame_number);
#endif
}

void System::SaveMemoryState(MemorySaveState& mss, bool is_rollback)
{
#ifdef PROFILE_MEMORY_SAVE_STATES
  Timer save_timer;
#endif

  StateWrapper sw(mss.state_data, StateWrapper::Mode::Write, SAVE_STATE_VERSION);
  DoMemoryState(sw, mss, is_rollback, false);
  DebugAssert(!sw.HasError());
  mss.state_size = static_cast<u32>(sw.GetPosition());

#ifdef PROFILE_MEMORY_SAVE_STATES
  DEV_LOG("Saving frame {} to memory state took {} bytes and {:.4f} ms", s_state.frame_number, mss.state_size,
          save_timer.GetTimeMilliseconds());
#else
  DEBUG_LOG("Saving frame {} to memory state", s_state.frame_number);
#endif
}

void System::DoMemoryState(StateWrapper& sw, MemorySaveState& mss, bool is_rollback, bool update_display)
{
#if defined(_DEBUG) || defined(_DEVEL)
#define SAVE_COMPONENT(name, expr)                                                                                     \
  do                                                                                                                   \
  {                                                                                                                    \
    Assert(sw.DoMarker(name));                                                                                         \
    if (!(expr)) [[unlikely]]                                                                                          \
      Panic("Failed to memory save " name);                                                                            \
  } while (0)
#else
#define SAVE_COMPONENT(name, expr) expr
#endif
  sw.Do(&s_state.frame_number);
  sw.Do(&s_state.internal_frame_number);
  sw.Do(&s_state.game_started);

  SAVE_COMPONENT("CPU", CPU::DoMemoryState(sw));

  // Rewind doesn't save PGXP state, so clear it, which falls back to imprecise geometry until it's written again.
  if (CPU::PGXP::ShouldSavePGXPState(is_rollback))
    CPU::PGXP::DoState(sw);
  else if (sw.IsReading() && g_settings.gpu_pgxp_enable)
    CPU::PGXP::Reset();

  SAVE_COMPONENT("Bus", Bus::DoState(sw));
  SAVE_COMPONENT("DMA", DMA::DoMemoryState(sw));
  SAVE_COMPONENT("InterruptController", InterruptController::DoMemoryState(sw));

  GPU::DoMemoryState(sw, mss);

  SAVE_COMPONENT("CDROM", CDROM::DoMemoryState(sw));
  SAVE_COMPONENT("Pad", Pad::DoState(sw, true, is_rollback));
  SAVE_COMPONENT("Timers", Timers::DoMemoryState(sw));
  SAVE_COMPONENT("SPU", SPU::DoMemoryState(sw));
  SAVE_COMPONENT("MDEC", MDEC::DoMemoryState(sw));
  SAVE_COMPONENT("SIO", SIO::DoMemoryState(sw));
  SAVE_COMPONENT("PIO", PIO::DoState(sw));
  SAVE_COMPONENT("Events", TimingEvents::DoState(sw));
  SAVE_COMPONENT("Achievements", Achievements::DoState(sw));

#undef SAVE_COMPONENT

  // Rewinding can change the data on the cards. The events have to be loaded first, the delay is from the current time.
  if (sw.IsReading() && !is_rollback)
  {
    for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
    {
      if (MemoryCard* card = Pad::GetMemoryCard(i))
        card->QueueFileSave();
    }
  }

  if (update_display)
    GPU::UpdateDisplay(false);
}

bool System::LoadBIOS(bool* using_auto_select, Error* error)
{
  std::optional<BIOS::Image> bios_image = BIOS::GetBIOSImage(s_state.region, using_auto_select, error);
  if (!bios_image.has_value())
    return false;

  s_state.bios_image_info = bios_image->info;
  s_state.bios_hash = bios_image->hash;
  if (s_state.bios_image_info)
  {
    INFO_LOG("Using BIOS: {}", s_state.bios_image_info->description);
    INFO_LOG("BIOS Version: {}", s_state.bios_image_info->version ? s_state.bios_image_info->version : "Unknown");
    INFO_LOG("BIOS Region: {}", Settings::GetConsoleRegionName(s_state.bios_image_info->region));
  }
  else
  {
    WARNING_LOG("Using an unknown BIOS: {}", BIOS::ImageInfo::GetHashString(s_state.bios_hash));
  }

  // Running the BIOS without any media, report its version as the title. Serial stays empty, so it's not a "game".
  if (s_state.running_game_path.empty())
    s_state.running_game_title = GetBIOSTitle();

  std::memcpy(g_bus.bios, bios_image->data.data(), Bus::BIOS_SIZE);
  return true;
}

std::string System::GetBIOSTitle()
{
  const BIOS::ImageInfo* const info = s_state.bios_image_info;
  if (!info)
    return TRANSLATE_STR("System", "Unknown BIOS");
  else if (!info->version)
    return info->description;
  else if (info->region_code == 0)
    return fmt::format("BIOS v{}", info->version);
  else
    return fmt::format("BIOS v{} {}", info->version, info->region_code);
}

bool System::SetBootMode(BootMode new_boot_mode, DiscRegion disc_region, bool* missing_bios, Error* error)
{
  // Can we actually fast boot? If starting, s_bios_image_info won't be valid.
  const bool can_fast_boot =
    ((disc_region != DiscRegion::NonPS1) &&
     (s_state.state == State::Starting || (s_state.bios_image_info && s_state.bios_image_info->SupportsFastBoot())));
  const System::BootMode actual_new_boot_mode =
    (new_boot_mode == BootMode::FastBoot || (new_boot_mode == BootMode::FullBoot && s_state.bios_image_info &&
                                             !s_state.bios_image_info->CanSlowBootDisc(disc_region))) ?
      (can_fast_boot ? BootMode::FastBoot : BootMode::FullBoot) :
      new_boot_mode;
  if (actual_new_boot_mode == s_state.boot_mode)
    return true;

  // Need to reload the BIOS to wipe out the patching.
  if (new_boot_mode != BootMode::ReplayGPUDump && !LoadBIOS(missing_bios, error))
    return false;

  // Handle the case of BIOSes not being able to full boot.
  s_state.boot_mode = (actual_new_boot_mode == BootMode::FullBoot && s_state.bios_image_info &&
                       !s_state.bios_image_info->CanSlowBootDisc(disc_region)) ?
                        BootMode::FastBoot :
                        actual_new_boot_mode;
  if (s_state.boot_mode == BootMode::FastBoot)
  {
    if (s_state.bios_image_info && s_state.bios_image_info->SupportsFastBoot())
    {
      // Patch BIOS, this sucks.
      INFO_LOG("Patching BIOS for fast boot.");
      if (!BIOS::PatchBIOSFastBoot(g_bus.bios, Bus::BIOS_SIZE, s_state.bios_image_info->fastboot_patch))
        s_state.boot_mode = BootMode::FullBoot;
    }
    else
    {
      ERROR_LOG("Cannot fast boot, BIOS is incompatible.");
      s_state.boot_mode = BootMode::FullBoot;
    }
  }

  // If we're not starting a game and we're using auto console region, change the region to match.
  if (new_boot_mode == BootMode::FullBoot && disc_region == DiscRegion::NonPS1 && s_state.bios_image_info &&
      s_state.auto_region != s_state.bios_image_info->region)
  {
    WARNING_LOG("Changing auto console region from {} to {} to match BIOS for full boot without game",
                Settings::GetConsoleRegionName(s_state.auto_region),
                Settings::GetConsoleRegionName(s_state.bios_image_info->region));

    s_state.auto_region = s_state.bios_image_info->region;

    // Don't override a user's region setting.
    if (g_settings.region == ConsoleRegion::Auto)
      s_state.region = s_state.auto_region;
  }

  return true;
}

size_t System::GetMaxSaveStateSize(bool memory_state, bool is_rollback)
{
  // Loaded states can change the RAM/VRAM size and insert memory cards, so use the active hardware while running.
  const bool valid = IsValid();
  const u32 ram_size = valid ? g_bus.ram_size : Settings::GetCPURAMSizeBytes(g_settings.cpu_ram_size);
  u32 num_memory_cards = 0;
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    num_memory_cards += BoolToUInt32(valid ? (Pad::GetMemoryCard(i) != nullptr) :
                                             (g_settings.memory_card_types[i] != MemoryCardType::None));
  }

  // 128KB covers registers (~18KB), FIFOs, CD sector buffers and XA audio. Achievement progress depends on the set.
  // A CPU->VRAM transfer or polyline can be in progress at any time, each is limited to 1MB.
  size_t size = (128 * 1024) + (g_settings.achievements_enabled ? (512 * 1024) : 0) + ram_size + SPU::RAM_SIZE +
                (num_memory_cards * MemoryCard::STATE_SIZE) + VRAM_1MB_SIZE + PIO::GetMaxStateSize();

  if (memory_state)
  {
    // VRAM and texture cache are stored by the GPU backend.
    if (CPU::PGXP::ShouldSavePGXPState(is_rollback))
    {
      size +=
        CPU::PGXP::GetStateSize(Settings::GetCPURAMSizeForBytes(ram_size).value_or(Settings::DEFAULT_CPU_RAM_SIZE));
    }
  }
  else
  {
    // Texture cache state is owned by the video thread, so reserve a fixed amount. It won't be saved if it's larger.
    const bool vram_2mb = valid ? GPU::Is2MBVRAMEnabled() : (g_settings.gpu_vram_size != GPUVRAMSize::Default);
    size += (vram_2mb ? VRAM_2MB_SIZE : VRAM_1MB_SIZE) +
            (g_settings.gpu_texture_cache ? GPUTextureCache::MAX_SAVE_STATE_DATA_SIZE : 0);
  }

  return size;
}

std::string System::GetBootPathFromSaveState(const char* path)
{
  SaveStateBuffer buffer;
  auto fp = FileSystem::OpenManagedCFile(path, "rb", nullptr);
  if (fp)
    LoadStateBufferFromFile(&buffer, fp.get(), nullptr, false, true, false, false);

  return std::move(buffer.media_path.empty() ? buffer.exe_override : buffer.media_path);
}

std::optional<bool> System::LoadState(const char* path, Error* error, bool save_undo_state, bool force_update_display)
{
  if (!IsValid() || IsReplayingGPUDump())
  {
    Error::SetStringView(error, TRANSLATE_SV("System", "System is not in correct state."));
    return false;
  }

  if (Achievements::IsHardcoreModeActive())
  {
    Achievements::ConfirmHardcoreModeDisableAsync(
      TRANSLATE("Achievements", "Loading state"),
      [path = std::string(path), save_undo_state, force_update_display](bool approved) {
        if (approved)
          LoadState(path.c_str(), nullptr, save_undo_state, force_update_display);
      });
    return std::nullopt;
  }

  FlushSaveStates();

  Timer load_timer;

  auto fp = FileSystem::OpenManagedCFile(path, "rb", error);
  if (!fp)
  {
    Error::AddPrefixFmt(error, "Failed to open '{}': ", Path::GetFileName(path));
    return false;
  }

  INFO_LOG("Loading state from '{}'...", path);

  if (save_undo_state)
    SaveUndoLoadState();

  SaveStateBuffer buffer;
  if (!LoadStateBufferFromFile(&buffer, fp.get(), error, false, true, false, true) ||
      !LoadStateFromBuffer(buffer, error, force_update_display || IsPaused()))
  {
    if (save_undo_state)
      UndoLoadState();

    return false;
  }

  VERBOSE_LOG("Loading state took {:.2f} msec", load_timer.GetTimeMilliseconds());
  return true;
}

bool System::LoadStateFromBuffer(const SaveStateBuffer& buffer, Error* error, bool update_display)
{
  Assert(IsValid());

  u32 media_subimage_index = (buffer.version >= 51) ? buffer.media_subimage_index : 0;
  if (!buffer.media_path.empty())
  {
    if (CDROM::HasMedia() && CDROM::GetMediaPath() == buffer.media_path &&
        CDROM::GetCurrentSubImage() == media_subimage_index)
    {
      INFO_LOG("Re-using same media '{}'", CDROM::GetMediaPath());
    }
    else
    {
      // needs new image, or a different subimage
      Error local_error;
      if (!ChangeMedia(buffer.media_path, media_subimage_index, error ? error : &local_error))
      {
        if (CDROM::HasMedia())
        {
          Host::AddIconOSDMessage(
            OSDMessageType::Error, "UsingExistingCDImage", ICON_EMOJI_WARNING,
            TRANSLATE_STR("System", "Failed to open CD image from save state."),
            fmt::format(
              TRANSLATE_FS("System", "Path: {0}\nError: {1}\nUsing current CD image, this may result in instability."),
              buffer.media_path, error ? error->GetDescription() : local_error.GetDescription()));
        }
        else
        {
          Error::AddPrefixFmt(error, TRANSLATE_FS("System", "Failed to open CD image '{}' used by save state:\n"),
                              Path::GetFileName(buffer.media_path));
          return false;
        }
      }
    }
  }

  // Restore the exe override, so that resetting sideloads the same executable.
  // Older states don't record it, so they keep whichever override is active.
  const bool exe_override_changed = (buffer.version >= 94 && s_state.exe_override != buffer.exe_override);
  if (exe_override_changed)
  {
    s_state.exe_override = buffer.exe_override;
    if (!s_state.exe_override.empty())
      s_state.boot_mode = IsPsfPath(s_state.exe_override) ? BootMode::BootPSF : BootMode::BootEXE;
    else if (s_state.boot_mode == BootMode::BootEXE || s_state.boot_mode == BootMode::BootPSF)
      s_state.boot_mode = BootMode::FullBoot;
  }

  // State has no disc, so the running game is the executable, if any.
  if (buffer.media_path.empty() && (CDROM::RemoveMedia(false) || s_state.running_game_path != s_state.exe_override))
  {
    UpdateRunningGame(s_state.exe_override, nullptr, false);
  }
  else if (exe_override_changed)
  {
    Host::OnSystemGameChanged(s_state.running_game_path, s_state.running_game_serial, s_state.running_game_title,
                              s_state.running_game_hash, s_state.exe_override);
  }

  ClearMemorySaveStates(false, false);

  // Updating game/loading settings can turn on hardcore mode. Catch this.
  Achievements::DisableHardcoreMode(true, true);

  const u32 old_ram_size = g_bus.ram_size;
  const u32 old_vram_height = GPU::GetVRAMHeight();
  StateWrapper sw(buffer.state_data.cspan(0, buffer.state_size), StateWrapper::Mode::Read, buffer.version);
  if (!DoState(sw, update_display))
  {
    Error::SetStringView(error, "Save state stream is corrupted.");
    return false;
  }

  // Undo and memory state buffers are sized for the previous RAM/VRAM size, so they can't be reused.
  if (g_bus.ram_size != old_ram_size || GPU::GetVRAMHeight() != old_vram_height) [[unlikely]]
  {
    // Undo state is released by the caller when it's the one being loaded.
    if (s_state.undo_load_state.has_value() && &buffer != &s_state.undo_load_state.value())
    {
      s_state.undo_load_state.reset();
      Host::OnSystemUndoStateAvailabilityChanged(false, 0);
    }

    ClearMemorySaveStates(true, false);

    // Enable or disable patches that need expanded RAM/VRAM, and their setting overrides.
    const bool had_setting_overrides = Cheats::HasAnySettingOverrides();
    Cheats::ReloadCheats(false, true, false, false, true, false);
    if (had_setting_overrides || Cheats::HasAnySettingOverrides())
      ApplySettings(false);
  }
  else if ((!s_state.rewind_save_states.empty() &&
            s_state.rewind_save_states.front().state_data.size() < GetMaxSaveStateSize(true, false)) ||
           (!s_state.runahead_save_states.empty() &&
            s_state.runahead_save_states.front().state_data.size() < GetMaxSaveStateSize(true, true))) [[unlikely]]
  {
    // States can insert memory cards.
    ClearMemorySaveStates(true, false);
  }

  Cheats::ApplyAllOnDisableCodes();

  InterruptExecution();

  PerformanceCounters::Reset();
  ResetThrottler();

  if (update_display)
    GPU::UpdateDisplay(true);

  return true;
}

bool System::LoadStateBufferFromFile(SaveStateBuffer* buffer, std::FILE* fp, Error* error, bool read_title,
                                     bool read_media_path, bool read_screenshot, bool read_data)
{
  const s64 file_size = FileSystem::FSize64(fp, error);
  if (file_size < 0)
    return false;

  DebugAssert(FileSystem::FTell64(fp) == 0);

  SAVE_STATE_HEADER header;
  if (std::fread(&header, sizeof(header), 1, fp) != 1 || header.magic != SAVE_STATE_MAGIC) [[unlikely]]
  {
    Error::SetErrno(error, "fread() for header failed: ", errno);
    return false;
  }

  if (header.version < SAVE_STATE_MINIMUM_VERSION)
  {
    Error::SetStringFmt(
      error, TRANSLATE_FS("System", "Save state is incompatible: minimum version is {0} but state is version {1}."),
      SAVE_STATE_MINIMUM_VERSION, header.version);
    return false;
  }

  if (header.version > SAVE_STATE_VERSION)
  {
    Error::SetStringFmt(
      error, TRANSLATE_FS("System", "Save state is incompatible: maximum version is {0} but state is version {1}."),
      SAVE_STATE_VERSION, header.version);
    return false;
  }

  // Older headers are shorter, so these fields hold the start of whatever followed the header.
  if (header.version < 94)
  {
    header.exe_override_length = 0;
    header.offset_to_exe_override = 0;
  }

  // Validate offsets.
  if ((static_cast<s64>(header.offset_to_media_path) + header.media_path_length) > file_size ||
      (static_cast<s64>(header.offset_to_exe_override) + header.exe_override_length) > file_size ||
      (static_cast<s64>(header.offset_to_screenshot) + header.screenshot_compressed_size) > file_size ||
      header.screenshot_width >= 32768 || header.screenshot_height >= 32768 ||
      (static_cast<s64>(header.offset_to_data) + header.data_compressed_size) > file_size ||
      header.data_uncompressed_size > SAVE_STATE_HEADER::MAX_SAVE_STATE_SIZE) [[unlikely]]
  {
    Error::SetStringView(error, "Save state header is corrupted.");
    return false;
  }

  buffer->version = header.version;

  if (read_title)
  {
    buffer->title.assign(header.title, StringUtil::Strnlen(header.title, std::size(header.title)));
    buffer->serial.assign(header.serial, StringUtil::Strnlen(header.serial, std::size(header.serial)));
  }

  // Read media path and exe override.
  if (read_media_path)
  {
    const auto read_string = [fp, error](std::string* str, u32 offset, u32 length, const char* name) {
      str->resize(length);
      if (length == 0)
        return true;

      if (!FileSystem::FSeek64(fp, offset, SEEK_SET, error)) [[unlikely]]
        return false;

      if (std::fread(str->data(), length, 1, fp) != 1) [[unlikely]]
      {
        const int err = errno;
        Error::SetErrno(error, TinyString::from_format("fread() for {} failed: ", name), err);
        return false;
      }

      return true;
    };

    buffer->media_subimage_index = header.media_subimage_index;
    if (!read_string(&buffer->media_path, header.offset_to_media_path, header.media_path_length, "media path") ||
        !read_string(&buffer->exe_override, header.offset_to_exe_override, header.exe_override_length, "exe override"))
    {
      return false;
    }
  }

  // Read screenshot if requested.
  if (read_screenshot)
  {
    buffer->screenshot.Resize(header.screenshot_width, header.screenshot_height, ImageFormat::RGBA8, true);
    const size_t compressed_size =
      (header.version >= 69) ? header.screenshot_compressed_size : buffer->screenshot.GetStorageSize();
    const SAVE_STATE_HEADER::CompressionType compression_type =
      (header.version >= 69) ? static_cast<SAVE_STATE_HEADER::CompressionType>(header.screenshot_compression_type) :
                               SAVE_STATE_HEADER::CompressionType::None;
    if (!ReadAndDecompressStateData(fp, buffer->screenshot.GetPixelsSpan(), header.offset_to_screenshot,
                                    compressed_size, compression_type, error)) [[unlikely]]
    {
      Error::AddPrefix(error, "Failed to read screenshot: ");
      return false;
    }
  }

  // Decompress state data.
  if (read_data)
  {
    buffer->state_data.resize(header.data_uncompressed_size);
    buffer->state_size = header.data_uncompressed_size;
    if (!ReadAndDecompressStateData(fp, buffer->state_data.span(), header.offset_to_data, header.data_compressed_size,
                                    static_cast<SAVE_STATE_HEADER::CompressionType>(header.data_compression_type),
                                    error)) [[unlikely]]
    {
      Error::AddPrefix(error, "Failed to read state data: ");
      return false;
    }
  }

  return true;
}

bool System::ReadAndDecompressStateData(std::FILE* fp, std::span<u8> dst, u32 file_offset, size_t compressed_size,
                                        SAVE_STATE_HEADER::CompressionType method, Error* error)
{
  if (!FileSystem::FSeek64(fp, file_offset, SEEK_SET, error))
    return false;

  if (method == SAVE_STATE_HEADER::CompressionType::None)
  {
    // Feed through.
    if (std::fread(dst.data(), dst.size(), 1, fp) != 1) [[unlikely]]
    {
      Error::SetErrno(error, "fread() failed: ", errno);
      return false;
    }

    return true;
  }

  DynamicHeapArray<u8> compressed_data(compressed_size);
  if (std::fread(compressed_data.data(), compressed_data.size(), 1, fp) != 1)
  {
    Error::SetErrno(error, "fread() failed: ", errno);
    return false;
  }

  CompressHelpers::CompressType type;
  switch (method)
  {
    case SAVE_STATE_HEADER::CompressionType::Deflate:
      type = CompressHelpers::CompressType::Deflate;
      break;

    case SAVE_STATE_HEADER::CompressionType::Zstandard:
      type = CompressHelpers::CompressType::Zstandard;
      break;

    case SAVE_STATE_HEADER::CompressionType::XZ:
      type = CompressHelpers::CompressType::XZ;
      break;

    default:
      Error::SetStringFmt(error, "Unknown compression method {}", static_cast<u32>(method));
      return false;
  }

  const std::optional<size_t> decompressed_size =
    CompressHelpers::DecompressBuffer(dst, type, compressed_data.cspan(), dst.size(), error);
  if (!decompressed_size.has_value() || decompressed_size.value() != dst.size())
    return false;

  return true;
}

bool System::SaveState(std::string path, Error* error, bool backup_existing_save, bool ignore_memcard_busy,
                       MoveOnlyFunction<void(bool, const Error& error)> completion_callback)
{
  if (!IsValid() || IsReplayingGPUDump())
  {
    Error::SetStringView(error, TRANSLATE_SV("System", "System is not in correct state."));
    return false;
  }
  else if (!ignore_memcard_busy && IsSavingMemoryCards())
  {
    Error::SetStringView(error, TRANSLATE_SV("System", "Cannot save state while memory card is being saved."));
    return false;
  }

  Timer save_timer;

  SaveStateBuffer buffer;
  if (!SaveStateToBuffer(&buffer, error, 256))
    return false;

  VERBOSE_LOG("Preparing state save took {:.2f} msec", save_timer.GetTimeMilliseconds());

  // ensure multiple saves to the same path do not overlap
  FlushSaveStates();

  s_state.outstanding_save_state_tasks.fetch_add(1, std::memory_order_acq_rel);
  Host::QueueAsyncTask([path = std::move(path), buffer = std::move(buffer),
                        completion_callback = std::move(completion_callback), backup_existing_save,
                        compression = g_settings.save_state_compression]() mutable {
    INFO_LOG("Saving state to '{}'...", path);

    Error lerror;
    Timer lsave_timer;

    if (backup_existing_save && FileSystem::FileExists(path.c_str()))
    {
      const std::string backup_filename = Path::ReplaceExtension(path, "bak");
      if (!FileSystem::RenamePath(path.c_str(), backup_filename.c_str(), &lerror))
      {
        ERROR_LOG("Failed to rename save state backup '{}': {}", Path::GetFileName(backup_filename),
                  lerror.GetDescription());
      }
    }

    auto fp = FileSystem::CreateAtomicRenamedFile(path, &lerror);
    bool result = false;
    if (fp)
    {
      if (SaveStateBufferToFile(buffer, fp.get(), &lerror, compression))
        result = FileSystem::CommitAtomicRenamedFile(fp, &lerror);
      else
        FileSystem::DiscardAtomicRenamedFile(fp);
    }
    else
    {
      lerror.AddPrefixFmt("Cannot open '{}': ", Path::GetFileName(path));
    }

    VERBOSE_LOG("Saving state took {:.2f} msec", lsave_timer.GetTimeMilliseconds());

    s_state.outstanding_save_state_tasks.fetch_sub(1, std::memory_order_acq_rel);
    s_state.outstanding_save_state_tasks.notify_all();
    if (completion_callback)
      completion_callback(result, lerror);
  });

  return true;
}

static std::string GetSaveStateOSDKey(bool global, s32 slot)
{
  return fmt::format("{}Slot{}", global ? "GlobalSave" : "GameSave", slot);
}

static std::string GetSaveStateOSDTitle(bool global, s32 slot)
{
  std::string ret;
  if (global)
    ret = fmt::format(TRANSLATE_FS("System", "Global Save Slot {}"), slot);
  else
    ret = fmt::format(TRANSLATE_FS("System", "Save Slot {}"), slot);
  return ret;
}

void System::LoadStateFromSlot(bool global, s32 slot)
{
  if (!IsValid())
    return;

  if (!global && s_state.running_game_serial.empty())
  {
    Host::AddIconOSDMessage(OSDMessageType::Error, "SaveStatesUnavailable", ICON_EMOJI_WARNING,
                            TRANSLATE_STR("System", "Save States Unavailable"),
                            TRANSLATE_STR("System", "Save states require a disc inserted with a valid serial."));
    return;
  }

  std::string path = global ? GetGlobalSaveStatePath(slot) : GetGameSaveStatePath(System::GetGameSerial(), slot);
  if (!FileSystem::FileExists(path.c_str()))
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, GetSaveStateOSDKey(global, slot), ICON_EMOJI_WARNING,
                            GetSaveStateOSDTitle(global, slot),
                            fmt::format(TRANSLATE_FS("System", "No save state found in slot {}."), slot));
    return;
  }

  Error error;
  const std::optional<bool> result = System::LoadState(path.c_str(), &error, true, false);
  if (result.has_value())
  {
    if (result.value())
    {
      Host::AddIconOSDMessage(
        OSDMessageType::Quick, GetSaveStateOSDKey(global, slot), ICON_EMOJI_FILE_FOLDER_OPEN,
        GetSaveStateOSDTitle(global, slot),
        fmt::format(TRANSLATE_FS("System", "Loaded save state from {}."), Path::GetFileName(path)));
    }
    else
    {
      Host::AddIconOSDMessage(OSDMessageType::Error, GetSaveStateOSDKey(global, slot), ICON_EMOJI_WARNING,
                              GetSaveStateOSDTitle(global, slot),
                              fmt::format(TRANSLATE_FS("System", "Failed to load state from {0}:\n{1}"),
                                          Path::GetFileName(path), error.GetDescription()));
    }
  }
}

void System::SaveStateToSlot(bool global, s32 slot)
{
  if (!IsValid())
    return;

  if (!global && s_state.running_game_serial.empty())
  {
    Host::AddIconOSDMessage(OSDMessageType::Error, "SaveStatesUnavailable", ICON_EMOJI_WARNING,
                            TRANSLATE_STR("System", "Save States Unavailable"),
                            TRANSLATE_STR("System", "Save states require a disc inserted with a valid serial."));
    return;
  }

  std::string path = global ? GetGlobalSaveStatePath(slot) : GetGameSaveStatePath(System::GetGameSerial(), slot);

  Host::AddIconOSDMessage(OSDMessageType::Persistent, GetSaveStateOSDKey(global, slot), ICON_EMOJI_FLOPPY_DISK,
                          GetSaveStateOSDTitle(global, slot),
                          fmt::format(TRANSLATE_FS("System", "Saving state to {}..."), Path::GetFileName(path)));

  static constexpr auto display_result = [](bool global, s32 slot, std::string_view filename, bool success,
                                            const Error& error) {
    // don't display a resume state saved message in FSUI
    if (!IsValid())
      return;

    if (success)
    {
      Host::AddIconOSDMessage(OSDMessageType::Quick, GetSaveStateOSDKey(global, slot), ICON_EMOJI_FLOPPY_DISK,
                              GetSaveStateOSDTitle(global, slot),
                              fmt::format(TRANSLATE_FS("System", "State saved to {}."), filename));
    }
    else
    {
      Host::AddIconOSDMessage(
        OSDMessageType::Error, GetSaveStateOSDKey(global, slot), ICON_EMOJI_WARNING, GetSaveStateOSDTitle(global, slot),
        fmt::format(TRANSLATE_FS("System", "Failed to save state to {0}:\n{1}"), filename, error.GetDescription()));
    }
  };

  std::string filename(Path::GetFileName(path));
  auto completion_callback = [global, slot, filename](bool success, const Error& error) {
    display_result(global, slot, filename, success, error);
  };

  Error error;
  if (!SaveState(std::move(path), &error, g_settings.create_save_state_backups, false, std::move(completion_callback)))
    display_result(global, slot, filename, false, error);
}

void System::FlushSaveStates()
{
  u32 outstanding;
  while ((outstanding = s_state.outstanding_save_state_tasks.load(std::memory_order_acquire)) > 0)
    s_state.outstanding_save_state_tasks.wait(outstanding, std::memory_order_acquire);
}

bool System::SaveStateToBuffer(SaveStateBuffer* buffer, Error* error, u32 screenshot_size /* = 256 */)
{
  buffer->title = s_state.running_game_title;
  buffer->serial = s_state.running_game_serial;
  buffer->exe_override = s_state.exe_override;
  buffer->version = SAVE_STATE_VERSION;
  buffer->media_subimage_index = 0;

  if (CDROM::HasMedia())
  {
    buffer->media_path = CDROM::GetMediaPath();
    buffer->media_subimage_index = CDROM::GetMedia()->HasSubImages() ? CDROM::GetMedia()->GetCurrentSubImage() : 0;
  }

  // save screenshot
  if (screenshot_size > 0)
  {
    Error screenshot_error;
    if (GPUBackend::RenderScreenshotToBuffer(screenshot_size, screenshot_size, false, true, &buffer->screenshot,
                                             &screenshot_error))
    {
      if (g_gpu_device->UsesLowerLeftOrigin())
        buffer->screenshot.FlipY();

      // Ensure it's RGBA8.
      if (buffer->screenshot.GetFormat() != ImageFormat::RGBA8)
      {
        std::optional<Image> screenshot_rgba8 = buffer->screenshot.ConvertToRGBA8(&screenshot_error);
        if (!screenshot_rgba8.has_value())
        {
          ERROR_LOG("Failed to convert {} screenshot to RGBA8: {}",
                    Image::GetFormatName(buffer->screenshot.GetFormat()), screenshot_error.GetDescription());
          buffer->screenshot.Invalidate();
        }
        else
        {
          buffer->screenshot = std::move(screenshot_rgba8.value());
        }
      }
    }
    else
    {
      WARNING_LOG("Failed to save {}x{} screenshot for save state: {}", screenshot_size, screenshot_size,
                  screenshot_error.GetDescription());
    }
  }

  // write data
  // Buffers can be reused (undo state), and the maximum size can change with memory cards/PIO.
  if (const size_t max_size = GetMaxSaveStateSize(false, false); buffer->state_data.size() < max_size)
    buffer->state_data.resize(max_size);

  return SaveStateDataToBuffer(buffer->state_data, &buffer->state_size, error);
}

bool System::SaveStateDataToBuffer(std::span<u8> data, size_t* data_size, Error* error)
{
  if (IsShutdown()) [[unlikely]]
  {
    Error::SetStringView(error, "System is invalid.");
    return false;
  }

  // back up and restore memory affected by cheats when saving state
  const Cheats::RollbackLog cheat_rollback_log = Cheats::ApplyOnDisableCodes();
  StateWrapper sw(data, StateWrapper::Mode::Write, SAVE_STATE_VERSION);
  const bool result = DoState(sw, false);
  Cheats::ReapplyOnDisableCodes(cheat_rollback_log);

  if (!result)
  {
    Error::SetStringView(error, "DoState() failed");
    return false;
  }

  *data_size = sw.GetPosition();
  return true;
}

bool System::AreGlobalSaveStatesEnabled()
{
  return Core::GetBaseBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "EnableGlobalStates", false);
}

bool System::SaveStateBufferToFile(const SaveStateBuffer& buffer, std::FILE* fp, Error* error,
                                   SaveStateCompressionMode compression)
{
  // Header gets rewritten below.
  SAVE_STATE_HEADER header = {};
  header.magic = SAVE_STATE_MAGIC;
  header.version = SAVE_STATE_VERSION;
  StringUtil::Strlcpy(header.title, buffer.title, sizeof(header.title));
  StringUtil::Strlcpy(header.serial, buffer.serial, sizeof(header.serial));

  u32 file_position = 0;
  DebugAssert(FileSystem::FTell64(fp) == static_cast<s64>(file_position));
  if (std::fwrite(&header, sizeof(header), 1, fp) != 1)
  {
    Error::SetErrno(error, "fwrite() for header failed: ", errno);
    return false;
  }
  file_position += sizeof(header);

  if (!buffer.media_path.empty())
  {
    DebugAssert(FileSystem::FTell64(fp) == static_cast<s64>(file_position));
    header.media_path_length = static_cast<u32>(buffer.media_path.length());
    header.offset_to_media_path = file_position;
    header.media_subimage_index = buffer.media_subimage_index;
    if (std::fwrite(buffer.media_path.data(), buffer.media_path.length(), 1, fp) != 1)
    {
      Error::SetErrno(error, "fwrite() for media path failed: ", errno);
      return false;
    }
    file_position += static_cast<u32>(buffer.media_path.length());
  }

  if (!buffer.exe_override.empty())
  {
    DebugAssert(FileSystem::FTell64(fp) == static_cast<s64>(file_position));
    header.exe_override_length = static_cast<u32>(buffer.exe_override.length());
    header.offset_to_exe_override = file_position;
    if (std::fwrite(buffer.exe_override.data(), buffer.exe_override.length(), 1, fp) != 1)
    {
      Error::SetErrno(error, "fwrite() for exe override failed: ", errno);
      return false;
    }
    file_position += static_cast<u32>(buffer.exe_override.length());
  }

  if (buffer.screenshot.IsValid())
  {
    DebugAssert(FileSystem::FTell64(fp) == static_cast<s64>(file_position));
    header.screenshot_width = buffer.screenshot.GetWidth();
    header.screenshot_height = buffer.screenshot.GetHeight();
    header.offset_to_screenshot = file_position;
    header.screenshot_compressed_size =
      CompressAndWriteStateData(fp,
                                std::span<const u8>(reinterpret_cast<const u8*>(buffer.screenshot.GetPixels()),
                                                    buffer.screenshot.GetPitch() * buffer.screenshot.GetHeight()),
                                compression, &header.screenshot_compression_type, error);
    if (header.screenshot_compressed_size == 0)
      return false;
    file_position += header.screenshot_compressed_size;
  }

  DebugAssert(buffer.state_size > 0);
  header.offset_to_data = file_position;
  header.data_uncompressed_size = static_cast<u32>(buffer.state_size);
  header.data_compressed_size = CompressAndWriteStateData(fp, buffer.state_data.cspan(0, buffer.state_size),
                                                          compression, &header.data_compression_type, error);
  if (header.data_compressed_size == 0)
    return false;

  INFO_LOG("Save state compression: screenshot {} => {} bytes, data {} => {} bytes",
           buffer.screenshot.GetPitch() * buffer.screenshot.GetHeight(), header.screenshot_compressed_size,
           buffer.state_size, header.data_compressed_size);

  if (!FileSystem::FSeek64(fp, 0, SEEK_SET, error))
    return false;

  // re-write header
  if (std::fwrite(&header, sizeof(header), 1, fp) != 1 || std::fflush(fp) != 0)
  {
    Error::SetErrno(error, "fwrite()/fflush() to rewrite header failed: ", errno);
    return false;
  }

  return true;
}

u32 System::CompressAndWriteStateData(std::FILE* fp, std::span<const u8> src, SaveStateCompressionMode method,
                                      u32* header_type, Error* error)
{
  if (method == SaveStateCompressionMode::Uncompressed)
  {
    if (std::fwrite(src.data(), src.size(), 1, fp) != 1) [[unlikely]]
    {
      Error::SetStringFmt(error, "fwrite() failed: {}", errno);
      return 0;
    }

    *header_type = static_cast<u32>(SAVE_STATE_HEADER::CompressionType::None);
    return static_cast<u32>(src.size());
  }

  CompressHelpers::CompressType ctype;
  int clevel;
  if (method >= SaveStateCompressionMode::DeflateLow && method <= SaveStateCompressionMode::DeflateHigh)
  {
    ctype = CompressHelpers::CompressType::Deflate;
    *header_type = static_cast<u32>(SAVE_STATE_HEADER::CompressionType::Deflate);
    clevel =
      ((method == SaveStateCompressionMode::DeflateLow) ? 1 :
                                                          ((method == SaveStateCompressionMode::DeflateHigh) ? 9 : -1));
  }
  else if (method >= SaveStateCompressionMode::ZstLow && method <= SaveStateCompressionMode::ZstHigh)
  {
    ctype = CompressHelpers::CompressType::Zstandard;
    *header_type = static_cast<u32>(SAVE_STATE_HEADER::CompressionType::Zstandard);
    clevel =
      ((method == SaveStateCompressionMode::ZstLow) ? 1 : ((method == SaveStateCompressionMode::ZstHigh) ? 18 : 0));
  }
  else if (method >= SaveStateCompressionMode::XZLow && method <= SaveStateCompressionMode::XZHigh)
  {
    ctype = CompressHelpers::CompressType::XZ;
    *header_type = static_cast<u32>(SAVE_STATE_HEADER::CompressionType::XZ);
    clevel = ((method == SaveStateCompressionMode::XZLow) ? 1 : ((method == SaveStateCompressionMode::XZHigh) ? 9 : 5));
  }
  else
  {
    Error::SetStringFmt(error, "Unknown compression type {}", static_cast<u32>(method));
    return 0;
  }

  const CompressHelpers::OptionalByteBuffer compressed_data =
    CompressHelpers::CompressToBuffer(ctype, src, clevel, error);
  if (!compressed_data.has_value())
    return 0;

  if (std::fwrite(compressed_data->data(), compressed_data->size(), 1, fp) != 1) [[unlikely]]
  {
    Error::SetStringFmt(error, "fwrite() failed: {}", errno);
    return 0;
  }

  return static_cast<u32>(compressed_data->size());
}

float System::GetTargetSpeed()
{
  return s_state.target_speed;
}

float System::GetAudioNominalRate()
{
  return s_state.throttler_enabled ? s_state.target_speed : 1.0f;
}

void System::AccumulatePreFrameSleepTime(Timer::Value current_time)
{
  DebugAssert(s_state.pre_frame_sleep);

  s_state.max_active_frame_time = std::max(s_state.max_active_frame_time, s_state.last_active_frame_time);

  // in case one frame runs over, adjust to compensate
  const Timer::Value max_sleep_time_for_this_frame =
    s_state.frame_period - std::min(s_state.last_active_frame_time, s_state.frame_period);
  if (max_sleep_time_for_this_frame < s_state.pre_frame_sleep_time)
  {
    s_state.pre_frame_sleep_time =
      Common::AlignDown(max_sleep_time_for_this_frame, static_cast<unsigned int>(Timer::ConvertMillisecondsToValue(1)));
    DEV_LOG("Adjust pre-frame time to {} ms due to overrun of {} ms",
            Timer::ConvertValueToMilliseconds(s_state.pre_frame_sleep_time),
            Timer::ConvertValueToMilliseconds(s_state.last_active_frame_time));
  }

  if (Timer::ConvertValueToSeconds(current_time - s_state.last_pre_frame_sleep_update_time) >=
      PRE_FRAME_SLEEP_UPDATE_INTERVAL)
  {
    s_state.last_pre_frame_sleep_update_time = current_time;

    const Timer::Value expected_frame_time =
      s_state.max_active_frame_time + Timer::ConvertMillisecondsToValue(g_settings.display_pre_frame_sleep_buffer);
    s_state.pre_frame_sleep_time =
      Common::AlignDown(s_state.frame_period - std::min(expected_frame_time, s_state.frame_period),
                        static_cast<unsigned int>(Timer::ConvertMillisecondsToValue(1)));
    DEV_LOG("Set pre-frame time to {} ms (expected frame time of {} ms)",
            Timer::ConvertValueToMilliseconds(s_state.pre_frame_sleep_time),
            Timer::ConvertValueToMilliseconds(expected_frame_time));

    s_state.max_active_frame_time = 0;
  }
}

void System::GetLatencyStats(PerformanceStatList& stats)
{
  CoreAudioStream& audio_stream = SPU::GetOutputStream();
  const u32 audio_latency =
    CoreAudioStream::GetMSForBufferSize(audio_stream.GetSampleRate(), audio_stream.GetBufferedFramesRelaxed());
  const u32 queued_frame_count = GPUBackend::GetQueuedFrameCount();

  const double active_frame_time = std::ceil(Timer::ConvertValueToMilliseconds(s_state.last_active_frame_time));
  const double pre_frame_time = std::ceil(Timer::ConvertValueToMilliseconds(s_state.pre_frame_sleep_time));
  const double input_latency = std::ceil(
    Timer::ConvertValueToMilliseconds((s_state.frame_period - s_state.pre_frame_sleep_time) *
                                      (std::max(queued_frame_count, 1u))) -
    Timer::ConvertValueToMilliseconds(static_cast<Timer::Value>(s_state.runahead_frames) * s_state.frame_period));

  stats.emplace_back("Audio", TinyString::from_format("{} ms", audio_latency));
  stats.emplace_back("Input", TinyString::from_format("{:.0f} ms", input_latency));
  stats.emplace_back("Active", s_state.pre_frame_sleep ?
                                 TinyString::from_format("{:.0f} ({:.0f}) ms", active_frame_time, pre_frame_time) :
                                 TinyString::from_format("{:.0f} ms", active_frame_time));
  stats.emplace_back("Queued", TinyString::from_format("{}", queued_frame_count));
}

void System::UpdateSpeedLimiterState()
{
  DebugAssert(IsValid());

  const float prev_speed = s_state.target_speed;
  s_state.target_speed =
    (IsFastForwardingBoot() || s_state.memory_card_fast_forward_frames > 0 || s_state.loading_fast_forward) ?
      0.0f :
      (s_state.turbo_enabled ?
         g_settings.turbo_speed :
         (s_state.fast_forward_enabled ? g_settings.fast_forward_speed : g_settings.emulation_speed));
  s_state.throttler_enabled = (s_state.target_speed != 0.0f);
  s_state.optimal_frame_pacing = (s_state.throttler_enabled && g_settings.display_optimal_frame_pacing);
  // Duplicate frames still have to be presented with subframes, otherwise the last subframe is held.
  s_state.skip_presenting_duplicate_frames = s_state.throttler_enabled &&
                                             g_settings.display_skip_presenting_duplicate_frames &&
                                             VideoPresenter::GetRequestedSubframeCount() == 0;
  s_state.pre_frame_sleep = s_state.optimal_frame_pacing && g_settings.display_pre_frame_sleep;
  s_state.can_sync_to_host = false;
  s_state.syncing_to_host = false;
  s_state.vsync_presents_per_frame = 1;

  if (g_settings.sync_to_host_refresh_rate)
  {
    if (const float host_refresh_rate = VideoThread::GetRenderWindowInfo().surface_refresh_rate;
        host_refresh_rate > 0.0f)
    {
      // The host refresh rate can be a multiple of ours, in which case each frame is displayed for several refreshes.
      // Fixed subframes need exactly that many refreshes per frame, automatic is limited to the maximum subframe count.
      const s32 subframe_count = VideoPresenter::GetRequestedSubframeCount();
      const float host_ratio = host_refresh_rate / s_state.video_frame_rate;
      s32 presents_per_frame = std::max(static_cast<s32>(std::round(host_ratio)), 1);
      if (subframe_count > 0)
        presents_per_frame = subframe_count + 1;
      else if (subframe_count < 0)
        presents_per_frame = std::min(presents_per_frame, PostProcessing::Config::MAX_SUBFRAME_COUNT + 1);
      const float ratio = host_ratio / static_cast<float>(presents_per_frame);
      s_state.can_sync_to_host = (ratio >= 0.95f && ratio <= 1.05f);
      INFO_LOG("Refresh rate: Host={}hz Guest={}hz Refreshes={} Ratio={} - {}", host_refresh_rate,
               s_state.video_frame_rate, presents_per_frame, ratio,
               s_state.can_sync_to_host ? "can sync" : "can't sync");

      s_state.syncing_to_host =
        (s_state.can_sync_to_host && g_settings.sync_to_host_refresh_rate && s_state.target_speed == 1.0f);
      if (s_state.syncing_to_host)
      {
        s_state.target_speed = ratio;
        s_state.vsync_presents_per_frame = static_cast<u32>(presents_per_frame);
      }
    }
  }

  // Throttler is only locked to vblank when the frame rate matches the host refresh rate.
  s_state.vsync_phase_lock = (s_state.syncing_to_host && s_state.optimal_frame_pacing && g_settings.display_vsync);
  s_state.vsync_missed_vblank_count = VideoPresenter::GetMissedVBlankCount();
  s_state.vsync_miss_score = 0;
  s_state.vsync_present_margin = Timer::ConvertMillisecondsToValue(VSYNC_PRESENT_MARGIN_MS);

  VERBOSE_LOG("Target speed: {}%", s_state.target_speed * 100.0f);
  VERBOSE_LOG("Preset timing: {}", s_state.optimal_frame_pacing ? "consistent" : "immediate");

  // Update audio output. Loading fast forward doesn't write audio, so what's buffered plays out and fades.
  // Runahead restores the mute after replaying.
  CoreAudioStream& stream = SPU::GetOutputStream();
  const bool was_muted = SPU::IsAudioOutputMuted();
  if (s_state.runahead_replay_frames == 0)
    SPU::SetAudioOutputMuted(s_state.loading_fast_forward);
  stream.SetOutputVolume(GetAudioOutputVolume());
  stream.SetNominalRate(GetAudioNominalRate());

  // Only empty stretch buffers when we're decreasing speed. Nothing is written while muted, so there's no input from
  // the other speed to drop, and resetting would lose the tempo state.
  if (s_state.target_speed != prev_speed && (prev_speed > s_state.target_speed || prev_speed == 0.0f) && !was_muted &&
      !s_state.loading_fast_forward)
  {
    stream.EmptyStretchBuffers();
  }

  UpdateThrottlePeriod();
  ResetThrottler();
  UpdateDisplayVSync();

#ifdef __APPLE__
  // To get any resemblence of consistent frame times on MacOS, we need to tell the scheduler how often we need to run.
  // Assume a maximum of 7ms for running a frame. It'll be much lower than that, Apple Silicon is fast.
  constexpr u64 TYPICAL_FRAME_TIME_NS = 7000000;
  constexpr u64 MIN_FRAME_TIME_NS = 1000000;
  static u64 last_scheduler_period = 0;
  const u64 new_scheduler_period = s_state.optimal_frame_pacing ? s_state.frame_period : 0;
  if (new_scheduler_period != last_scheduler_period)
  {
    const u64 typical_time =
      std::min(std::max<u64>((new_scheduler_period / 1000000) * 1000000, MIN_FRAME_TIME_NS), TYPICAL_FRAME_TIME_NS);
    const Threading::ThreadHandle& core_thread = Host::GetCoreThreadHandle();
    if (core_thread)
    {
      core_thread.SetTimeConstraints(s_state.optimal_frame_pacing, new_scheduler_period, typical_time,
                                     new_scheduler_period);
    }
    const Threading::ThreadHandle& video_thread = VideoThread::GetThreadHandle();
    if (video_thread)
    {
      video_thread.SetTimeConstraints(s_state.optimal_frame_pacing, new_scheduler_period, typical_time,
                                      new_scheduler_period);
    }

    last_scheduler_period = new_scheduler_period;
  }
#endif
}

void System::UpdateDisplayVSync()
{
  // Avoid flipping vsync on and off by manually throttling when vsync is on.
  const GPUVSyncMode vsync_mode = GetEffectiveVSyncMode();
  const PresentSkipMode present_skip_mode = GetEffectivePresentSkipMode();

  static constexpr std::array<const char*, 3> present_throttle_names = {"Disabled", "WhenVSyncBlocks", "Always"};

  VERBOSE_LOG("VSync: {}", GPUDevice::VSyncModeToString(vsync_mode));
  VERBOSE_LOG("Present Skip: {}", present_throttle_names[static_cast<size_t>(present_skip_mode)]);

  VideoThread::SetVSync(vsync_mode, present_skip_mode);
}

GPUVSyncMode System::GetEffectiveVSyncMode()
{
  // Vsync off => always disabled.
  if (!g_settings.display_vsync)
    return GPUVSyncMode::Disabled;

  if (g_settings.display_mailbox_presentation == SettingOverrideMode::Enabled ||
      (g_settings.display_mailbox_presentation == SettingOverrideMode::Automatic && s_state.vsync_mailbox_fallback))
  {
    return GPUVSyncMode::Mailbox;
  }

  // If there's no VM, or we're using vsync for timing, then we always use double-buffered (blocking).
  // Try to keep the same present mode whether we're running or not, since it'll avoid flicker.
  const bool valid_vm = (s_state.state != State::Shutdown && s_state.state != State::Stopping);
  if (g_settings.display_mailbox_presentation == SettingOverrideMode::Disabled || s_state.can_sync_to_host ||
      (!valid_vm && g_settings.sync_to_host_refresh_rate))
  {
    // Turn vsync off while fast forwarding instead of skipping presents, if the device can switch it cheaply.
    if (s_state.state == State::Running && IsRunningAtNonStandardSpeed() &&
        (s_state.target_speed == 0.0f || s_state.target_speed > 1.0f) && VideoThread::HasPerPresentVSync())
    {
      return GPUVSyncMode::Disabled;
    }

    return GPUVSyncMode::FIFO;
  }

  // For PAL games, we always want to triple buffer, because otherwise we'll be tearing.
  // Or for when we aren't using sync-to-host-refresh, to avoid dropping frames.
  // Allow present skipping when running outside of normal speed, if mailbox isn't supported.
  return GPUVSyncMode::Mailbox;
}

PresentSkipMode System::GetEffectivePresentSkipMode()
{
  // Always present throttle in BPM.
  const bool valid_vm = (s_state.state != State::Shutdown && s_state.state != State::Stopping);
  if (!valid_vm)
    return PresentSkipMode::Disabled;

  // Never present throttle when running at 100% speed.
  if (!IsRunningAtNonStandardSpeed())
    return PresentSkipMode::Disabled;

  // Always present throttle when running uncapped.
  if (!s_state.throttler_enabled)
    return PresentSkipMode::Always;

  // Must present skip if the refresh rate is below the system frame rate.
  const float host_refresh_rate = VideoThread::GetRenderWindowInfo().surface_refresh_rate;
  if (host_refresh_rate < s_state.video_frame_rate)
    return PresentSkipMode::Always;

  // Present throttle when running above 3x the system refresh rate, for systems with slow WSI.
  // This gives a good mix of better frame pacing when fast-forwarding, but works around WSI throttling
  // when running at faster speeds.
  const float target_present_rate = std::max(s_state.video_frame_rate * s_state.target_speed, 1.0f);
  const float ratio = target_present_rate / host_refresh_rate;
  return (ratio > 3.0f) ? PresentSkipMode::Always : PresentSkipMode::WhenVSyncBlocks;
}

void System::InhibitScreensaver(bool inhibit)
{
  Error error;
  if (!Host::SetScreensaverInhibit(inhibit, &error))
  {
    ERROR_LOG("Set screensaver {} failed: {}", inhibit ? "inhibit" : "allow", error.GetDescription());
    if (IsValid())
    {
      Host::AddIconOSDMessage(OSDMessageType::Error, "ScreensaverInhibit", ICON_EMOJI_WARNING,
                              inhibit ? TRANSLATE_STR("System", "Failed to inhibit screensaver") :
                                        TRANSLATE_STR("System", "Failed to allow screensaver"),
                              error.TakeDescription());
    }
  }
}

bool System::IsFastForwardEnabled()
{
  return s_state.fast_forward_enabled;
}

void System::SetFastForwardEnabled(bool enabled)
{
  if (!IsValid())
    return;

  s_state.fast_forward_enabled = enabled;
  UpdateSpeedLimiterState();
}

bool System::IsTurboEnabled()
{
  return s_state.turbo_enabled;
}

void System::SetTurboEnabled(bool enabled)
{
  if (!IsValid())
    return;

  s_state.turbo_enabled = enabled;
  UpdateSpeedLimiterState();
}

void System::FrameStep()
{
  if (!IsValid())
    return;

  if (Achievements::IsHardcoreModeActive())
  {
    Achievements::ConfirmHardcoreModeDisableAsync("Frame stepping", [](bool approved) {
      if (approved)
        FrameStep();
    });
    return;
  }

  s_state.frame_step_request = true;
  PauseSystem(false);
}

Controller* System::GetController(u32 slot)
{
  return Pad::GetController(slot);
}

void System::UpdateControllers()
{
  auto lock = Core::GetSettingsLock();

  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    Pad::SetController(i, nullptr);

    const ControllerType type = g_settings.controller_types[i];
    if (type != ControllerType::None)
    {
      std::unique_ptr<Controller> controller = Controller::Create(type, i);
      if (controller)
      {
        controller->LoadSettings(*Core::GetSettingsInterface(), Controller::GetSettingsSection(i).c_str(), true);
        Pad::SetController(i, std::move(controller));
      }
    }
  }
}

void System::UpdateControllerSettings()
{
  auto lock = Core::GetSettingsLock();

  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    Controller* controller = Pad::GetController(i);
    if (controller)
      controller->LoadSettings(*Core::GetSettingsInterface(), Controller::GetSettingsSection(i).c_str(), false);
  }
}

void System::ResetControllers()
{
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    Controller* controller = Pad::GetController(i);
    if (controller)
      controller->Reset();
  }
}

void System::UpdateMemoryCards()
{
  // Disable memory cards when running PSFs/GPU dumps.
  if ((!s_state.running_game_path.empty() && IsPsfPath(s_state.running_game_path.c_str())) || IsReplayingGPUDump())
    return;

  // Make sure all files are up to date, after swapping ports a card may be opened before the one holding it is closed.
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    if (MemoryCard* card = Pad::GetMemoryCard(i))
      card->Flush();
  }

  SmallString changed_cards;
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    const MemoryCardType type = g_settings.memory_card_types[i];
    if (type == MemoryCardType::None)
    {
      Pad::SetMemoryCard(i, {});
      continue;
    }

    std::string path = GetMemoryCardPathForSlot(i, type);

    const MemoryCard* current_card = Pad::GetMemoryCard(i);
    const bool path_changed = (!current_card || current_card->GetPath() != path);
    INFO_LOG("Memory Card {}: {}{}", i + 1, path, path_changed ? "" : " [UNCHANGED]");
    if (!path_changed)
      continue;

    if (current_card)
    {
      changed_cards.append("\n \u2022 ");
      changed_cards.append_format(TRANSLATE_FS("System", "Slot {}: {}"), i + 1, Path::GetFileName(path));
    }

    std::unique_ptr<MemoryCard> card;
    if (!path.empty())
      card = MemoryCard::Open(i, std::move(path));
    else
      card = MemoryCard::Create(i);

    Pad::SetMemoryCard(i, std::move(card));
  }

  // Memory states contain the data from the old cards, and are sized for the number of cards.
  ClearMemorySaveStates(true, true);

  if (!changed_cards.empty())
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, "MemoryCardChange", ICON_PF_MEMORY_CARD,
                            TRANSLATE_STR("System", "Memory cards changed."),
                            std::string(changed_cards.view().substr(1)));
  }
}

bool System::HasMemoryCard(u32 slot)
{
  return (Pad::GetMemoryCard(slot) != nullptr);
}

bool System::IsSavingMemoryCards()
{
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    MemoryCard* card = Pad::GetMemoryCard(i);
    if (card && card->IsOrWasRecentlyWriting())
      return true;
  }

  return false;
}

void System::OnMemoryCardAccessed()
{
  if (!g_settings.memory_card_fast_forward_access)
    return;

  if (std::exchange(s_state.memory_card_fast_forward_frames, MEMORY_CARD_FAST_FORWARD_FRAMES) == 0)
    UpdateSpeedLimiterState();
}

void System::OnCDROMDataSectorRead()
{
  s_state.frames_since_cd_data_read = 0;
}

void System::SwapMemoryCards()
{
  if (!IsValid())
    return;

  // need to invalidate runahead states, because it stores memory card data
  ClearMemorySaveStates(false, false);

  std::unique_ptr<MemoryCard> first = Pad::RemoveMemoryCard(0);
  std::unique_ptr<MemoryCard> second = Pad::RemoveMemoryCard(1);
  Pad::SetMemoryCard(0, std::move(second));
  Pad::SetMemoryCard(1, std::move(first));

  if (HasMemoryCard(0) && HasMemoryCard(1))
  {
    Host::AddKeyedOSDMessage(OSDMessageType::Quick, "SwapMemoryCards",
                             TRANSLATE_STR("OSDMessage", "Swapped memory card ports. Both ports have a memory card."));
  }
  else if (HasMemoryCard(1))
  {
    Host::AddKeyedOSDMessage(
      OSDMessageType::Info, "SwapMemoryCards",
      TRANSLATE_STR("OSDMessage", "Swapped memory card ports. Port 2 has a memory card, Port 1 is empty."));
  }
  else if (HasMemoryCard(0))
  {
    Host::AddKeyedOSDMessage(
      OSDMessageType::Info, "SwapMemoryCards",
      TRANSLATE_STR("OSDMessage", "Swapped memory card ports. Port 1 has a memory card, Port 2 is empty."));
  }
  else
  {
    Host::AddKeyedOSDMessage(OSDMessageType::Info, "SwapMemoryCards",
                             TRANSLATE_STR("OSDMessage", "Swapped memory card ports. Neither port has a memory card."));
  }
}

void System::UpdateMultitaps()
{
  const std::array<bool, 2> enabled = Controller::GetMultitapEnabledPorts(g_settings.multitap_mode);
  for (u32 i = 0; i < NUM_MULTITAPS; i++)
    Pad::SetMultitapEnabled(i, enabled[i]);
}

bool System::DumpRAM(std::string path, Error* error)
{
  if (!IsValid())
  {
    Error::SetStringView(error, "Invalid system state.");
    return false;
  }

  return FileSystem::WriteAtomicRenamedFile(std::move(path), g_bus.unprotected_ram, g_bus.ram_size, error);
}

bool System::DumpVRAM(std::string path, Error* error)
{
  if (!IsValid())
  {
    Error::SetStringView(error, "Invalid system state.");
    return false;
  }

  return GPU::DumpVRAMToFile(path, error);
}

bool System::DumpSPURAM(std::string path, Error* error)
{
  if (!IsValid())
  {
    Error::SetStringView(error, "Invalid system state.");
    return false;
  }

  return FileSystem::WriteAtomicRenamedFile(std::move(path), SPU::GetRAM(), error);
}

bool System::ChangeMedia(const std::string& path, u32 subimage_index, Error* error)
{
  // If it's the same multi-disc image, pull it out of the drive and switch in-place instead of opening it again.
  const bool reuse_image = (CDROM::HasMedia() && CDROM::GetMedia()->HasSubImages() && CDROM::GetMediaPath() == path);
  const u32 prev_subimage_index = reuse_image ? CDROM::GetCurrentSubImage() : 0;
  std::unique_ptr<CDImage> image =
    reuse_image ? CDROM::RemoveMedia(true) : CDImage::Open(path.c_str(), g_settings.cdrom_load_image_patches, error);
  if (!image)
    return false;

  // Freshly-opened images are already at the first subimage.
  bool okay = (!image->HasSubImages() || image->GetCurrentSubImage() == subimage_index ||
               image->SwitchSubImage(subimage_index, error));
  if (okay)
  {
    const DiscRegion region = GameList::GetCustomRegionForPath(path).value_or(GetRegionForImage(image.get()));
    UpdateRunningGame(path, image.get(), false);
    okay = CDROM::InsertMedia(image, region, s_state.running_game_serial, s_state.running_game_title,
                              GetCurrentGameSaveTitle(), error);
  }

  if (!okay)
  {
    // We took the image out of the drive, so put the previous subimage back.
    if (reuse_image)
    {
      if (image->GetCurrentSubImage() != prev_subimage_index)
        image->SwitchSubImage(prev_subimage_index, nullptr);

      const DiscRegion region = GameList::GetCustomRegionForPath(path).value_or(GetRegionForImage(image.get()));
      UpdateRunningGame(path, image.get(), false);
      CDROM::InsertMedia(image, region, s_state.running_game_serial, s_state.running_game_title,
                         GetCurrentGameSaveTitle(), nullptr);
    }

    return false;
  }

  // Precaching is not available for multi-disc images, don't complain on every subimage switch.
  if (g_settings.cdrom_load_image_to_ram && !reuse_image)
    CDROM::PrecacheMedia();

  return true;
}

bool System::InsertMedia(const char* path, u32 subimage_index)
{
  ClearMemorySaveStates(true, true);

  const bool switching_subimage =
    (CDROM::HasMedia() && CDROM::GetMedia()->HasSubImages() && CDROM::GetMediaPath() == path);

  Error error;
  if (!ChangeMedia(path, subimage_index, &error))
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Error, "DiscInserted", ICON_FA_COMPACT_DISC,
      fmt::format(TRANSLATE_FS("OSDMessage", "Failed to open disc image '{}': {}."), path, error.GetDescription()));
    return false;
  }

  INFO_LOG("Inserted media from {} ({}, {})", s_state.running_game_path, s_state.running_game_serial,
           s_state.running_game_title);

  if (switching_subimage)
  {
    const CDImage* const media = CDROM::GetMedia();
    const u32 index = media->GetCurrentSubImage();
    Host::AddIconOSDMessage(OSDMessageType::Info, "DiscInserted", ICON_FA_COMPACT_DISC,
                            fmt::format(TRANSLATE_FS("System", "Switched to sub-image {} ({}) in '{}'."),
                                        media->GetSubImageTitle(index), index + 1u,
                                        Path::GetFileName(media->GetPath())));
  }
  else
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, "DiscInserted", ICON_FA_COMPACT_DISC,
                            fmt::format(TRANSLATE_FS("OSDMessage", "Inserted disc '{}' ({})."),
                                        s_state.running_game_title, s_state.running_game_serial));
  }

  return true;
}

void System::RemoveMedia()
{
  ClearMemorySaveStates(true, true);
  if (CDROM::RemoveMedia(false))
    UpdateRunningGame(std::string(), nullptr, false);
}

void System::SetCDROMLidState(bool manual_control, bool manual_state)
{
  if (!IsValid())
    return;

  // manual control isn't saved in the state, so it would no longer match the shell open bit
  ClearMemorySaveStates(false, false);
  CDROM::SetLidState(manual_control, manual_state);
}

void System::UpdateRunningGame(const std::string& path, CDImage* image, bool booting)
{
  const std::string prev_serial = std::move(s_state.running_game_serial);

  s_state.running_game_path.clear();
  s_state.running_game_serial = {};
  s_state.running_game_title.clear();
  s_state.running_game_entry = nullptr;
  s_state.running_game_hash = 0;
  s_state.running_game_custom_title = false;
  s_state.game_entry_pc = INVALID_GAME_ENTRY_PC;
  s_state.game_entry_instruction = 0;

  std::optional<Achievements::GameHash> achievements_hash;
  if (!path.empty())
  {
    s_state.running_game_path = path;

    {
      const auto lock = GameList::GetLock();
      if (const GameList::Entry* entry = GameList::GetEntryForPath(path))
      {
        if ((s_state.running_game_custom_title = entry->has_custom_title))
          s_state.running_game_title = entry->title;
        if (entry->has_custom_serial)
          s_state.running_game_serial = entry->serial;
      }
    }

    if (IsExePath(path))
    {
      if (s_state.running_game_title.empty())
        s_state.running_game_title = Path::GetFileTitle(path);

      s_state.running_game_hash = GetGameHashFromFile(s_state.running_game_path.c_str());
      if (s_state.running_game_hash != 0 && s_state.running_game_serial.empty())
        s_state.running_game_serial = GetGameHashId(s_state.running_game_hash);
    }
    else if (IsPsfPath(path))
    {
      // TODO: We could pull the title from the PSF.
      if (s_state.running_game_title.empty())
        s_state.running_game_title = Path::GetFileTitle(path);
    }
    else if (IsGPUDumpPath(path))
    {
      DebugAssert(s_state.gpu_dump_player);
      if (s_state.gpu_dump_player)
      {
        if (s_state.running_game_serial.empty())
          s_state.running_game_serial = s_state.gpu_dump_player->GetSerial();

        if (!s_state.running_game_serial.empty())
        {
          s_state.running_game_entry = GameDatabase::GetEntryForSerial(s_state.running_game_serial);
          if (s_state.running_game_entry && s_state.running_game_title.empty())
          {
            s_state.running_game_title = s_state.running_game_entry->GetDisplayTitle(Core::GetBaseBoolSettingValue(
              GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES));
          }
          else if (s_state.running_game_title.empty())
          {
            s_state.running_game_title = s_state.running_game_serial;
          }
        }
      }
    }
    else if (image)
    {
      // Data discs should try to pull the title from the serial.
      if (image->GetTrack(1).mode != CDImage::TrackMode::Audio)
      {
        std::string id;
        std::pair<u32, u32> entry_point;
        GetGameDetailsFromImage(image, &id, &s_state.running_game_hash, &achievements_hash, &entry_point);
        s_state.game_entry_pc = entry_point.first;
        s_state.game_entry_instruction = entry_point.second;
        if (s_state.game_entry_pc == INVALID_GAME_ENTRY_PC) [[unlikely]]
          WARNING_LOG("Failed to locate boot executable entry point, game will be considered started immediately.");

        // Custom serial?
        s_state.running_game_entry = s_state.running_game_serial.empty() ?
                                       GameDatabase::GetEntryForGameDetails(id, s_state.running_game_hash) :
                                       GameDatabase::GetEntryForSerial(s_state.running_game_serial);
        if (s_state.running_game_entry)
        {
          if (s_state.running_game_serial.empty())
            s_state.running_game_serial = s_state.running_game_entry->serial;

          if (s_state.running_game_title.empty())
          {
            s_state.running_game_title = s_state.running_game_entry->GetDisplayTitle(Core::GetBaseBoolSettingValue(
              GameList::UI_SECTION_NAME, GameList::SETTING_KEY_LOCALIZED_TITLES, GameList::DEFAULT_LOCALIZED_TITLES));
          }
        }
        else
        {
          if (s_state.running_game_serial.empty())
            s_state.running_game_serial = std::move(id);

          // Don't display device names for unknown physical discs.
          if (s_state.running_game_title.empty())
          {
            if (CDImage::IsDeviceName(path.c_str()))
              s_state.running_game_title = TRANSLATE_STR("System", "Physical Disc");
            else
              s_state.running_game_title = Path::GetFileTitle(path);
          }
        }
      }
      else
      {
        // Audio CDs can get the title from the filename, unless it's a physical disc.
        if (s_state.running_game_title.empty())
        {
          if (CDImage::IsDeviceName(path.c_str()))
            s_state.running_game_title = TRANSLATE_STR("System", "Physical Disc");
          else
            s_state.running_game_title = Path::GetFileTitle(path);
        }
      }
    }
  }
  else if (!booting)
  {
    // Media removed, back to the BIOS. When booting, the title is set in LoadBIOS() instead.
    s_state.running_game_title = GetBIOSTitle();
  }

  // Re-arm the entry point check if the disc was changed before the game started, e.g. in the shell.
  // When booting, this happens in BootSystem() instead, once the boot mode is known.
  if (!booting && !s_state.game_started)
    ResetGameStarted();

  UpdateGameSettingsLayer(Core::GetSettingsLock());
  ApplySettings(true);

  if (!IsReplayingGPUDump())
  {
    Achievements::SetGameHash(achievements_hash);

    // Cheats are loaded later in Initialize().
    if (!booting)
    {
      const bool had_setting_overrides = Cheats::HasAnySettingOverrides();
      Cheats::ReloadCheats(true, true, false, false, true, true);
      if (had_setting_overrides)
        ApplySettings(true);

      if (g_settings.HasAnyPerGameMemoryCards())
        UpdateMemoryCards();
    }
  }

  if (s_state.running_game_serial != prev_serial)
    UpdateSessionTime(prev_serial);

  // BIOS title isn't known yet when booting, updated in BootSystem() instead.
  if (!booting)
    DiscordPresence::Update(false);

  if (!s_state.running_game_title.empty())
  {
    INFO_LOG("Game: {} | {} | HASH-{:016X}", s_state.running_game_title, s_state.running_game_serial,
             s_state.running_game_hash);
  }

  if (!booting)
  {
    VideoThread::UpdateGameInfo(s_state.running_game_title, s_state.running_game_serial, s_state.running_game_path,
                                s_state.running_game_hash);

    Host::OnSystemGameChanged(s_state.running_game_path, s_state.running_game_serial, s_state.running_game_title,
                              s_state.running_game_hash, s_state.exe_override);
  }
}

bool System::PopulateGameListEntryFromCurrentGame(GameList::Entry* entry, Error* error)
{
  if (!IsValid() || !GameList::CanEditGameSettingsForPath(s_state.running_game_path, s_state.running_game_serial))
  {
    Error::SetStringView(error, TRANSLATE_SV("System", "No valid game is running."));
    return false;
  }

  entry->path = s_state.running_game_path;
  entry->serial = s_state.running_game_serial;
  entry->title = s_state.running_game_title;
  entry->dbentry = s_state.running_game_entry;
  entry->hash = s_state.running_game_hash;
  entry->has_custom_title = s_state.running_game_custom_title;

  if (CDROM::HasMedia())
  {
    entry->type = CDROM::GetMedia()->HasSubImages() ? GameList::EntryType::Playlist : GameList::EntryType::Disc;
    entry->region = CDROM::GetDiscRegion();
  }
  else
  {
    entry->type = GameList::EntryType::PSExe;
    entry->region = ((s_state.region == ConsoleRegion::NTSC_U) ?
                       DiscRegion::NTSC_U :
                       ((s_state.region == ConsoleRegion::NTSC_J) ? DiscRegion::NTSC_J : DiscRegion::PAL));
  }

  {
    const auto lock = Achievements::GetLock();
    entry->achievements_game_id = Achievements::GetGameID();
    if (const std::optional<Achievements::GameHash> achievements_hash = Achievements::GetGameHash())
      entry->achievements_hash = achievements_hash.value();
  }
  entry->is_runtime_populated = true;

  return true;
}

bool System::CheckForRequiredSubQ(Error* error)
{
  if (IsReplayingGPUDump() || !s_state.running_game_entry ||
      !s_state.running_game_entry->HasTrait(GameDatabase::Trait::IsLibCryptProtected) ||
      CDROM::HasNonStandardOrReplacementSubQ())
  {
    return true;
  }

  WARNING_LOG("SBI file missing but required for {} ({})", s_state.running_game_serial, s_state.running_game_title);

  Error::SetStringFmt(
    error,
    TRANSLATE_FS("System", "You are attempting to run a libcrypt protected game without an SBI file:\n\n{0}: "
                           "{1}\n\nYour dump is incomplete, you must add the SBI file to run this game. \n\nThe "
                           "name of the SBI file must match the name of the disc image."),
    s_state.running_game_serial, s_state.running_game_title);

  return false;
}

std::vector<MediaChangeEntry> System::GetMediaChangeList(bool localized_titles)
{
  std::vector<MediaChangeEntry> ret;

  if (const CDImage* const media = CDROM::GetMedia(); media && media->HasSubImages())
  {
    // Sub-images all share the same game list entry, and therefore the same icon.
    std::string icon_path;
    {
      auto lock = GameList::GetLock();
      GameList::EnsureLoaded(lock);
      if (const GameList::Entry* entry = GameList::GetEntryForPath(media->GetPath()))
        icon_path = GameList::GetGameIconPath(entry, GameList::IconSource::Automatic);
    }

    const u32 count = media->GetSubImageCount();
    const u32 current_index = media->GetCurrentSubImage();
    ret.reserve(count);
    for (u32 i = 0; i < count; i++)
      ret.push_back(MediaChangeEntry{media->GetSubImageTitle(i), media->GetPath(), icon_path, i, i == current_index});
  }
  else if (s_state.running_game_entry && s_state.running_game_entry->disc_set)
  {
    auto lock = GameList::GetLock();
    GameList::EnsureLoaded(lock);
    for (const auto& [title, entry] :
         GameList::GetEntriesInDiscSet(s_state.running_game_entry->disc_set, localized_titles))
    {
      ret.push_back(MediaChangeEntry{std::string(title), entry->path,
                                     GameList::GetGameIconPath(entry, GameList::IconSource::Automatic), 0u,
                                     entry->path == s_state.running_game_path});
    }
  }

  return ret;
}

bool System::SwitchDiscFromSet(s32 direction, bool display_osd_message)
{
  // Multi-disc images switch between subimages instead.
  if (const CDImage* const media = IsValid() ? CDROM::GetMedia() : nullptr; media && media->HasSubImages())
  {
    const s32 new_index = static_cast<s32>(media->GetCurrentSubImage()) + direction;
    if (new_index < 0 || new_index >= static_cast<s32>(media->GetSubImageCount()))
    {
      if (display_osd_message)
      {
        Host::AddIconOSDMessage(OSDMessageType::Warning, "SwitchDiscFromSet", ICON_EMOJI_WARNING,
                                (direction < 0) ? TRANSLATE_STR("System", "There is no previous disc to switch to.") :
                                                  TRANSLATE_STR("System", "There is no next disc to switch to."));
      }

      return false;
    }

    // Copy the path, the image is temporarily removed from the drive while switching.
    const std::string path = media->GetPath();
    return InsertMedia(path.c_str(), static_cast<u32>(new_index));
  }

  if (!IsValid() || !s_state.running_game_entry || !s_state.running_game_entry->disc_set)
  {
    if (display_osd_message)
    {
      Host::AddIconOSDMessage(OSDMessageType::Warning, "SwitchDiscFromSet", ICON_EMOJI_WARNING,
                              TRANSLATE_STR("System", "Current game does not have multiple discs."));
    }

    return false;
  }

  s32 current_index = static_cast<s32>(s_state.running_game_entry->disc_set->serials.size());
  for (size_t i = 0; i < s_state.running_game_entry->disc_set->serials.size(); i++)
  {
    if (s_state.running_game_entry->disc_set->serials[i] == s_state.running_game_serial)
    {
      current_index = static_cast<s32>(i);
      break;
    }
  }

  if (current_index == static_cast<s32>(s_state.running_game_entry->disc_set->serials.size()))
  {
    if (display_osd_message)
    {
      Host::AddIconOSDMessage(OSDMessageType::Warning, "SwitchDiscFromSet", ICON_EMOJI_WARNING,
                              TRANSLATE_STR("System", "Could not determine current disc for switching."));
    }

    return false;
  }

  current_index += direction;
  if (current_index < 0 || current_index >= static_cast<s32>(s_state.running_game_entry->disc_set->serials.size()))
  {
    if (display_osd_message)
    {
      Host::AddIconOSDMessage(OSDMessageType::Warning, "SwitchDiscFromSet", ICON_EMOJI_WARNING,
                              (direction < 0) ? TRANSLATE_STR("System", "There is no previous disc to switch to.") :
                                                TRANSLATE_STR("System", "There is no next disc to switch to."));
    }

    return false;
  }

  const std::string_view& next_serial = s_state.running_game_entry->disc_set->serials[current_index];
  std::string next_path;
  {
    const auto lock = GameList::GetLock();
    const GameList::Entry* entry = GameList::GetEntryBySerial(next_serial);
    if (entry)
      next_path = entry->path;
  }

  if (next_path.empty())
  {
    if (display_osd_message)
    {
      Host::AddIconOSDMessage(OSDMessageType::Warning, "SwitchDiscFromSet", ICON_EMOJI_WARNING,
                              fmt::format(TRANSLATE_FS("System", "No disc found for serial {}."), next_serial));
    }

    return false;
  }

  return InsertMedia(next_path.c_str());
}

std::string_view System::GetCurrentGameSaveTitle()
{
  std::string_view ret;
  if (s_state.running_game_custom_title || !s_state.running_game_entry)
    ret = s_state.running_game_title;
  else
    ret = s_state.running_game_entry->GetSaveTitle();

  return ret;
}

bool System::SwitchToPreviousDisc(bool display_osd_message)
{
  return SwitchDiscFromSet(-1, display_osd_message);
}

bool System::SwitchToNextDisc(bool display_osd_message)
{
  return SwitchDiscFromSet(1, display_osd_message);
}

bool System::ShouldStartFullscreen()
{
  return Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "StartFullscreen", false);
}

bool System::ShouldStartPaused()
{
  return Core::GetBoolSettingValue(Settings::INTERFACE_SECTION_NAME, "StartPaused", false);
}

void System::CheckForSettingsChanges(const Settings& old_settings)
{
  if (IsValid())
  {
    ClearMemorySaveStates(false, false);

    if (g_settings.cpu_overclock_active != old_settings.cpu_overclock_active ||
        (g_settings.cpu_overclock_active &&
         (g_settings.cpu_overclock_numerator != old_settings.cpu_overclock_numerator ||
          g_settings.cpu_overclock_denominator != old_settings.cpu_overclock_denominator)))
    {
      UpdateOverclock(old_settings.cpu_overclock_numerator, old_settings.cpu_overclock_denominator,
                      old_settings.cpu_overclock_active);
    }

    if (g_settings.audio_backend != old_settings.audio_backend ||
        g_settings.audio_driver != old_settings.audio_driver ||
        g_settings.audio_output_device != old_settings.audio_output_device ||
        g_settings.audio_output_latency_ms != old_settings.audio_output_latency_ms ||
        g_settings.audio_output_latency_minimal != old_settings.audio_output_latency_minimal)
    {
      if (g_settings.audio_backend != old_settings.audio_backend)
      {
        Host::AddIconOSDMessage(OSDMessageType::Info, "AudioBackendSwitch", ICON_FA_HEADPHONES,
                                fmt::format(TRANSLATE_FS("OSDMessage", "Switching to {} audio backend."),
                                            AudioStream::GetBackendDisplayName(g_settings.audio_backend)));
      }

      const bool sound_effects_active = SoundEffectManager::IsInitialized();
      if (sound_effects_active)
        SoundEffectManager::Shutdown();

      SPU::CreateOutputStream();
      if (sound_effects_active)
        SoundEffectManager::EnsureInitialized();
    }
    else if (g_settings.audio_stretch_mode != old_settings.audio_stretch_mode ||
             g_settings.audio_buffer_ms != old_settings.audio_buffer_ms ||
             g_settings.audio_stretch_sequence_length_ms != old_settings.audio_stretch_sequence_length_ms ||
             g_settings.audio_stretch_seekwindow_ms != old_settings.audio_stretch_seekwindow_ms ||
             g_settings.audio_stretch_overlap_ms != old_settings.audio_stretch_overlap_ms ||
             g_settings.audio_stretch_use_quickseek != old_settings.audio_stretch_use_quickseek ||
             g_settings.audio_stretch_use_aa_filter != old_settings.audio_stretch_use_aa_filter ||
             g_settings.audio_surround_mode != old_settings.audio_surround_mode ||
             g_settings.audio_surround_lfe != old_settings.audio_surround_lfe ||
             g_settings.audio_surround_rear_ambience != old_settings.audio_surround_rear_ambience ||
             g_settings.audio_surround_multiband != old_settings.audio_surround_multiband)
    {
      SPU::CreateOutputStream();
    }

    if (g_settings.emulation_speed != old_settings.emulation_speed)
      UpdateThrottlePeriod();

    if (g_settings.cpu_execution_mode != old_settings.cpu_execution_mode)
    {
      Host::AddIconOSDMessage(OSDMessageType::Info, "CPUExecutionModeSwitch", ICON_FA_MICROCHIP,
                              fmt::format(TRANSLATE_FS("OSDMessage", "Switching to {} CPU execution mode."),
                                          TRANSLATE_SV("CPUExecutionMode", Settings::GetCPUExecutionModeDisplayName(
                                                                             g_settings.cpu_execution_mode))));
      CPU::UpdateDebugDispatcherFlag();
      InterruptExecution();
    }

    if (CPU::GetCurrentExecutionMode() != CPUExecutionMode::Interpreter &&
        (g_settings.cpu_recompiler_memory_exceptions != old_settings.cpu_recompiler_memory_exceptions ||
         g_settings.cpu_recompiler_block_linking != old_settings.cpu_recompiler_block_linking ||
         g_settings.cpu_recompiler_icache != old_settings.cpu_recompiler_icache ||
         g_settings.cpu_idle_fast_forward != old_settings.cpu_idle_fast_forward ||
         g_settings.bios_tty_logging != old_settings.bios_tty_logging))
    {
      Host::AddIconOSDMessage(OSDMessageType::Info, "CPUFlushAllBlocks", ICON_FA_MICROCHIP,
                              TRANSLATE_STR("OSDMessage", "Recompiler options changed, flushing all blocks."));
      CPU::CodeCache::Reset();
      CPU::g_state.bus_error = false;
    }
    else if (g_settings.bios_tty_logging != old_settings.bios_tty_logging)
    {
      // TTY interception requires debug dispatcher. The interpreter can also be in use because of a watchpoint.
      if (CPU::UpdateDebugDispatcherFlag())
        InterruptExecution();
    }

    if (g_settings.cpu_fastmem_mode != old_settings.cpu_fastmem_mode)
    {
      // Reallocate fastmem area, even if it's not being used.
      Bus::RemapFastmemViews();
      CPU::CodeCache::Reset();
      InterruptExecution();
    }

    if (Settings::IsCPURAMSizeForced(g_settings.cpu_ram_size) !=
        Settings::IsCPURAMSizeForced(old_settings.cpu_ram_size))
    {
      Bus::UpdateMappedRAMSize();
    }

    // RAM/VRAM size changes only take effect on reset.
    if (g_settings.cpu_ram_size != old_settings.cpu_ram_size || g_settings.gpu_vram_size != old_settings.gpu_vram_size)
      CheckForMemorySizeChanges(false);

    SPU::GetOutputStream().SetOutputVolume(GetAudioOutputVolume());

    // Console region can be changed
    if (g_settings.region != old_settings.region)
    {
      const ConsoleRegion new_region =
        (g_settings.region == ConsoleRegion::Auto) ? s_state.auto_region : g_settings.region;
      if (s_state.region != new_region)
      {
        WARNING_LOG("Changing console region from {} to {} while running",
                    Settings::GetConsoleRegionName(s_state.region), Settings::GetConsoleRegionName(new_region));
        s_state.region = new_region;
        GPU::UpdateSettings(old_settings);
      }
    }

    // CPU side GPU settings
    if (g_settings.display_deinterlacing_mode != old_settings.display_deinterlacing_mode ||
        g_settings.gpu_max_run_ahead_cycles != old_settings.gpu_max_run_ahead_cycles ||
        g_settings.gpu_force_video_timing != old_settings.gpu_force_video_timing ||
        g_settings.gpu_disable_textures != old_settings.gpu_disable_textures ||
        g_settings.gpu_disable_vertex_lighting != old_settings.gpu_disable_vertex_lighting ||
        g_settings.gpu_draw_oversized_polygons != old_settings.gpu_draw_oversized_polygons ||
        g_settings.display_crop_mode != old_settings.display_crop_mode ||
        g_settings.display_active_start_offset != old_settings.display_active_start_offset ||
        g_settings.display_active_end_offset != old_settings.display_active_end_offset ||
        g_settings.display_line_start_offset != old_settings.display_line_start_offset ||
        g_settings.display_line_end_offset != old_settings.display_line_end_offset)
    {
      GPU::UpdateSettings(old_settings);
    }

    if (g_settings.gpu_renderer != old_settings.gpu_renderer)
    {
      // RecreateGPU() also pushes new settings to the thread.
      Host::AddIconOSDMessage(OSDMessageType::Info, "RendererSwitch", ICON_FA_PAINT_ROLLER,
                              fmt::format(TRANSLATE_FS("OSDMessage", "Switching to {}{} GPU renderer."),
                                          Settings::GetRendererName(g_settings.gpu_renderer),
                                          g_settings.gpu_use_debug_device ? " (debug)" : ""));
      RecreateGPU(g_settings.gpu_renderer);
    }
    else if (g_settings.gpu_resolution_scale != old_settings.gpu_resolution_scale ||
             g_settings.gpu_multisamples != old_settings.gpu_multisamples ||
             g_settings.gpu_per_sample_shading != old_settings.gpu_per_sample_shading ||
             g_settings.gpu_max_queued_frames != old_settings.gpu_max_queued_frames ||
             g_settings.gpu_use_software_renderer_for_readbacks !=
               old_settings.gpu_use_software_renderer_for_readbacks ||
             g_settings.gpu_use_software_renderer_for_memory_states !=
               old_settings.gpu_use_software_renderer_for_memory_states ||
             g_settings.gpu_scaled_interlacing != old_settings.gpu_scaled_interlacing ||
             g_settings.gpu_force_round_texcoords != old_settings.gpu_force_round_texcoords ||
             g_settings.gpu_disable_upscaled_direct_textures != old_settings.gpu_disable_upscaled_direct_textures ||
             g_settings.gpu_filter_framebuffer_uploads != old_settings.gpu_filter_framebuffer_uploads ||
             g_settings.gpu_filter_framebuffer_uploads_minimum_width !=
               old_settings.gpu_filter_framebuffer_uploads_minimum_width ||
             g_settings.gpu_filter_framebuffer_uploads_minimum_height !=
               old_settings.gpu_filter_framebuffer_uploads_minimum_height ||
             g_settings.gpu_texture_filter != old_settings.gpu_texture_filter ||
             g_settings.gpu_sprite_texture_filter != old_settings.gpu_sprite_texture_filter ||
             g_settings.gpu_dithering_mode != old_settings.gpu_dithering_mode ||
             g_settings.gpu_line_detect_mode != old_settings.gpu_line_detect_mode ||
             g_settings.gpu_downsample_mode != old_settings.gpu_downsample_mode ||
             g_settings.gpu_downsample_scale != old_settings.gpu_downsample_scale ||
             g_settings.gpu_wireframe_mode != old_settings.gpu_wireframe_mode ||
             g_settings.gpu_modulation_crop != old_settings.gpu_modulation_crop ||
             g_settings.gpu_sw_texture_cache != old_settings.gpu_sw_texture_cache ||
             g_settings.gpu_texture_cache != old_settings.gpu_texture_cache ||
             g_settings.display_deinterlacing_mode != old_settings.display_deinterlacing_mode ||
             g_settings.display_24bit_deblocking != old_settings.display_24bit_deblocking ||
             g_settings.display_24bit_chroma_smoothing != old_settings.display_24bit_chroma_smoothing ||
             g_settings.display_aspect_ratio != old_settings.display_aspect_ratio ||
             g_settings.display_scaling != old_settings.display_scaling ||
             g_settings.display_scaling_24bit != old_settings.display_scaling_24bit ||
             g_settings.display_fine_crop_mode != old_settings.display_fine_crop_mode ||
             g_settings.display_fine_crop_amount != old_settings.display_fine_crop_amount ||
             g_settings.display_alignment != old_settings.display_alignment ||
             g_settings.display_rotation != old_settings.display_rotation ||
             g_settings.gpu_pgxp_enable != old_settings.gpu_pgxp_enable ||
             g_settings.gpu_pgxp_texture_correction != old_settings.gpu_pgxp_texture_correction ||
             g_settings.gpu_pgxp_color_correction != old_settings.gpu_pgxp_color_correction ||
             g_settings.gpu_pgxp_depth_buffer != old_settings.gpu_pgxp_depth_buffer ||
             g_settings.gpu_pgxp_vertex_cache != old_settings.gpu_pgxp_vertex_cache ||
             g_settings.gpu_pgxp_depth_clear_threshold != old_settings.gpu_pgxp_depth_clear_threshold ||
             g_settings.gpu_pgxp_depth_bias != old_settings.gpu_pgxp_depth_bias ||
             g_settings.gpu_pgxp_transparent_depth != old_settings.gpu_pgxp_transparent_depth ||
             g_settings.display_active_start_offset != old_settings.display_active_start_offset ||
             g_settings.display_active_end_offset != old_settings.display_active_end_offset ||
             g_settings.display_line_start_offset != old_settings.display_line_start_offset ||
             g_settings.display_line_end_offset != old_settings.display_line_end_offset ||
             g_settings.gpu_show_vram != old_settings.gpu_show_vram ||
             g_settings.debug_window_visibility != old_settings.debug_window_visibility ||
             g_settings.rewind_enable != old_settings.rewind_enable ||
             g_settings.runahead_frames != old_settings.runahead_frames ||
             g_settings.texture_replacements != old_settings.texture_replacements)
    {
      VideoThread::UpdateSettings(true, false, false);

      // NOTE: Must come after the GPU thread settings update, otherwise it allocs the wrong size textures.
      const bool use_existing_textures = (g_settings.gpu_resolution_scale == old_settings.gpu_resolution_scale &&
                                          g_settings.gpu_multisamples == old_settings.gpu_multisamples);
      if (g_settings.rewind_enable == old_settings.rewind_enable &&
          g_settings.rewind_save_frequency == old_settings.rewind_save_frequency &&
          g_settings.rewind_buffer_size_mb == old_settings.rewind_buffer_size_mb &&
          g_settings.runahead_frames == old_settings.runahead_frames)
      {
        // done below if rewind settings changed
        ReallocateRunaheadTextures(use_existing_textures);
      }

      if (IsPaused())
      {
        // resolution change needs display updated
        GPU::UpdateDisplay(false);
        VideoThread::PresentCurrentFrame();
      }
    }
    else if (const bool device_settings_changed = g_settings.AreGPUDeviceSettingsChanged(old_settings);
             device_settings_changed || g_settings.gpu_use_thread != old_settings.gpu_use_thread ||
             g_settings.display_show_messages != old_settings.display_show_messages ||
             g_settings.display_animate_messages != old_settings.display_animate_messages ||
             g_settings.display_blur_message_backgrounds != old_settings.display_blur_message_backgrounds ||
             g_settings.display_show_fps != old_settings.display_show_fps ||
             g_settings.display_show_speed != old_settings.display_show_speed ||
             g_settings.display_show_gpu_stats != old_settings.display_show_gpu_stats ||
             g_settings.display_show_resolution != old_settings.display_show_resolution ||
             g_settings.display_show_latency_stats != old_settings.display_show_latency_stats ||
             g_settings.display_show_sio_stats != old_settings.display_show_sio_stats ||
             g_settings.display_show_cpu_usage != old_settings.display_show_cpu_usage ||
             g_settings.display_show_gpu_usage != old_settings.display_show_gpu_usage ||
             g_settings.display_show_frame_times != old_settings.display_show_frame_times ||
             g_settings.display_show_frame_number != old_settings.display_show_frame_number ||
             g_settings.display_show_status_indicators != old_settings.display_show_status_indicators ||
             g_settings.display_show_inputs != old_settings.display_show_inputs ||
             g_settings.display_show_enhancements != old_settings.display_show_enhancements ||
             g_settings.display_auto_resize_window != old_settings.display_auto_resize_window ||
             g_settings.display_screenshot_mode != old_settings.display_screenshot_mode ||
             g_settings.display_osd_scale != old_settings.display_osd_scale ||
             g_settings.display_osd_margin != old_settings.display_osd_margin ||
             g_settings.display_osd_message_duration != old_settings.display_osd_message_duration ||
             g_settings.display_osd_message_location != old_settings.display_osd_message_location ||
             g_settings.achievements_rich_presence_monitor != old_settings.achievements_rich_presence_monitor ||
             g_settings.achievements_notification_location != old_settings.achievements_notification_location ||
             g_settings.achievements_indicator_location != old_settings.achievements_indicator_location ||
             g_settings.achievements_challenge_indicator_mode != old_settings.achievements_challenge_indicator_mode ||
             g_settings.achievements_progress_indicator_mode != old_settings.achievements_progress_indicator_mode ||
             g_settings.achievements_notification_scale != old_settings.achievements_notification_scale ||
             g_settings.achievements_indicator_scale != old_settings.achievements_indicator_scale)
    {
      const bool thread_changed = (g_settings.gpu_use_thread != old_settings.gpu_use_thread);
      if (device_settings_changed)
      {
        // device changes are super icky, we need to purge and recreate any rewind states
        FreeMemorySaveStateStorage(false);
        StopMediaCapture();
        VideoThread::UpdateSettings(true, true, thread_changed);

        if (g_settings.rewind_enable == old_settings.rewind_enable &&
            g_settings.rewind_save_frequency == old_settings.rewind_save_frequency &&
            g_settings.rewind_buffer_size_mb == old_settings.rewind_buffer_size_mb &&
            g_settings.runahead_frames == old_settings.runahead_frames)
        {
          // done below if rewind settings changed
          ClearMemorySaveStates(true, false);
        }

        if (IsPaused())
        {
          // and display the current frame on the new device
          GPU::UpdateDisplay(false);
          VideoThread::PresentCurrentFrame();
        }
      }
      else
      {
        // don't need to represent here, because the OSD isn't visible while paused anyway
        VideoThread::UpdateSettings(true, false, thread_changed);
      }
    }

    if (g_settings.gpu_widescreen_hack != old_settings.gpu_widescreen_hack ||
        g_settings.display_aspect_ratio != old_settings.display_aspect_ratio)
    {
      UpdateGTEAspectRatio();
    }

    if (g_settings.gpu_pgxp_enable != old_settings.gpu_pgxp_enable ||
        (g_settings.gpu_pgxp_enable && (g_settings.gpu_pgxp_culling != old_settings.gpu_pgxp_culling ||
                                        g_settings.gpu_pgxp_vertex_cache != old_settings.gpu_pgxp_vertex_cache ||
                                        g_settings.gpu_pgxp_cpu != old_settings.gpu_pgxp_cpu)))
    {
      if (old_settings.gpu_pgxp_enable)
        CPU::PGXP::Shutdown();

      if (g_settings.gpu_pgxp_enable)
        CPU::PGXP::Initialize();

      CPU::CodeCache::Reset();
      CPU::UpdateDebugDispatcherFlag();
      InterruptExecution();
    }

    if (g_settings.cdrom_readahead_sectors != old_settings.cdrom_readahead_sectors ||
        g_settings.cdrom_physical_readahead_sectors != old_settings.cdrom_physical_readahead_sectors)
    {
      CDROM::UpdateReadaheadSectors();
    }

    if (g_settings.debug_window_visibility != old_settings.debug_window_visibility)
      SPU::UpdateDebugEnabled();

    bool controllers_updated = false;
    for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
    {
      if (g_settings.controller_types[i] != old_settings.controller_types[i])
      {
        UpdateControllers();
        ResetControllers();
        controllers_updated = true;
        break;
      }
    }

    if (!controllers_updated)
      UpdateControllerSettings();

    if (g_settings.memory_card_types != old_settings.memory_card_types ||
        g_settings.memory_card_paths != old_settings.memory_card_paths ||
        (g_settings.memory_card_use_playlist_title != old_settings.memory_card_use_playlist_title))
    {
      UpdateMemoryCards();
    }

    if (g_settings.rewind_enable != old_settings.rewind_enable ||
        g_settings.rewind_save_frequency != old_settings.rewind_save_frequency ||
        g_settings.rewind_buffer_size_mb != old_settings.rewind_buffer_size_mb ||
        g_settings.runahead_frames != old_settings.runahead_frames ||
        g_settings.gpu_texture_cache != old_settings.gpu_texture_cache)
    {
      // NOTE: The texture cache changes the size of memory states, and therefore how many fit in the buffer.
      UpdateMemorySaveStateSettings(true);
    }

    if (g_settings.audio_backend != old_settings.audio_backend ||
        g_settings.emulation_speed != old_settings.emulation_speed ||
        g_settings.fast_forward_speed != old_settings.fast_forward_speed ||
        g_settings.display_optimal_frame_pacing != old_settings.display_optimal_frame_pacing ||
        g_settings.display_skip_presenting_duplicate_frames != old_settings.display_skip_presenting_duplicate_frames ||
        g_settings.display_pre_frame_sleep != old_settings.display_pre_frame_sleep ||
        g_settings.display_pre_frame_sleep_buffer != old_settings.display_pre_frame_sleep_buffer ||
        g_settings.display_vsync != old_settings.display_vsync ||
        g_settings.display_mailbox_presentation != old_settings.display_mailbox_presentation ||
        g_settings.sync_to_host_refresh_rate != old_settings.sync_to_host_refresh_rate)
    {
      UpdateSpeedLimiterState();
    }

    if (g_settings.multitap_mode != old_settings.multitap_mode)
      UpdateMultitaps();

    if (g_settings.pio_device_type != old_settings.pio_device_type ||
        g_settings.pio_flash_image_path != old_settings.pio_flash_image_path ||
        g_settings.pio_flash_write_enable != old_settings.pio_flash_write_enable ||
        g_settings.pio_switch_active != old_settings.pio_switch_active)
    {
      PIO::UpdateSettings(old_settings);

      // EXP1 blocks aren't protected, so code compiled from the old device has to be flushed.
      if (g_settings.pio_device_type != old_settings.pio_device_type)
        CPU::CodeCache::Reset();
    }

    SIO::UpdateSettings(old_settings);

    if (g_settings.inhibit_screensaver != old_settings.inhibit_screensaver)
      InhibitScreensaver(!IsPaused() && g_settings.inhibit_screensaver);

    if (g_settings.enable_gdb_server != old_settings.enable_gdb_server ||
        g_settings.gdb_server_port != old_settings.gdb_server_port)
    {
      GDBServer::Shutdown();
      if (g_settings.enable_gdb_server)
        GDBServer::Initialize(g_settings.gdb_server_port);
    }

    // Memory cards, achievements and the PIO device change the maximum memory state size.
    if ((!s_state.rewind_save_states.empty() &&
         s_state.rewind_save_states.front().state_data.size() < GetMaxSaveStateSize(true, false)) ||
        (!s_state.runahead_save_states.empty() &&
         s_state.runahead_save_states.front().state_data.size() < GetMaxSaveStateSize(true, true)))
    {
      ClearMemorySaveStates(true, true);
    }
  }
  else
  {
    const bool thread_changed = (g_settings.gpu_use_thread != old_settings.gpu_use_thread);
    if (VideoThread::IsFullscreenUIRequested() || thread_changed)
    {
      // handle device setting updates as well
      const bool device_changed =
        (g_settings.gpu_renderer != old_settings.gpu_renderer || g_settings.AreGPUDeviceSettingsChanged(old_settings));
      if (device_changed || thread_changed)
        VideoThread::UpdateSettings(false, device_changed, thread_changed);

      if (g_settings.display_vsync != old_settings.display_vsync ||
          g_settings.display_mailbox_presentation != old_settings.display_mailbox_presentation)
      {
        UpdateDisplayVSync();
      }

      if ((g_settings.audio_backend != old_settings.audio_backend ||
           g_settings.audio_driver != old_settings.audio_driver ||
           g_settings.audio_output_device != old_settings.audio_output_device) &&
          SoundEffectManager::IsInitialized())
      {
        SoundEffectManager::Shutdown();
        SoundEffectManager::EnsureInitialized();
      }
    }
  }

  if (g_settings.disable_background_input != old_settings.disable_background_input)
    InputManager::UpdateInputIgnoreState();

  if (g_settings.reduce_idle_frame_rate != old_settings.reduce_idle_frame_rate)
    VideoThread::UpdateThrottleIdle();

  if (g_settings.audio_sound_effect_volume != old_settings.audio_sound_effect_volume)
    SoundEffectManager::SetVolume(g_settings.audio_sound_effect_volume);

  Achievements::UpdateSettings(old_settings);

  if (g_settings.enable_discord_presence != old_settings.enable_discord_presence)
  {
    if (g_settings.enable_discord_presence)
      DiscordPresence::Initialize();
    else
      DiscordPresence::Shutdown();
  }

  if (g_settings.export_shared_memory != old_settings.export_shared_memory) [[unlikely]]
  {
    Error error;
    if (!Bus::ReallocateMemoryMap(g_settings.export_shared_memory, &error)) [[unlikely]]
    {
      if (IsValid())
      {
        AbnormalShutdown(fmt::format("Failed to reallocate memory map: {}", error.GetDescription()));
        return;
      }
    }
  }

  if (IsValid() && g_settings.gpu_use_thread && g_settings.gpu_max_queued_frames != old_settings.gpu_max_queued_frames)
    [[unlikely]]
  {
    VideoThread::SyncThread(false);
  }
}

void System::CheckForMemorySizeChanges(bool booting)
{
  // RAM/VRAM size changes only take effect on reset.
  const bool ram_pending = (Settings::GetCPURAMSizeBytes(g_settings.cpu_ram_size) != g_bus.ram_size);
  const bool vram_pending = ((g_settings.gpu_vram_size != GPUVRAMSize::Default) != GPU::Is2MBVRAMEnabled());
  if (ram_pending || vram_pending)
  {
    SmallString details;
    if (ram_pending)
    {
      details.append(" " ICON_EMOJI_BULLET " ");
      details.append_format(TRANSLATE_FS("System", "RAM will change to {}."),
                            Settings::GetCPURAMSizeDisplayName(g_settings.cpu_ram_size));
      details.append('\n');
    }
    if (vram_pending)
    {
      details.append(" " ICON_EMOJI_BULLET " ");
      details.append_format(TRANSLATE_FS("System", "VRAM will change to {}."),
                            Settings::GetGPUVRAMSizeDisplayName(g_settings.gpu_vram_size));
      details.append('\n');
    }
    details.pop_back();

    Host::AddIconOSDMessage(OSDMessageType::Warning, "MemorySizeChanged", ICON_FA_MEMORY,
                            TRANSLATE_STR("System", "Memory size changes will apply when the game is reset."),
                            std::string(details.view()));
  }
  else if (!booting)
  {
    Host::RemoveKeyedOSDMessage("MemorySizeChanged");
  }
}

void System::SetTaintsFromSettings()
{
  s_state.taints = 0;

  if (g_settings.cdrom_read_speedup > 1)
    SetTaint(Taint::CDROMReadSpeedup);
  if (g_settings.cdrom_seek_speedup > 1)
    SetTaint(Taint::CDROMSeekSpeedup);
  if (g_settings.cpu_overclock_active)
    SetTaint(Taint::CPUOverclock);
  if (g_settings.gpu_force_video_timing != ForceVideoTimingMode::Disabled)
    SetTaint(Taint::ForceFrameTimings);
  if (g_settings.cpu_ram_size != Settings::DEFAULT_CPU_RAM_SIZE)
    SetTaint(Taint::ExpandedRAM);
  if (g_settings.gpu_vram_size != GPUVRAMSize::Default)
    SetTaint(Taint::ExpandedVRAM);
  if (Cheats::GetActivePatchCount() > 0)
    SetTaint(Taint::Patches);
  if (Cheats::GetActiveCheatCount() > 0)
    SetTaint(Taint::Cheats);
}

void System::WarnAboutStateTaints(u32 state_taints)
{
  const u32 taints_active_in_file = state_taints & ~s_state.taints;
  if (taints_active_in_file == 0)
    return;

  LargeString messages;
  for (u32 i = 0; i < static_cast<u32>(Taint::MaxCount); i++)
  {
    if (!(taints_active_in_file & (1u << i)))
      continue;

    messages.append(" \u2022 ");
    messages.append(GetTaintDisplayName(static_cast<Taint>(i)));
    messages.append('\n');
  }

  if (messages.empty())
    return;

  Host::AddIconOSDMessage(
    OSDMessageType::Error, "SystemTaintsFromState", ICON_EMOJI_WARNING,
    TRANSLATE_STR("System", "This save state was created with the following tainted options, and may be unstable.\n"
                            "You must save to a memory card and reset the game to clear any effects."),
    std::string(messages.view()));
}

void System::WarnAboutUnsafeSettings()
{
  LargeString messages;
  const auto append = [&messages](std::string_view msg) {
    messages.append(" \u2022 ");
    messages.append(msg);
    messages.append('\n');
  };
  const auto append_format = [&messages]<typename... T>(fmt::format_string<T...> fmt, T&&... args) {
    messages.append(" \u2022 ");
    messages.append_vformat(fmt.get(), fmt::make_format_args(args...));
    messages.append('\n');
  };
  const auto has_trait = [](GameDatabase::Trait trait) {
    return (g_settings.apply_compatibility_settings && s_state.running_game_entry &&
            s_state.running_game_entry->HasTrait(trait));
  };

  static constexpr std::string_view safe_mode_osd_key = "SafeModeWarn";

  if (g_settings.disable_all_enhancements)
  {
    if (g_settings.cpu_overclock_active)
      append(TRANSLATE_SV("System", "Overclock disabled."));
    if (g_settings.cpu_ram_size != Settings::DEFAULT_CPU_RAM_SIZE)
      append(TRANSLATE_SV("System", "RAM size set to default."));
    if (g_settings.gpu_vram_size != GPUVRAMSize::Default)
      append(TRANSLATE_SV("System", "2MB VRAM disabled."));
    if (g_settings.gpu_resolution_scale != 1)
      append(TRANSLATE_SV("System", "Resolution scale set to 1x."));
    if (g_settings.gpu_multisamples != 1)
      append(TRANSLATE_SV("System", "Multisample anti-aliasing disabled."));
    if (g_settings.gpu_dithering_mode != GPUDitheringMode::Unscaled)
      append(TRANSLATE_SV("System", "Dithering set to unscaled."));
    if (g_settings.gpu_texture_filter != GPUTextureFilter::Nearest ||
        g_settings.gpu_sprite_texture_filter != GPUTextureFilter::Nearest)
    {
      append(TRANSLATE_SV("System", "Texture filtering disabled."));
    }
    if (g_settings.gpu_wireframe_mode != GPUWireframeMode::Disabled)
      append(TRANSLATE_SV("System", "Wireframe rendering disabled."));
    if (g_settings.gpu_disable_textures)
      append(TRANSLATE_SV("System", "Textures enabled."));
    if (g_settings.gpu_disable_vertex_lighting)
      append(TRANSLATE_SV("System", "Vertex lighting enabled."));
    if (g_settings.gpu_draw_oversized_polygons)
      append(TRANSLATE_SV("System", "Drawing of oversized polygons disabled."));
    if (g_settings.gpu_downsample_mode != GPUDownsampleMode::Disabled)
      append(TRANSLATE_SV("System", "Downsampling disabled."));
    if (g_settings.display_deinterlacing_mode == DisplayDeinterlacingMode::Progressive)
      append(TRANSLATE_SV("System", "Interlaced rendering enabled."));
    if (g_settings.gpu_force_video_timing != ForceVideoTimingMode::Disabled)
      append(TRANSLATE_SV("System", "Video timings set to default."));
    if (g_settings.gpu_widescreen_hack)
      append(TRANSLATE_SV("System", "Widescreen rendering disabled."));
    if (g_settings.gpu_pgxp_enable)
      append(TRANSLATE_SV("System", "PGXP disabled."));
    if (g_settings.gpu_modulation_crop)
      append(TRANSLATE_SV("System", "Texture modulation cropping disabled."));
    if (g_settings.gpu_sw_texture_cache)
      append(TRANSLATE_SV("System", "Software renderer texture cache disabled."));
    if (g_settings.gpu_texture_cache)
      append(TRANSLATE_SV("System", "GPU texture cache disabled."));
    if (g_settings.display_24bit_deblocking)
      append(TRANSLATE_SV("System", "FMV deblocking disabled."));
    if (g_settings.display_24bit_chroma_smoothing)
      append(TRANSLATE_SV("System", "FMV chroma smoothing disabled."));
    if (g_settings.cdrom_read_speedup != 1)
      append(TRANSLATE_SV("System", "CD-ROM read speedup disabled."));
    if (g_settings.cdrom_seek_speedup != 1)
      append(TRANSLATE_SV("System", "CD-ROM seek speedup disabled."));
    if (g_settings.cdrom_mute_cd_audio)
      append(TRANSLATE_SV("System", "Mute CD-ROM audio disabled."));
    else if (g_settings.cdrom_cd_audio_volume != 100)
      append(TRANSLATE_SV("System", "CD-ROM audio volume reset."));
    if (g_settings.texture_replacements.enable_vram_write_replacements)
      append(TRANSLATE_SV("System", "VRAM write texture replacements disabled."));
    if (g_settings.mdec_use_old_routines)
      append(TRANSLATE_SV("System", "Use old MDEC routines disabled."));
    if (g_settings.spu_immediate_key_on_off)
      append(TRANSLATE_SV("System", "SPU immediate key on/off disabled."));
    if (g_settings.pio_device_type != PIODeviceType::None)
      append(TRANSLATE_SV("System", "PIO device removed."));
    if (g_settings.pcdrv_enable)
      append(TRANSLATE_SV("System", "PCDrv disabled."));
    if (g_settings.pcsx_expansion_region_enable)
      append(TRANSLATE_SV("System", "PCSX Expansion Region disabled."));
    if (g_settings.bios_patch_fast_boot)
      append(TRANSLATE_SV("System", "Fast boot disabled."));
    if (g_settings.bios_reset_spu_on_game_start)
      append(TRANSLATE_SV("System", "Reset SPU on game start disabled."));

    Host::AddIconOSDMessage(OSDMessageType::Warning, std::string(safe_mode_osd_key), ICON_EMOJI_WARNING,
                            TRANSLATE_STR("System", "Safe mode is enabled."), std::string(messages.view()));
    messages.clear();
  }
  else
  {
    Host::RemoveKeyedOSDMessage(std::string(safe_mode_osd_key));
  }

  if (!g_settings.disable_all_enhancements)
  {
    if (g_settings.cpu_overclock_active)
    {
      append_format(TRANSLATE_FS("System", "CPU clock speed is set to {}% ({} / {}). This may crash games."),
                    g_settings.GetCPUOverclockPercent(), g_settings.cpu_overclock_numerator,
                    g_settings.cpu_overclock_denominator);
    }
    if ((g_settings.cdrom_read_speedup != 1 && !has_trait(GameDatabase::Trait::DisableCDROMReadSpeedup)) ||
        (g_settings.cdrom_seek_speedup != 1 && !has_trait(GameDatabase::Trait::DisableCDROMSeekSpeedup)))
    {
      append(TRANSLATE_SV("System", "CD-ROM read/seek speedup is enabled. This may crash games."));
    }
    if (g_settings.gpu_force_video_timing != ForceVideoTimingMode::Disabled)
      append(TRANSLATE_SV("System", "Frame rate is not set to automatic. Games may run at incorrect speeds."));
    if (!g_settings.IsUsingSoftwareRenderer())
    {
      if (g_settings.gpu_multisamples != 1)
      {
        append(TRANSLATE_SV("System", "Multisample anti-aliasing is enabled, some games may not render correctly."));
      }
      if (g_settings.gpu_resolution_scale > 1 && g_settings.gpu_force_round_texcoords)
      {
        append(
          TRANSLATE_SV("System", "Round upscaled texture coordinates is enabled. This may cause rendering errors."));
      }
      if (g_settings.gpu_pgxp_tolerance >= 0.0f)
      {
        append(
          TRANSLATE_SV("System", "PGXP Geometry Tolerance is not set to default. This may cause rendering errors."));
      }
    }
    if (g_settings.cpu_ram_size != Settings::DEFAULT_CPU_RAM_SIZE)
    {
      append_format(TRANSLATE_FS("System", "RAM size is set to {}, this may be incompatible with some games."),
                    Settings::GetCPURAMSizeDisplayName(g_settings.cpu_ram_size));
    }
    if (g_settings.gpu_vram_size != Settings::DEFAULT_GPU_VRAM_SIZE)
    {
      append_format(TRANSLATE_FS("System", "VRAM size is set to {}, this may be incompatible with some games."),
                    Settings::GetGPUVRAMSizeDisplayName(g_settings.gpu_vram_size));
    }
    if (g_settings.cpu_execution_mode == CPUExecutionMode::CachedInterpreter)
      append(TRANSLATE_SV("System", "Cached interpreter is being used, this may be incompatible with some games."));

    if (g_settings.spu_immediate_key_on_off)
      append(TRANSLATE_SV("System", "SPU immediate key on/off is enabled. This may break sound in some games."));

    // Always display TC warning.
    if (g_settings.gpu_texture_cache)
    {
      append(TRANSLATE_SV(
        "System", "Texture cache is enabled. This feature is experimental, some games may not render correctly."));
    }

    // Potential performance issues.
    if (g_settings.cpu_fastmem_mode != Settings::DEFAULT_CPU_FASTMEM_MODE)
    {
      append_format(TRANSLATE_FS("System", "Fastmem mode is set to {}, this will reduce performance."),
                    Settings::GetCPUFastmemModeName(g_settings.cpu_fastmem_mode));
    }
  }

  if (!g_settings.apply_compatibility_settings)
    append(TRANSLATE_STR("System", "Compatibility settings are not enabled. Some games may not function correctly."));

  if (g_settings.cdrom_subq_skew)
    append(TRANSLATE_SV("System", "CD-ROM SubQ Skew is enabled. This will break games."));

  static constexpr std::string_view osd_key = "UnsafeCfgWarn";
  if (!messages.empty())
  {
    if (messages.back() == '\n')
      messages.pop_back();

    LogUnsafeSettingsToConsole(messages);

    Host::AddIconOSDMessage(OSDMessageType::Warning, std::string(osd_key), ICON_EMOJI_WARNING,
                            TRANSLATE_STR("System", "One or more unsafe settings is enabled."),
                            std::string(messages.view()));
  }
  else
  {
    Host::RemoveKeyedOSDMessage(std::string(osd_key));
  }
}

void System::LogUnsafeSettingsToConsole(const SmallStringBase& messages)
{
  // a not-great way of getting rid of the icons for the console message
  LargeString console_messages = messages;
  for (;;)
  {
    const s32 pos = console_messages.find("\xef");
    if (pos >= 0)
    {
      console_messages.erase(pos, 3);
      console_messages.insert(pos, "[Unsafe Settings]");
    }
    else
    {
      break;
    }
  }
  WARNING_LOG(console_messages);
}

u32 System::GetRewindSlotCountForBufferSize(u32 buffer_size_mb, size_t slot_size)
{
  const u64 buffer_size = static_cast<u64>(buffer_size_mb) * 1024 * 1024;
  return (slot_size > 0) ? static_cast<u32>(buffer_size / slot_size) : 0;
}

void System::UpdateMemorySaveStateSettings(bool recycle_textures)
{
  FreeMemorySaveStateStorage(recycle_textures);

  s_state.rewind_save_interval = 0;
  s_state.runahead_frames = 0;
  s_state.runahead_replay_pending = false;

  if (IsReplayingGPUDump()) [[unlikely]]
    return;

  u32 num_rewind_slots = 0;
  if (g_settings.rewind_enable)
  {
    num_rewind_slots = GetRewindSlotCountForBufferSize(g_settings.rewind_buffer_size_mb, GetRewindSlotSize());
    if (num_rewind_slots == 0)
    {
      Host::AddIconOSDMessage(OSDMessageType::Error, "RewindError", ICON_EMOJI_NO_ENTRY_SIGN,
                              TRANSLATE_STR("System", "Rewind Disabled"),
                              TRANSLATE_STR("System", "Rewind buffer size is too small to hold a single save state."));
    }
  }

  if (num_rewind_slots > 0 || g_settings.runahead_frames > 0)
  {
    Error error;
    if (AllocateMemorySaveStates(num_rewind_slots, g_settings.runahead_frames, &error))
    {
      if (num_rewind_slots > 0)
      {
        VideoThread::RunOnThread(&System::AllocateRewindVideoThreadResources);
        UpdateRewindSaveInterval();
        INFO_LOG("Rewind is enabled with {} slots ({} MB buffer, {} bytes per slot), saving every {} frames",
                 num_rewind_slots, g_settings.rewind_buffer_size_mb, GetRewindSlotSize(), s_state.rewind_save_interval);
      }

      if (g_settings.runahead_frames > 0 && AllocateRunaheadTextures(recycle_textures))
      {
        s_state.runahead_frames = g_settings.runahead_frames;
        INFO_LOG("Runahead is active with {} frames", s_state.runahead_frames);
      }
    }
    else
    {
      ERROR_LOG("Failed to allocate memory save states: {}", error.GetDescription());
      Host::AddIconOSDMessage(OSDMessageType::Error, "RewindError", ICON_EMOJI_NO_ENTRY_SIGN,
                              TRANSLATE_STR("System", "Rewind/Runahead Disabled"), error.TakeDescription());
    }
  }

  // reenter execution loop, don't want to try to save a state now if runahead was turned off
  InterruptExecution();
}

void System::UpdateRewindSaveInterval()
{
  if (s_state.rewind_save_states.empty())
  {
    s_state.rewind_save_interval = 0;
    s_state.rewind_save_counter = 0;
    return;
  }

  const float frame_rate = (s_state.video_frame_rate < 1.0f) ? 60.0f : s_state.video_frame_rate;
  s_state.rewind_save_interval =
    std::max(static_cast<u32>(std::ceil(g_settings.rewind_save_frequency * frame_rate)), 1u);
  s_state.rewind_save_counter = std::min(s_state.rewind_save_counter, s_state.rewind_save_interval - 1);
}

u32 System::GetRewindSlotIndex(u32 slot)
{
  // Slots are ordered from oldest to newest, the front slot is the next one to be written.
  const u32 max_count = static_cast<u32>(s_state.rewind_save_states.size());
  DebugAssert(slot < s_state.rewind_save_state_count && s_state.rewind_save_state_count <= max_count);

  const s32 front =
    static_cast<s32>(s_state.rewind_save_state_front) - static_cast<s32>(s_state.rewind_save_state_count);
  const u32 idx = static_cast<u32>((front < 0) ? (front + static_cast<s32>(max_count)) : front) + slot;
  return (idx < max_count) ? idx : (idx - max_count);
}

void System::SaveRewindState()
{
  const u32 max_count = static_cast<u32>(s_state.rewind_save_states.size());
  const u32 slot = s_state.rewind_save_state_front;
  DebugAssert(slot < max_count);

  // The core state is saved here, and VRAM is copied asynchronously on the video thread.
  SaveMemoryState(s_state.rewind_save_states[slot], false);

  RewindSlotMetadata& md = s_state.rewind_slot_metadata[slot];
  md.frame_number = s_state.frame_number;

  // The screenshot gets captured when the frame is submitted. If this frame was not submitted,
  // make sure we do not show a screenshot from the last time this slot was used.
  if (!s_state.rewind_screenshot_requested)
    VideoThread::RunOnThread([slot]() { ClearRewindScreenshot(slot); });
  s_state.rewind_screenshot_requested = false;

  s_state.rewind_save_state_front = (slot + 1) % max_count;
  if (s_state.rewind_save_state_count < max_count)
    s_state.rewind_save_state_count++;

  s_state.rewind_save_counter = s_state.rewind_save_interval - 1;
}

void System::ResaveRewindStateForCurrentFrame()
{
  // Runahead replays frames with updated input, which means any rewind state that was saved for a
  // replayed frame has the old input baked in. So save it again, the screenshot can be left alone.
  const u32 num_slots_to_check = std::min(s_state.rewind_save_state_count, s_state.runahead_frames);
  for (u32 i = 0; i < num_slots_to_check; i++)
  {
    const u32 slot = GetRewindSlotIndex(s_state.rewind_save_state_count - i - 1);
    RewindSlotMetadata& md = s_state.rewind_slot_metadata[slot];
    if (md.frame_number == s_state.frame_number)
    {
      SaveMemoryState(s_state.rewind_save_states[slot], false);
      break;
    }
  }
}

u32 System::GetRewindSlotCount()
{
  return static_cast<u32>(s_state.rewind_save_states.size());
}

u32 System::GetAvailableRewindSlots()
{
  return s_state.rewind_save_state_count;
}

const System::RewindSlotMetadata& System::GetRewindSlotMetadata(u32 slot)
{
  return s_state.rewind_slot_metadata[GetRewindSlotIndex(slot)];
}

void System::LoadRewindSlot(u32 slot)
{
  if (!IsValid())
    return;

  if (Achievements::IsHardcoreModeActive())
  {
    Achievements::ConfirmHardcoreModeDisableAsync(TRANSLATE_SV("Achievements", "Rewinding"), [slot](bool approved) {
      if (approved)
        LoadRewindSlot(slot);
    });
    return;
  }

  if (slot >= s_state.rewind_save_state_count)
  {
    Host::AddIconOSDMessage(OSDMessageType::Error, "RewindError", ICON_EMOJI_NO_ENTRY_SIGN,
                            TRANSLATE_STR("System", "Failed to load rewind state"),
                            fmt::format(TRANSLATE_FS("System", "Invalid rewind slot {}."), slot));
    return;
  }

  LoadMemoryState(s_state.rewind_save_states[GetRewindSlotIndex(slot)], false, true);
  DiscardRewindStatesAfter(slot);
  InterruptExecution();

  if (IsPaused())
    VideoThread::PresentCurrentFrame();
}

void System::DiscardRewindStatesAfter(u32 slot)
{
  // New states will be written after the selected state when emulation resumes.
  s_state.rewind_save_state_front =
    (GetRewindSlotIndex(slot) + 1) % static_cast<u32>(s_state.rewind_save_states.size());
  s_state.rewind_save_state_count = slot + 1;
  s_state.rewind_save_counter = (s_state.rewind_save_interval > 0) ? (s_state.rewind_save_interval - 1) : 0;
  s_state.rewind_screenshot_requested = false;
  s_state.rewinding = false;

  // Runahead states are from the future now.
  ClearRunaheadSaveStates();
  s_state.runahead_replay_pending = false;

  // back in time, need to reset perf counters
  PerformanceCounters::Reset();
}

bool System::IsRewinding()
{
  return s_state.rewinding;
}

bool System::GetRewindProgress(float* seconds_behind, float* max_seconds_behind)
{
  // NOTE: Racey reads, this is called on the video thread. Worst case the overlay is wrong for a single frame.
  if (!s_state.rewinding)
    return false;

  *seconds_behind =
    static_cast<float>(s_state.rewind_start_frame_number - s_state.frame_number) / s_state.video_frame_rate;
  *max_seconds_behind = static_cast<float>(s_state.rewind_start_frame_number - s_state.rewind_oldest_frame_number) /
                        s_state.video_frame_rate;
  return true;
}

void System::SetRewindState(bool enabled)
{
  if (enabled == s_state.rewinding)
    return;

  if (!enabled)
  {
    DiscardRewindStatesAfter(s_state.rewind_current_slot);
    ResetThrottler();
    return;
  }

  if (!IsRunning() || s_state.rewind_save_state_count == 0)
    return;

  // Skip over the newest state if it was only just saved or rewound to, so that repeated taps go further back.
  u32 slot = s_state.rewind_save_state_count - 1;
  const float newest_age =
    static_cast<float>(s_state.frame_number - static_cast<u32>(GetRewindSlotMetadata(slot).frame_number));
  if (slot > 0 &&
      newest_age < std::min(s_state.video_frame_rate, static_cast<float>(s_state.rewind_save_interval) * 0.5f))
  {
    slot--;
  }

  s_state.rewind_current_slot = slot;
  s_state.rewind_position = static_cast<float>(slot);
  s_state.rewind_start_frame_number = s_state.frame_number;
  s_state.rewind_oldest_frame_number = static_cast<u32>(GetRewindSlotMetadata(0).frame_number);
  s_state.rewind_start_time = Timer::GetCurrentValue();
  s_state.rewind_update_time = s_state.rewind_start_time;

  // Load the first state immediately, that way quick taps still rewind.
  LoadMemoryState(s_state.rewind_save_states[GetRewindSlotIndex(slot)], false, true);
  s_state.rewinding = true;
  InterruptExecution();
}

void System::DoRewind()
{
  static constexpr float MAX_SPEED = 8.0f;
  static constexpr float RAMP_TIME = 3.0f;
  static constexpr float MAX_TIME_STEP = 0.1f;

  const Timer::Value current_time = Timer::GetCurrentValue();
  const float held_time = static_cast<float>(Timer::ConvertValueToSeconds(current_time - s_state.rewind_start_time));
  const float time_step = std::min(
    static_cast<float>(Timer::ConvertValueToSeconds(current_time - s_state.rewind_update_time)), MAX_TIME_STEP);
  s_state.rewind_update_time = current_time;

  // Start at the speed the states were saved, or one per second minimum, and speed up the longer the key is held.
  const float base_speed =
    std::max(s_state.video_frame_rate / static_cast<float>(std::max(s_state.rewind_save_interval, 1u)), 1.0f);
  const float speed = base_speed * std::pow(MAX_SPEED, std::min(held_time / RAMP_TIME, 1.0f));
  s_state.rewind_position = std::max(s_state.rewind_position - speed * time_step, 0.0f);

  const u32 slot = static_cast<u32>(std::ceil(s_state.rewind_position));
  if (slot != s_state.rewind_current_slot)
  {
    s_state.rewind_current_slot = slot;
    LoadMemoryState(s_state.rewind_save_states[GetRewindSlotIndex(slot)], false, true);
  }

  VideoThread::PresentCurrentFrame();

  Host::PumpMessagesOnCoreThread();
  Core::IdleUpdate();

  // get back into it straight away if we're no longer rewinding
  if (!s_state.rewinding)
    return;

  // Don't use the throttler, it could be running at a different speed, or not at all when fast forwarding.
  Timer::SleepUntil(current_time + Timer::ConvertSecondsToValue(1.0 / s_state.video_frame_rate), false);
}

void System::AllocateRewindVideoThreadResources()
{
  RewindVideoThreadState& vs = s_rewind_video_state;
  vs.next_download_texture = 0;
  for (RewindScreenshotDownloadTexture& tex : vs.download_textures)
    tex.destination_slot = INVALID_REWIND_SLOT;

  if (!g_gpu_device) [[unlikely]]
    return;

  // Has to match the display pipelines, it gets converted to RGBA8 when reading back.
  const GPUTextureFormat format = VideoPresenter::GetPresentFormat();
  if (GPUTexture::GetImageFormatForTextureFormat(format) == ImageFormat::None)
  {
    ERROR_LOG("Rewind screenshots are not supported with {} format", GPUTexture::GetFormatName(format));
    return;
  }

  Error error;
  if (!g_gpu_device->ResizeTexture(&vs.render_texture, REWIND_SCREENSHOT_WIDTH, REWIND_SCREENSHOT_HEIGHT,
                                   GPUTexture::Type::RenderTarget, format, GPUTexture::Flags::None, false, &error))
  {
    ERROR_LOG("Failed to create rewind screenshot render texture: {}", error.GetDescription());
    return;
  }

  for (RewindScreenshotDownloadTexture& tex : vs.download_textures)
  {
    if (tex.texture)
      continue;

    tex.texture =
      g_gpu_device->CreateDownloadTexture(REWIND_SCREENSHOT_WIDTH, REWIND_SCREENSHOT_HEIGHT, format, &error);
    if (!tex.texture)
    {
      ERROR_LOG("Failed to create rewind screenshot download texture: {}", error.GetDescription());
      return;
    }
  }
}

void System::DestroyRewindVideoThreadResources()
{
  RewindVideoThreadState& vs = s_rewind_video_state;
  for (RewindScreenshotDownloadTexture& tex : vs.download_textures)
  {
    // Drop screenshots that have not been read back.
    if (tex.destination_slot < s_state.rewind_slot_metadata.size())
    {
      RewindSlotMetadata& md = s_state.rewind_slot_metadata[tex.destination_slot];
      md.screenshot_width = 0;
      md.screenshot_height = 0;
    }

    tex.texture.reset();
    tex.destination_slot = INVALID_REWIND_SLOT;
  }

  if (g_gpu_device)
    g_gpu_device->RecycleTexture(std::move(vs.render_texture));
  else
    vs.render_texture.reset();

  vs.next_download_texture = 0;
}

void System::ClearRewindScreenshot(u32 slot)
{
  DebugAssert(VideoThread::IsOnThread());

  for (RewindScreenshotDownloadTexture& tex : s_rewind_video_state.download_textures)
  {
    if (tex.destination_slot == slot)
      tex.destination_slot = INVALID_REWIND_SLOT;
  }

  if (slot < s_state.rewind_slot_metadata.size())
  {
    RewindSlotMetadata& md = s_state.rewind_slot_metadata[slot];
    md.screenshot_width = 0;
    md.screenshot_height = 0;
  }
}

void System::SaveRewindScreenshot(u32 slot)
{
  DebugAssert(VideoThread::IsOnThread());

  if (slot >= s_state.rewind_slot_metadata.size()) [[unlikely]]
    return;

  // Leave empty if there is no display texture. Also drops any pending screenshot from a previous use of this slot.
  RewindVideoThreadState& vs = s_rewind_video_state;
  ClearRewindScreenshot(slot);
  if (!vs.render_texture || !VideoPresenter::HasDisplayTexture())
    return;

  RewindScreenshotDownloadTexture& tex = vs.download_textures[vs.next_download_texture];
  if (!tex.texture) [[unlikely]]
    return;

  const GSVector2i target_size(REWIND_SCREENSHOT_WIDTH, REWIND_SCREENSHOT_HEIGHT);
  GSVector4i source_rect, display_rect, draw_rect;
  VideoPresenter::CalculateDrawRect(target_size, true, VideoPresenter::IsUsingIntegerScaling(),
                                    !g_gpu_settings.gpu_show_vram, true, &source_rect, &display_rect, &draw_rect);

  // Crop the borders off when copying. Don't render at the cropped size, it would be fitted a second time, and rounding
  // can leave a black line at the edge.
  const GSVector2i screenshot_size = display_rect.rsize();
  if (screenshot_size.x <= 0 || screenshot_size.y <= 0 ||
      screenshot_size.x > static_cast<s32>(REWIND_SCREENSHOT_WIDTH) ||
      screenshot_size.y > static_cast<s32>(REWIND_SCREENSHOT_HEIGHT))
  {
    return;
  }

  DEBUG_LOG("Rendering {}x{} rewind screenshot for slot {}", screenshot_size.x, screenshot_size.y, slot);
  if (VideoPresenter::RenderDisplay(vs.render_texture.get(), target_size, target_size, WindowInfoPrerotation::Identity,
                                    false, true) != GPUPresentResult::OK)
  {
    ERROR_LOG("Failed to render rewind screenshot");
    return;
  }

  // The readback is deferred until the download texture is needed again, or the screenshots are requested.
  vs.next_download_texture = static_cast<u8>((vs.next_download_texture + 1) % vs.download_textures.size());
  if (tex.destination_slot != INVALID_REWIND_SLOT)
    FlushRewindScreenshot(tex);

  RewindSlotMetadata& md = s_state.rewind_slot_metadata[slot];
  md.screenshot_width = static_cast<u16>(screenshot_size.x);
  md.screenshot_height = static_cast<u16>(screenshot_size.y);
  const GSVector4i copy_rect =
    g_gpu_device->UsesLowerLeftOrigin() ? GPUDevice::FlipToLowerLeft(display_rect, target_size.y) : display_rect;
  tex.texture->CopyFromTexture(0, 0, vs.render_texture.get(), copy_rect.x, copy_rect.y, screenshot_size.x,
                               screenshot_size.y, 0, 0);
  tex.destination_slot = slot;
}

void System::FlushRewindScreenshot(RewindScreenshotDownloadTexture& tex)
{
  const u32 slot = std::exchange(tex.destination_slot, INVALID_REWIND_SLOT);
  if (slot >= s_state.rewind_slot_metadata.size()) [[unlikely]]
    return;

  RewindSlotMetadata& md = s_state.rewind_slot_metadata[slot];
  DEBUG_LOG("Flushing rewind screenshot for slot {} ({}x{})", slot, md.screenshot_width, md.screenshot_height);

  if (tex.texture->NeedsFlush())
    tex.texture->Flush();

  if (!tex.texture->Map(0, 0, md.screenshot_width, md.screenshot_height) ||
      !Image::ConvertToRGBA8(md.screenshot_data.data(), md.screenshot_width * sizeof(u32), tex.texture->GetMapPointer(),
                             tex.texture->GetMapPitch(), md.screenshot_width, md.screenshot_height,
                             GPUTexture::GetImageFormatForTextureFormat(tex.texture->GetFormat())))
  {
    ERROR_LOG("Failed to read pixels from rewind screenshot download texture");
    md.screenshot_width = 0;
    md.screenshot_height = 0;
    return;
  }

  if (g_gpu_device->UsesLowerLeftOrigin())
  {
    Image::FlipY(md.screenshot_data.data(), md.screenshot_width * sizeof(u32), md.screenshot_width,
                 md.screenshot_height, ImageFormat::RGBA8);
  }
}

void System::FlushRewindScreenshots()
{
  DebugAssert(VideoThread::IsOnThread());

  for (RewindScreenshotDownloadTexture& tex : s_rewind_video_state.download_textures)
  {
    if (tex.destination_slot != INVALID_REWIND_SLOT)
      FlushRewindScreenshot(tex);
  }
}

bool System::IsRunaheadActive()
{
  return (s_state.runahead_frames > 0);
}

bool System::DoRunahead()
{
#ifdef PROFILE_MEMORY_SAVE_STATES
  static Timer replay_timer;
#endif

  if (s_state.runahead_replay_pending)
  {
#ifdef PROFILE_MEMORY_SAVE_STATES
    DEBUG_LOG("runahead starting at frame {}", s_state.frame_number);
    replay_timer.Reset();
#endif

    // we need to replay and catch up - load the state,
    s_state.runahead_replay_pending = false;
    if (s_state.runahead_save_state_count == 0)
      return false;

    LoadMemoryState(GetFirstRunaheadSaveState(), true, false);

    // figure out how many frames we need to run to catch up
    s_state.runahead_replay_frames = s_state.runahead_save_state_count;

    // and throw away all the states, forcing us to catch up below
    ClearRunaheadSaveStates();

    // run the frames with no audio
    SPU::SetAudioOutputMuted(true);

#ifdef PROFILE_MEMORY_SAVE_STATES
    VERBOSE_LOG("Rewound to frame {}, took {:.2f} ms", s_state.frame_number, replay_timer.GetTimeMilliseconds());
#endif

    // we don't want to save the frame we just loaded. but we are "one frame ahead", because the frame we just tossed
    // was never saved, so return but don't decrement the counter
    InterruptExecution();
    CheckForAndExitExecution();
    return true;
  }
  else if (s_state.runahead_replay_frames == 0)
  {
    return false;
  }

  s_state.runahead_replay_frames--;
  if (s_state.runahead_replay_frames > 0)
  {
    // keep running ahead
    SaveMemoryState(AllocateRunaheadSaveState(), true);
    if (s_state.rewind_save_interval > 0)
      ResaveRewindStateForCurrentFrame();

    return true;
  }

#ifdef PROFILE_MEMORY_SAVE_STATES
  VERBOSE_LOG("Running {} frames to catch up took {:.2f} ms", s_state.runahead_frames,
              replay_timer.GetTimeMilliseconds());
#endif

  // we're all caught up. this frame gets saved in DoMemoryStates().
  SPU::SetAudioOutputMuted(s_state.loading_fast_forward);

#ifdef PROFILE_MEMORY_SAVE_STATES
  DEV_LOG("runahead ending at frame {}, took {:.2f} ms", s_state.frame_number, replay_timer.GetTimeMilliseconds());
#endif

  return false;
}

void System::SetRunaheadReplayFlag(bool is_analog_input)
{
  if (s_state.runahead_frames == 0 || s_state.runahead_save_state_count == 0)
    return;

  if (is_analog_input && !g_settings.runahead_for_analog_input)
    return;

#ifdef PROFILE_MEMORY_SAVE_STATES
  DEV_LOG("Runahead rewind pending...");
#endif

  s_state.runahead_replay_pending = true;
}

void System::ShutdownSystem(bool save_resume_state)
{
  if (!IsValid())
    return;

  if (save_resume_state)
  {
    Error error;
    if (!SaveResumeState(&error))
    {
      Host::ReportErrorAsync(
        TRANSLATE_SV("System", "Error"),
        fmt::format(TRANSLATE_FS("System", "Failed to save resume state: {}"), error.GetDescription()));
    }
  }

  Host::OnSystemStopping();
  s_state.state = State::Stopping;
  if (!s_state.system_executing)
    DestroySystem();
}

bool System::CanUndoLoadState()
{
  return s_state.undo_load_state.has_value();
}

std::optional<ExtendedSaveStateInfo> System::GetUndoSaveStateInfo()
{
  std::optional<ExtendedSaveStateInfo> ssi;
  if (s_state.undo_load_state.has_value())
  {
    ssi.emplace();
    ssi->title = s_state.undo_load_state->title;
    ssi->serial = s_state.undo_load_state->serial;
    ssi->media_path = s_state.undo_load_state->media_path;
    ssi->exe_override = s_state.undo_load_state->exe_override;
    ssi->screenshot = s_state.undo_load_state->screenshot;
    ssi->timestamp = s_state.undo_load_state->timestamp;
  }

  return ssi;
}

void System::UndoLoadState()
{
  if (!IsValid() || !s_state.undo_load_state.has_value())
    return;

  if (Achievements::IsHardcoreModeActive())
  {
    Achievements::ConfirmHardcoreModeDisableAsync(TRANSLATE_SV("System", "Undo load state"), [](bool result) {
      if (result)
        Host::RunOnCoreThread(&System::UndoLoadState);
    });
    return;
  }

  std::string osd_key = "UndoLoadState";
  std::string osd_title = TRANSLATE_STR("System", "Undo Load State");

  Error error;
  if (!LoadStateFromBuffer(s_state.undo_load_state.value(), &error, IsPaused()))
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Error, std::move(osd_key), ICON_EMOJI_WARNING, std::move(osd_title),
      fmt::format(TRANSLATE_FS("System", "Failed to load undo state, restarting game.\n{}"), error.GetDescription()));
    s_state.undo_load_state.reset();
    Host::OnSystemUndoStateAvailabilityChanged(false, 0);
    ResetSystem();
    return;
  }

  INFO_LOG("Loaded undo save state.");

  Host::AddIconOSDMessage(OSDMessageType::Info, std::move(osd_key), ICON_FA_ARROW_ROTATE_LEFT, std::move(osd_title),
                          fmt::format(TRANSLATE_FS("System", "Loaded undo save state created {}."),
                                      Host::FormatRelativeDateTime(s_state.undo_load_state->timestamp, false, false)));

  s_state.undo_load_state.reset();
  Host::OnSystemUndoStateAvailabilityChanged(false, 0);
}

bool System::SaveUndoLoadState()
{
  if (!s_state.undo_load_state.has_value())
    s_state.undo_load_state.emplace();

  Error error;
  if (!SaveStateToBuffer(&s_state.undo_load_state.value(), &error))
  {
    Host::AddOSDMessage(
      OSDMessageType::Error,
      fmt::format(TRANSLATE_FS("OSDMessage", "Failed to save undo load state:\n{}"), error.GetDescription()));
    s_state.undo_load_state.reset();
    Host::OnSystemUndoStateAvailabilityChanged(false, 0);
    return false;
  }

  INFO_LOG("Saved undo load state: {} bytes", s_state.undo_load_state->state_size);
  s_state.undo_load_state->timestamp = std::time(nullptr);
  Host::OnSystemUndoStateAvailabilityChanged(true, static_cast<u64>(s_state.undo_load_state->timestamp));
  return true;
}

bool System::IsRunningAtNonStandardSpeed()
{
  if (!IsValid())
    return false;

  return (s_state.target_speed != 1.0f && !s_state.syncing_to_host);
}

bool System::IsFastForwardingBoot()
{
  return (g_settings.bios_fast_forward_boot && s_state.internal_frame_number == 0 &&
          s_state.boot_mode == BootMode::FastBoot);
}

u8 System::GetAudioOutputVolume()
{
  return (g_settings.audio_output_muted ||
          (g_settings.mute_on_focus_loss && InputManager::IsApplicationInBackground())) ?
           0 :
           (((s_state.target_speed == 0.0 || s_state.target_speed > 1.0f) && !s_state.syncing_to_host) ?
              g_settings.audio_fast_forward_volume :
              g_settings.audio_output_volume);
}

void System::UpdateVolume()
{
  if (!IsValid())
    return;

  SPU::GetOutputStream().SetOutputVolume(GetAudioOutputVolume());
}

std::string System::GetNewCapturePath(const std::string& directory, const std::string_view title,
                                      CaptureFileNameFormat format, std::string_view extension)
{
  // don't calculate if unnecessary
  std::string sanitized_title;
  if (!title.empty() &&
      (format == CaptureFileNameFormat::TitleAndTimestamp || format >= CaptureFileNameFormat::TimestampInFolder))
  {
    sanitized_title = Path::SanitizeFileName(title);
  }

  std::string path;
  if (format >= CaptureFileNameFormat::TimestampInFolder && !sanitized_title.empty())
  {
    path = Path::Combine(directory, sanitized_title);

    if (Error error; !FileSystem::EnsureDirectoryExists(path.c_str(), false, &error)) [[unlikely]]
    {
      WARNING_LOG("Failed to create capture subdirectory '{}': {}", path, error.GetDescription());
      path = directory;
    }
  }
  else
  {
    path = directory;
  }

  path += FS_OSPATH_SEPARATOR_CHARACTER;

  if ((format == CaptureFileNameFormat::TitleAndTimestamp ||
       format == CaptureFileNameFormat::TitleAndTimestampInFolder) &&
      !sanitized_title.empty())
  {
    path += sanitized_title;
    path += ' ';
  }

  fmt::format_to(std::back_inserter(path), "{:%Y-%m-%d-%H-%M-%S}",
                 Common::LocalTime(std::time(nullptr)).value_or(std::tm{}));

  if (!extension.empty())
  {
    path += '.';
    path += extension;
  }

  // handle quick screenshots to the same filename
  u32 next_suffix = 1;
  while (FileSystem::FileExists(path.c_str()))
  {
    // remove and re-add the extension
    if (!extension.empty())
      path.erase(path.rfind('.'));

    // and the suffix if this isn't the first
    if (next_suffix > 1)
      path.erase(path.rfind(' '));

    if (!extension.empty())
      fmt::format_to(std::back_inserter(path), " ({}).{}", next_suffix, extension);
    else
      fmt::format_to(std::back_inserter(path), " ({})", next_suffix);

    next_suffix++;
  }

  return path;
}

std::string System::GetNewMediaCapturePath(const std::string_view title, const std::string_view container)
{
  const CaptureFileNameFormat format =
    Settings::ParseCaptureFileNameFormat(
      Core::GetBaseTinyStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "FilenameFormat"))
      .value_or(Settings::DEFAULT_MEDIA_CAPTURE_FILENAME_FORMAT);

  return GetNewCapturePath(EmuFolders::Videos, title, format, container);
}

MediaCaptureBackend System::GetConfiguredMediaCaptureBackend()
{
  return MediaCapture::ParseBackendName(
           Core::GetStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "Backend").c_str())
    .value_or(Settings::DEFAULT_MEDIA_CAPTURE_BACKEND);
}

std::string System::GetConfiguredMediaCaptureContainerForMode(MediaCaptureMode mode)
{
  if (mode == MediaCaptureMode::AudioOnly)
  {
    return Core::GetStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "AudioContainer",
                                       Settings::DEFAULT_MEDIA_CAPTURE_AUDIO_CONTAINER);
  }
  else
  {
    return Core::GetStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoContainer",
                                       Settings::DEFAULT_MEDIA_CAPTURE_VIDEO_CONTAINER);
  }
}

void System::SaveScreenshot(std::string path /* =  */, ScreenshotSavedCallback callback /* = nullptr */,
                            void* callback_data /* = nullptr */)
{
  if (!IsValid())
    return;

  if (path.empty())
  {
    path = GetNewCapturePath(EmuFolders::Screenshots, s_state.running_game_title,
                             g_settings.display_screenshot_filename_format,
                             Settings::GetDisplayScreenshotFormatExtension(g_settings.display_screenshot_format));
  }

  GPUBackend::RenderScreenshotToFile(path, g_settings.display_screenshot_mode, g_settings.display_screenshot_quality,
                                     true, callback, callback_data);
}

bool System::StartRecordingGPUDump(const char* path /*= nullptr*/, u32 num_frames /*= 0*/)
{
  if (!IsValid() || IsReplayingGPUDump())
    return false;

  std::string auto_path;
  if (!path)
  {
    path = (auto_path = GetNewCapturePath(EmuFolders::Screenshots, s_state.running_game_title,
                                          g_settings.display_screenshot_filename_format, "psxgpu"))
             .c_str();
  }

  return GPU::StartRecordingGPUDump(path, num_frames);
}

void System::StopRecordingGPUDump()
{
  if (!IsValid())
    return;

  GPU::StopRecordingGPUDump();
}

static std::string_view GetCaptureTypeForMessage(bool capture_video, bool capture_audio)
{
  return capture_video ? (capture_audio ? TRANSLATE_SV("System", "capturing audio and video") :
                                          TRANSLATE_SV("System", "capturing video")) :
                         TRANSLATE_SV("System", "capturing audio");
}

MediaCapture* System::GetMediaCapture()
{
  return s_state.media_capture.get();
}

bool System::StartMediaCapture(MediaCaptureMode mode, std::string path)
{
  // Auto size is more complex.
  const bool capture_video = (mode == MediaCaptureMode::AudioAndVideo || mode == MediaCaptureMode::VideoOnly);
  if (capture_video && Core::GetBoolSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoAutoSize", false))
  {
    // need to query this on the GPU thread
    VideoThread::RunOnThread(
      [path = std::move(path), mode, screenshot_mode = g_settings.display_screenshot_mode]() mutable {
        GPUBackend* const backend = VideoThread::GetGPUBackend();
        if (!backend) [[unlikely]]
          return;

        // Prefer aligning for non-window size.
        const GSVector2i video_size = VideoPresenter::CalculateScreenshotSize(screenshot_mode);
        u32 video_width = static_cast<u32>(video_size.x);
        u32 video_height = static_cast<u32>(video_size.y);
        MediaCapture::AdjustVideoSize(&video_width, &video_height);

        // fire back to the CPU thread to actually start the capture
        Host::RunOnCoreThread([path = std::move(path), mode, video_width, video_height]() mutable {
          StartMediaCapture(mode, std::move(path), video_width, video_height);
        });
      });
    return true;
  }

  u32 video_width = Core::GetUIntSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoWidth",
                                              Settings::DEFAULT_MEDIA_CAPTURE_VIDEO_WIDTH);
  u32 video_height = Core::GetUIntSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoHeight",
                                               Settings::DEFAULT_MEDIA_CAPTURE_VIDEO_HEIGHT);
  MediaCapture::AdjustVideoSize(&video_width, &video_height);

  return StartMediaCapture(mode, std::move(path), video_width, video_height);
}

bool System::StartMediaCapture(MediaCaptureMode mode, std::string path, u32 video_width, u32 video_height)
{
  if (!IsValid())
    return false;

  if (s_state.media_capture)
    StopMediaCapture();

  const WindowInfo& main_window_info = VideoThread::GetRenderWindowInfo();
  const GPUTextureFormat capture_format =
    main_window_info.IsSurfaceless() ? GPUTextureFormat::RGBA8 : main_window_info.surface_format;

  // TODO: Render anamorphic capture instead?
  constexpr float aspect = 1.0f;

  if (path.empty())
    path = GetNewMediaCapturePath(s_state.running_game_title, GetConfiguredMediaCaptureContainerForMode(mode));

  const MediaCaptureBackend backend = GetConfiguredMediaCaptureBackend();

  Error error;
  s_state.media_capture = MediaCapture::Create(backend, &error);
  if (!s_state.media_capture ||
      !s_state.media_capture->BeginCapture(
        mode, s_state.video_frame_rate, aspect, video_width, video_height, capture_format, SPU::SAMPLE_RATE,
        std::move(path), Core::GetSmallStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoCodec"),
        Core::GetUIntSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoBitrate",
                                  Settings::DEFAULT_MEDIA_CAPTURE_VIDEO_BITRATE),
        Core::GetBoolSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoCodecUseArgs", false) ?
          Core::GetStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "VideoCodecArgs") :
          std::string(),
        Core::GetSmallStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "AudioCodec"),
        Core::GetUIntSettingValue(MediaCapture::CONFIG_SECTION_NAME, "AudioBitrate",
                                  Settings::DEFAULT_MEDIA_CAPTURE_AUDIO_BITRATE),
        Core::GetBoolSettingValue(MediaCapture::CONFIG_SECTION_NAME, "AudioCodecUseArgs", false) ?
          Core::GetStringSettingValue(MediaCapture::CONFIG_SECTION_NAME, "AudioCodecArgs") :
          std::string(),
        &error))
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Error, "MediaCapture", ICON_FA_TRIANGLE_EXCLAMATION,
      fmt::format(TRANSLATE_FS("System", "Failed to create media capture: {0}"), error.GetDescription()));
    s_state.media_capture.reset();
    Host::OnMediaCaptureStopped();
    return false;
  }

  Host::AddIconOSDMessage(OSDMessageType::Info, fmt::format("MediaCapture_{}", s_state.media_capture->GetPath()),
                          ICON_FA_CAMERA,
                          fmt::format(TRANSLATE_FS("System", "Starting {0} to '{1}'."),
                                      GetCaptureTypeForMessage(s_state.media_capture->IsCapturingVideo(),
                                                               s_state.media_capture->IsCapturingAudio()),
                                      Path::GetFileName(s_state.media_capture->GetPath())));

  SPU::OnMediaCaptureStarted(s_state.media_capture.get());
  Host::OnMediaCaptureStarted(mode);
  return true;
}

void System::StopMediaCapture()
{
  if (!s_state.media_capture)
    return;

  SPU::OnMediaCaptureStopped();

  if (s_state.media_capture->IsCapturingVideo())
  {
    // If we're capturing video, we need to finish the capture on the GPU thread.
    // This is because it owns texture objects, and OpenGL is not thread-safe.
    VideoThread::RunOnThread(
      [cap = s_state.media_capture.release()]() mutable { StopMediaCapture(std::unique_ptr<MediaCapture>(cap)); });
  }
  else
  {
    // Otherwise, we can do it on the CPU thread.
    StopMediaCapture(std::move(s_state.media_capture));
  }

  Host::OnMediaCaptureStopped();
}

void System::StopMediaCapture(std::unique_ptr<MediaCapture> cap)
{
  const bool was_capturing_audio = cap->IsCapturingAudio();
  const bool was_capturing_video = cap->IsCapturingVideo();

  Error error;
  std::string osd_key = fmt::format("MediaCapture_{}", cap->GetPath());
  if (cap->EndCapture(&error))
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, std::move(osd_key), ICON_FA_CAMERA,
                            fmt::format(TRANSLATE_FS("System", "Stopped {0} to '{1}'."),
                                        GetCaptureTypeForMessage(was_capturing_video, was_capturing_audio),
                                        Path::GetFileName(cap->GetPath())));
  }
  else
  {
    Host::AddIconOSDMessage(OSDMessageType::Error, std::move(osd_key), ICON_FA_TRIANGLE_EXCLAMATION,
                            fmt::format(TRANSLATE_FS("System", "Stopped {0}: {1}."),
                                        GetCaptureTypeForMessage(was_capturing_video, was_capturing_audio),
                                        error.GetDescription()));
  }
}

std::string System::GetGameSaveStatePath(std::string_view serial, s32 slot)
{
  if (slot < 0)
    return Path::Combine(EmuFolders::SaveStates, fmt::format("{}_resume.sav", serial));
  else
    return Path::Combine(EmuFolders::SaveStates, fmt::format("{}_{}.sav", serial, slot));
}

std::string System::GetGlobalSaveStatePath(s32 slot)
{
  if (slot < 0)
    return Path::Combine(EmuFolders::SaveStates, "resume.sav");
  else
    return Path::Combine(EmuFolders::SaveStates, fmt::format("savestate_{}.sav", slot));
}

std::vector<SaveStateInfo> System::GetAvailableSaveStates(std::string_view serial)
{
  std::vector<SaveStateInfo> si;
  std::string path;

  auto add_path = [&si](std::string path, s32 slot, bool global) {
    FILESYSTEM_STAT_DATA sd;
    if (!FileSystem::StatFile(path.c_str(), &sd))
      return;

    si.push_back(SaveStateInfo{std::move(path), sd.ModificationTime, static_cast<s32>(slot), global});
  };

  FlushSaveStates();

  if (!serial.empty())
  {
    add_path(GetGameSaveStatePath(serial, -1), -1, false);
    for (s32 i = 1; i <= PER_GAME_SAVE_STATE_SLOTS; i++)
      add_path(GetGameSaveStatePath(serial, i), i, false);
  }

  for (s32 i = 1; i <= GLOBAL_SAVE_STATE_SLOTS; i++)
    add_path(GetGlobalSaveStatePath(i), i, true);

  return si;
}

std::optional<SaveStateInfo> System::GetSaveStateInfo(std::string_view serial, s32 slot)
{
  const bool global = serial.empty();
  std::string path = global ? GetGlobalSaveStatePath(slot) : GetGameSaveStatePath(serial, slot);

  FlushSaveStates();

  FILESYSTEM_STAT_DATA sd;
  if (!FileSystem::StatFile(path.c_str(), &sd))
    return std::nullopt;

  return SaveStateInfo{std::move(path), sd.ModificationTime, slot, global};
}

std::optional<ExtendedSaveStateInfo> System::GetExtendedSaveStateInfo(const char* path, Error* error,
                                                                      bool* out_exists /*= nullptr*/)
{
  std::optional<ExtendedSaveStateInfo> ssi;

  FlushSaveStates();

  const auto fp = FileSystem::OpenManagedCFile(path, "rb", error);
  if (out_exists)
    *out_exists = static_cast<bool>(fp);
  if (fp)
  {
    SaveStateBuffer buffer;
    if (LoadStateBufferFromFile(&buffer, fp.get(), error, true, true, true, false)) [[likely]]
    {
      ssi.emplace();
      ssi->title = std::move(buffer.title);
      ssi->serial = std::move(buffer.serial);
      ssi->media_path = std::move(buffer.media_path);
      ssi->exe_override = std::move(buffer.exe_override);
      ssi->screenshot = std::move(buffer.screenshot);

      FILESYSTEM_STAT_DATA sd;
      ssi->timestamp = FileSystem::StatFile(fp.get(), &sd) ? sd.ModificationTime : 0;
    }
  }

  return ssi;
}

void System::DeleteSaveStates(std::string_view serial, bool resume)
{
  const std::vector<SaveStateInfo> states(GetAvailableSaveStates(serial));
  for (const SaveStateInfo& si : states)
  {
    if (si.global || (!resume && si.slot < 0))
      continue;

    INFO_LOG("Removing save state '{}'", Path::GetFileName(si.path));

    Error error;
    if (!FileSystem::DeleteFile(si.path.c_str(), &error)) [[unlikely]]
      ERROR_LOG("Failed to delete save state file '{}': {}", Path::GetFileName(si.path), error.GetDescription());
  }
}

std::string System::GetGameMemoryCardPath(std::string_view custom_title, std::string_view serial, std::string_view path,
                                          u32 slot, MemoryCardType* out_type /* = nullptr */)
{
  const char* section = Settings::MEMORY_CARDS_SECTION_NAME;
  const TinyString type_key = TinyString::from_format("Card{}Type", slot + 1);
  const MemoryCardType default_type =
    (slot == 0) ? Settings::DEFAULT_MEMORY_CARD_1_TYPE : Settings::DEFAULT_MEMORY_CARD_2_TYPE;
  const MemoryCardType global_type =
    Settings::ParseMemoryCardTypeName(
      Core::GetBaseTinyStringSettingValue(section, type_key, Settings::GetMemoryCardTypeName(default_type)))
      .value_or(default_type);

  MemoryCardType type = global_type;
  std::optional<INISettingsInterface> ini;
  if (!serial.empty())
  {
    if (!GetGameSettingsInterface(&ini.emplace(), GameDatabase::GetEntryForSerial(serial), serial, true))
    {
      ini.reset();
    }
    else if (ini->ContainsValue(section, type_key))
    {
      type = Settings::ParseMemoryCardTypeName(
               ini->GetStringViewValue(section, type_key, Settings::GetMemoryCardTypeName(global_type)))
               .value_or(global_type);
    }
  }
  else if (type == MemoryCardType::PerGame)
  {
    // always shared without serial
    type = MemoryCardType::Shared;
  }

  if (out_type)
    *out_type = type;

  std::string ret;
  switch (type)
  {
    case MemoryCardType::None:
      break;

    case MemoryCardType::Shared:
    {
      const TinyString path_key = TinyString::from_format("Card{}Path", slot + 1);
      std::string global_path =
        Core::GetBaseStringSettingValue(section, path_key, Settings::GetDefaultSharedMemoryCardName(slot + 1));
      if (ini.has_value() && ini->ContainsValue(section, path_key))
        ret = ini->GetStringValue(section, path_key, global_path.c_str());
      else
        ret = std::move(global_path);

      if (!Path::IsAbsolute(ret))
        ret = Path::Combine(EmuFolders::MemoryCards, ret);
    }
    break;

    case MemoryCardType::PerGame:
      ret = g_settings.GetGameMemoryCardPath(serial, slot);
      break;

    case MemoryCardType::PerGameTitle:
    {
      const GameDatabase::Entry* entry = GameDatabase::GetEntryForSerial(serial);
      const std::string_view game_title = (!custom_title.empty() || !entry) ? custom_title : entry->GetSaveTitle();

      // Multi-disc game - use disc set name.
      if (entry && entry->disc_set)
        ret = g_settings.GetGameMemoryCardPath(Path::SanitizeFileName(entry->disc_set->GetSaveTitle()), slot);

      // But prefer a disc-specific card if one already exists.
      std::string disc_card_path = g_settings.GetGameMemoryCardPath(Path::SanitizeFileName(game_title), slot);
      if (disc_card_path != ret)
      {
        const bool global_use_playlist_title = Core::GetBaseBoolSettingValue(section, "UsePlaylistTitle", true);
        const bool use_playlist_title = ini.has_value() ?
                                          ini->GetBoolValue(section, "UsePlaylistTitle", global_use_playlist_title) :
                                          global_use_playlist_title;
        if (ret.empty() || !use_playlist_title || FileSystem::FileExists(disc_card_path.c_str()))
          ret = std::move(disc_card_path);
      }
    }
    break;

    case MemoryCardType::PerGameFileTitle:
    {
      ret = g_settings.GetGameMemoryCardPath(Path::SanitizeFileName(Path::GetFileTitle(path)), slot);
    }
    break;
    default:
      break;
  }

  return ret;
}

std::string System::GetMemoryCardPathForSlot(u32 slot, MemoryCardType type)
{
  std::string ret;
  std::string message_key = fmt::format("MemoryCard{}SharedWarning", slot);

  static constexpr auto get_message_title = [](u32 slot) {
    return fmt::format(TRANSLATE_FS("System", "Memory Card Slot {}"), slot + 1);
  };
  static constexpr auto get_shared_card_message = []() {
    return TRANSLATE_STR("System", "Cannot use per-game memory card without a disc.\nUsing shared card instead.");
  };

  switch (type)
  {
    case MemoryCardType::PerGame:
    {
      if (s_state.running_game_serial.empty())
      {
        Host::AddIconOSDMessage(OSDMessageType::Info, std::move(message_key), ICON_PF_MEMORY_CARD,
                                get_message_title(slot), get_shared_card_message());
        ret = g_settings.GetSharedMemoryCardPath(slot);
      }
      else
      {
        Host::RemoveKeyedOSDMessage(std::move(message_key));
        ret = g_settings.GetGameMemoryCardPath(s_state.running_game_serial, slot);
      }
    }
    break;

    case MemoryCardType::PerGameTitle:
    {
      // Title is the BIOS version when there's no media, or a placeholder for unknown physical discs, which shouldn't
      // get their own card.
      if (s_state.running_game_title.empty() ||
          (!s_state.running_game_entry && !s_state.running_game_custom_title &&
           (s_state.running_game_path.empty() || CDImage::IsDeviceName(s_state.running_game_path.c_str()))))
      {
        Host::AddIconOSDMessage(OSDMessageType::Info, std::move(message_key), ICON_PF_MEMORY_CARD,
                                get_message_title(slot), get_shared_card_message());
        ret = g_settings.GetSharedMemoryCardPath(slot);
      }
      else
      {
        const std::string_view game_title = (s_state.running_game_custom_title || !s_state.running_game_entry) ?
                                              std::string_view(s_state.running_game_title) :
                                              s_state.running_game_entry->GetSaveTitle();
        std::string card_path;

        // Multi-disc game - use disc set name.
        if (s_state.running_game_entry && s_state.running_game_entry->disc_set)
        {
          card_path = g_settings.GetGameMemoryCardPath(
            Path::SanitizeFileName(s_state.running_game_entry->disc_set->GetSaveTitle()), slot);
        }

        // But prefer a disc-specific card if one already exists.
        std::string disc_card_path = g_settings.GetGameMemoryCardPath(Path::SanitizeFileName(game_title), slot);
        if (disc_card_path != card_path)
        {
          if (card_path.empty() || !g_settings.memory_card_use_playlist_title ||
              FileSystem::FileExists(disc_card_path.c_str()))
          {
            if (g_settings.memory_card_use_playlist_title && !card_path.empty())
            {
              Host::AddIconOSDMessage(
                OSDMessageType::Info, fmt::format("DiscSpecificMC{}", slot), ICON_PF_MEMORY_CARD,
                get_message_title(slot),
                fmt::format(TRANSLATE_FS("System", "Using disc-specific memory card '{}' instead of per-game card."),
                            Path::GetFileName(disc_card_path)));
            }

            card_path = std::move(disc_card_path);
          }
        }

        Host::RemoveKeyedOSDMessage(std::move(message_key));
        ret = card_path;
      }
    }
    break;

    case MemoryCardType::PerGameFileTitle:
    {
      const std::string_view file_title(Path::GetFileTitle(s_state.running_game_path));
      if (file_title.empty())
      {
        Host::AddIconOSDMessage(OSDMessageType::Info, std::move(message_key), ICON_PF_MEMORY_CARD,
                                get_message_title(slot), get_shared_card_message());
        ret = g_settings.GetSharedMemoryCardPath(slot);
      }
      else
      {
        Host::RemoveKeyedOSDMessage(std::move(message_key));
        ret = g_settings.GetGameMemoryCardPath(Path::SanitizeFileName(file_title).c_str(), slot);
      }
    }
    break;

    case MemoryCardType::Shared:
    {
      Host::RemoveKeyedOSDMessage(std::move(message_key));
      ret = g_settings.GetSharedMemoryCardPath(slot);
    }
    break;

    case MemoryCardType::NonPersistent:
    {
      Host::RemoveKeyedOSDMessage(std::move(message_key));
    }
    break;

    case MemoryCardType::None:
    default:
    {
      Host::RemoveKeyedOSDMessage(std::move(message_key));
    }
    break;
  }

  return ret;
}

std::string System::GetMostRecentResumeSaveStatePath()
{
  FlushSaveStates();

  std::vector<FILESYSTEM_FIND_DATA> files;
  if (!FileSystem::FindFiles(EmuFolders::SaveStates.c_str(), "*resume.sav", FILESYSTEM_FIND_FILES, &files) ||
      files.empty())
  {
    return {};
  }

  FILESYSTEM_FIND_DATA* most_recent = &files[0];
  for (FILESYSTEM_FIND_DATA& file : files)
  {
    if (file.ModificationTime > most_recent->ModificationTime)
      most_recent = &file;
  }

  return std::move(most_recent->FileName);
}

void System::StartLinkCableSession(SIOLinkMode mode, std::string address /* = {} */, u16 port /* = 0 */)
{
  if (!IsValid())
    return;

  // Disconnect first, otherwise retrying with the same address wouldn't do anything.
  StopLinkCableSession();

  s_state.link_cable_session_mode = mode;
  s_state.link_cable_session_address = std::move(address);
  s_state.link_cable_session_port = port;
  ApplySettings(false);

  // Don't leave runahead and rewind disabled if it couldn't be started.
  if (!SIO::IsLinkCableActive())
    StopLinkCableSession();
}

void System::StopLinkCableSession()
{
  if (s_state.link_cable_session_mode == SIOLinkMode::OnDemand)
    return;

  s_state.link_cable_session_mode = SIOLinkMode::OnDemand;
  s_state.link_cable_session_address = {};
  s_state.link_cable_session_port = 0;
  ApplySettings(false);
}

void System::ToggleWidescreen()
{
  g_settings.gpu_widescreen_hack = !g_settings.gpu_widescreen_hack;

  const DisplayAspectRatio user_ratio =
    Settings::ParseDisplayAspectRatio(Core::GetStringSettingValue(Settings::DISPLAY_SECTION_NAME, "AspectRatio"))
      .value_or(Settings::DEFAULT_DISPLAY_ASPECT_RATIO);

  if (user_ratio == DisplayAspectRatio::Auto() || user_ratio == DisplayAspectRatio::PAR1_1() ||
      user_ratio == DisplayAspectRatio{4, 3})
  {
    g_settings.display_aspect_ratio = g_settings.gpu_widescreen_hack ? DisplayAspectRatio{16, 9} : user_ratio;
  }
  else
  {
    g_settings.display_aspect_ratio = g_settings.gpu_widescreen_hack ? user_ratio : DisplayAspectRatio::Auto();
  }

  if (g_settings.gpu_widescreen_hack)
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Quick, "ToggleWidescreen", ICON_FA_SHAPES,
      fmt::format(TRANSLATE_FS("OSDMessage", "Widescreen rendering is now enabled, and aspect ratio is set to {}."),
                  Settings::GetDisplayAspectRatioDisplayName(g_settings.display_aspect_ratio)));
  }
  else
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Quick, "ToggleWidescreen", ICON_FA_SHAPES,
      fmt::format(TRANSLATE_FS("OSDMessage", "Widescreen rendering is now disabled, and aspect ratio is set to {}."),
                  Settings::GetDisplayAspectRatioDisplayName(g_settings.display_aspect_ratio)));
  }

  UpdateGTEAspectRatio();
}

void System::ToggleSoftwareRendering()
{
  if (IsShutdown() || g_settings.gpu_renderer == GPURenderer::Software || g_settings.gpu_renderer == GPURenderer::Null)
    return;

  const GPURenderer new_renderer =
    GPUBackend::IsUsingHardwareBackend() ? GPURenderer::Software : g_settings.gpu_renderer;

  Host::AddIconOSDMessage(OSDMessageType::Quick, "SoftwareRendering", ICON_FA_PAINT_ROLLER,
                          fmt::format(TRANSLATE_FS("OSDMessage", "Switching to {} renderer..."),
                                      Settings::GetRendererDisplayName(new_renderer)));

  RecreateGPU(new_renderer);
}

void System::RequestDisplaySize(float scale /*= 0.0f*/)
{
  if (!IsValid())
    return;

  if (scale == 0.0f)
    scale = GPUBackend::IsUsingHardwareBackend() ? static_cast<float>(g_settings.gpu_resolution_scale) : 1.0f;

  GSVector2 requested_size;
  if (g_settings.gpu_show_vram)
  {
    requested_size = GSVector2(GSVector2i(VRAM_WIDTH, static_cast<s32>(GPU::GetVRAMHeight())));
  }
  else
  {
    const WindowInfo& wi = VideoThread::GetRenderWindowInfo();
    requested_size = GPU::CalculateRenderWindowSize(
      g_settings.display_fine_crop_mode, g_settings.display_fine_crop_amount, GPU::ComputePixelAspectRatio(),
      GSVector2(GPU::GetCRTCVideoSize()), GSVector2(GPU::GetCRTCVRAMSourceRect().rsize()) * scale,
      GSVector2(GSVector2i(wi.surface_width, wi.surface_height)));
  }

  if (g_settings.display_rotation == DisplayRotation::Rotate90 ||
      g_settings.display_rotation == DisplayRotation::Rotate270)
  {
    requested_size = requested_size.yx();
  }

  requested_size *= scale;

  const GSVector2i requested_sizei = GSVector2i(requested_size.ceil());
  Host::RequestResizeHostDisplay(requested_sizei.x, requested_sizei.y);
}

DisplayAspectRatio System::GetConfigurationAspectRatio()
{
  return Settings::ParseDisplayAspectRatio(
           Core::GetTinyStringSettingValue(Settings::DISPLAY_SECTION_NAME, "AspectRatio"))
    .value_or(Settings::DEFAULT_DISPLAY_ASPECT_RATIO);
}

void System::RenderWindowResized()
{
  DebugAssert(IsValid());
  UpdateGTEAspectRatio();
  UpdateAutomaticResolutionScale();
}

void System::UpdateGTEAspectRatio()
{
  if (!IsValid())
    return;

  DisplayAspectRatio gte_ar = g_settings.display_aspect_ratio;
  u32 custom_num = 0;
  u32 custom_denom = 0;
  if (!g_settings.gpu_widescreen_hack || gte_ar == DisplayAspectRatio::PAR1_1())
  {
    // No WS hack => no correction.
    gte_ar = DisplayAspectRatio::Auto();
  }
  else if (gte_ar == DisplayAspectRatio::Stretch())
  {
    if (const WindowInfo& main_window_info = VideoThread::GetRenderWindowInfo(); !main_window_info.IsSurfaceless())
    {
      // Pre-apply the native aspect ratio correction to the window size.
      // MatchWindow does not correct the display aspect ratio, so we need to apply it here.
      const float correction = GPU::ComputeAspectRatioCorrection();
      custom_num =
        static_cast<u32>(std::max(std::round(static_cast<float>(main_window_info.surface_width) / correction), 1.0f));
      custom_denom = std::max<u32>(main_window_info.surface_height, 1u);
      gte_ar = DisplayAspectRatio{static_cast<s16>(custom_num), static_cast<s16>(custom_denom)};
    }
    else
    {
      // Assume 4:3 until we get a window.
      gte_ar = DisplayAspectRatio::Auto();
    }
  }

  GTE::SetAspectRatio(gte_ar);
}

void System::UpdateAutomaticResolutionScale()
{
  if (!IsValid() || !g_settings.gpu_automatic_resolution_scale)
    return;

  const u32 new_scale = GPU::CalculateAutomaticResolutionScale();
  if (g_settings.gpu_resolution_scale == new_scale)
    return;

  g_settings.gpu_resolution_scale = Truncate8(new_scale);
  VideoThread::UpdateSettings(true, false, false);
  ReallocateRunaheadTextures(false);

  if (IsPaused())
  {
    // resolution change needs display updated
    GPU::UpdateDisplay(false);
    VideoThread::PresentCurrentFrame();
  }
}

bool System::ChangeGPUDump(std::string new_path)
{
  Error error;
  std::unique_ptr<GPUDump::Player> new_dump = GPUDump::Player::Open(std::move(new_path), &error);
  if (!new_dump)
  {
    Host::ReportErrorAsync(
      "Error", fmt::format(TRANSLATE_FS("System", "Failed to change GPU dump: {}"), error.GetDescription()));
    return false;
  }

  s_state.gpu_dump_player = std::move(new_dump);
  s_state.region = s_state.gpu_dump_player->GetRegion();
  UpdateRunningGame(s_state.gpu_dump_player->GetPath(), nullptr, false);

  // The new dump may need a different VRAM size, which is applied on reset.
  if (s_state.gpu_dump_player->Is2MBVRAM() != GPU::Is2MBVRAMEnabled())
  {
    WARNING_LOG("Forcing 2MB VRAM to {} due to GPU dump",
                s_state.gpu_dump_player->Is2MBVRAM() ? "enabled" : "disabled");
    g_settings.gpu_vram_size = s_state.gpu_dump_player->Is2MBVRAM() ? GPUVRAMSize::Expanded2MB : GPUVRAMSize::Default;
    GPU::Reset(true);
  }

  // current player object has been changed out, toss call stack
  InterruptExecution();
  return true;
}

std::string System::GetImageForLoadingScreen(const std::string& game_path,
                                             bool fallback_to_achievement_game_icon /*= true*/)
{
  const auto lock = GameList::GetLock();
  const GameList::Entry* entry = GameList::GetEntryForPath(game_path);
  return entry ? GetImageForLoadingScreen(*entry, fallback_to_achievement_game_icon) :
                 std::string(ImGuiManager::LOGO_IMAGE_NAME);
}

std::string System::GetImageForLoadingScreen(const GameList::Entry& entry,
                                             bool fallback_to_achievement_game_icon /*= true*/)
{
  std::string path = GameList::GetCoverImagePathForEntry(&entry);
  if (!path.empty())
    return path;

  if (fallback_to_achievement_game_icon && entry.achievements_game_id != 0)
  {
    path = Achievements::GetGameBadgeURL(entry.achievements_game_id);
    if (!path.empty())
      return path;
  }

  return ImGuiManager::LOGO_IMAGE_NAME;
}

void System::UpdateSessionTime(const std::string& prev_serial)
{
  const Timer::Value ctime = Timer::GetCurrentValue();
  if (!prev_serial.empty())
  {
    // round up to seconds
    const std::time_t etime =
      static_cast<std::time_t>(std::round(Timer::ConvertValueToSeconds(ctime - s_state.session_start_time)));
    const std::time_t wtime = std::time(nullptr);
    GameList::AddPlayedTimeForSerial(prev_serial, wtime, etime);
  }

  s_state.session_start_time = ctime;
}

u64 System::GetSessionPlayedTime()
{
  const Timer::Value ctime = Timer::GetCurrentValue();
  return static_cast<u64>(std::round(Timer::ConvertValueToSeconds(ctime - s_state.session_start_time)));
}

SocketMultiplexer* System::GetSocketMultiplexer(Error* error)
{
  if (!s_state.socket_multiplexer)
    s_state.socket_multiplexer = SocketMultiplexer::Create(error);

  return s_state.socket_multiplexer.get();
}

void System::ReleaseSocketMultiplexer()
{
  if (s_state.socket_multiplexer && !s_state.socket_multiplexer->HasAnyOpenSockets())
    s_state.socket_multiplexer.reset();
}
