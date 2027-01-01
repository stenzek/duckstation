// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "core/achievements.h"
#include "core/bus.h"
#include "core/controller.h"
#include "core/core_private.h"
#include "core/cpu_core.h"
#include "core/cpu_pgxp.h"
#include "core/fullscreenui.h"
#include "core/fullscreenui_widgets.h"
#include "core/game_list.h"
#include "core/gdb_server.h"
#include "core/gpu.h"
#include "core/gpu_backend.h"
#include "core/host.h"
#include "core/pad.h"
#include "core/performance_counters.h"
#include "core/spu.h"
#include "core/system.h"
#include "core/system_private.h"
#include "core/video_presenter.h"
#include "core/video_thread.h"
#include "core/video_thread_private.h"

#include "scmversion/scmversion.h"

#include "util/cd_image.h"
#include "util/gpu_device.h"
#include "util/http_downloader.h"
#include "util/imgui_manager.h"
#include "util/input_manager.h"
#include "util/input_manager_private.h"
#include "util/media_capture.h"
#include "util/translation.h"

#include "common/assert.h"
#include "common/crash_handler.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/json_writer.h"
#include "common/log.h"
#include "common/path.h"
#include "common/sha256_digest.h"
#include "common/string_util.h"
#include "common/threading.h"
#include "common/time_helpers.h"
#include "common/timer.h"

#include "fmt/format.h"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>

LOG_CHANNEL(Host);

namespace RegTestHost {

static bool ParseCommandLineParameters(int argc, char* argv[], std::optional<SystemBootParameters>& autoboot);
static void PrintCommandLineVersion();
static void PrintCommandLineHelp(const char* progname);
static bool InitializeFoldersAndConfig(Error* error);
static void InitializeEarlyConsole();
static void HookSignals();
static bool SetNewDataRoot(const std::string& filename);
static void DumpSystemStateHashes();
static std::string GetFrameDumpPath(u32 frame);
static void ProcessCoreThreadEvents();
static bool ResolveScheduledInputs();
static void ApplyScheduledInputs(u32 frame);
static bool ParseScheduledDump(std::string_view spec);
static void RunScheduledDumps(u32 frame);
static bool ParseFrameRange(std::string_view spec, u32* start, u32* end);
static void RunScheduledCapture(u32 frame);
static bool ParseScheduledDisc(std::string_view spec);
static void RunScheduledDiscs(u32 frame);
static bool ParsePGXPTrace(std::string_view spec);
static bool CheckPGXPTrace();
static void RunScheduledPGXPTrace(u32 frame);
static u32 GetFramesExecuted();
static bool OpenJSONFile();
static void WriteJSONStart();
static bool WriteJSONEnd(const char* result_name, double elapsed_time_ms);
static int GetRunResult(bool is_gpu_dump, const char** result_name);
static bool ParseTracePoint(std::string_view spec, CPU::BreakpointType type);
static bool AddTracePoints();
static CPU::BreakpointCallbackAction OnTracePointHit(CPU::BreakpointType type, VirtualMemoryAddress pc,
                                                     VirtualMemoryAddress memaddr);

struct ScheduledInput
{
  u32 frame;
  u32 pad;
  std::string binding;
  u32 bind_index;
  float value;
};

struct ScheduledDump
{
  u32 frame;
  std::string type;
  std::string path;
};

struct ScheduledDisc
{
  u32 frame;
  std::string path;
};

// A CPU register or a range of guest memory, dumped each time the trace point is hit.
struct TracePointItem
{
  std::string key;
  const u32* reg; // register to dump, or base address of memory range if size is non-zero
  u32 address;    // address of memory range if there is no base register
  u32 size;       // size of memory range, or zero for registers
};

// Items dumped every time the CPU is about to execute the instruction at pc (Execute), or writes to pc (Write).
struct TracePoint
{
  VirtualMemoryAddress pc;
  CPU::BreakpointType type;
  std::vector<TracePointItem> items;
};

struct Locals
{
  Threading::Mutex core_thread_events_mutex;
  std::deque<MoveOnlyFunction<void()>> cpu_thread_events;
  Threading::ThreadHandle core_thread_handle;

  u32 frames_to_run = 60 * 60;
  u32 frames_remaining = 0;
  u32 frame_dump_interval = 0;
  u32 hash_interval = 0;
  std::string dump_base_directory;

  std::vector<ScheduledInput> scheduled_inputs;
  size_t next_input = 0;

  std::vector<ScheduledDump> scheduled_dumps;
  bool dump_failed = false;

  std::vector<ScheduledDisc> scheduled_discs;
  bool disc_failed = false;

  std::optional<MediaCaptureMode> capture_mode;
  std::string capture_path;
  u32 capture_start = 0;
  u32 capture_end = 0; // zero means until the end of the run

  std::string pgxp_trace_path;
  u32 pgxp_trace_start = 0;
  u32 pgxp_trace_end = 0;
  bool pgxp_trace_values = false;

  bool game_started = false;
  bool running = false;

  std::vector<TracePoint> trace_points;
  std::vector<u8> trace_buffer;

  std::string json_path;
  FileSystem::ManagedCFilePtr json_file;
  JSONFileWriter json;
};

ALIGN_TO_CACHE_LINE static Locals s_locals;

// Exit codes, other than EXIT_SUCCESS and EXIT_FAILURE.
static constexpr int EXIT_GAME_NOT_STARTED = 2;
static constexpr int EXIT_STOPPED_EARLY = 3;

} // namespace RegTestHost

bool RegTestHost::InitializeFoldersAndConfig(Error* error)
{
  if (!Core::SetCriticalFolders(error))
    return false;

  if (!Core::InitializeBaseSettingsLayer({}, error))
    return false;

  // default settings for runner
  const auto lock = Core::GetSettingsLock();
  SettingsInterface& si = *Core::GetBaseSettingsLayer();
  si.SetStringValue(Settings::GPU_SECTION_NAME, "Renderer", Settings::GetRendererName(GPURenderer::Software));
  si.SetBoolValue(Settings::GPU_SECTION_NAME, "DisableShaderCache", true);
  si.SetStringValue(Controller::GetSettingsSection(0).c_str(), "Type",
                    Controller::GetControllerInfo(ControllerType::AnalogController).name);
  si.SetStringValue(Controller::GetSettingsSection(1).c_str(), "Type",
                    Controller::GetControllerInfo(ControllerType::None).name);
  si.SetStringValue(Settings::MEMORY_CARDS_SECTION_NAME, "Card1Type",
                    Settings::GetMemoryCardTypeName(MemoryCardType::NonPersistent));
  si.SetStringValue(Settings::MEMORY_CARDS_SECTION_NAME, "Card2Type",
                    Settings::GetMemoryCardTypeName(MemoryCardType::None));
  si.SetStringValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode",
                    Settings::GetMultitapModeName(MultitapMode::Disabled));
  si.SetStringValue(Settings::AUDIO_SECTION_NAME, "Backend", AudioStream::GetBackendName(AudioBackend::Null));
  si.SetBoolValue(Settings::LOGGING_SECTION_NAME, "LogToConsole", false);
  si.SetStringValue(Settings::LOGGING_SECTION_NAME, "LogLevel", Settings::GetLogLevelName(Log::Level::Info));
  si.SetBoolValue(Settings::INTERFACE_SECTION_NAME, "ApplyGameSettings", false); // don't want game settings interfering
  si.SetBoolValue(Settings::BIOS_SECTION_NAME, "PatchFastBoot", true);           // no point validating the bios intro..
  si.SetFloatValue(Settings::INTERFACE_SECTION_NAME, "EmulationSpeed", 0.0f);

  // disable all sources
  for (u32 i = 0; i < static_cast<u32>(InputSourceType::Count); i++)
    si.SetBoolValue(InputManager::SOURCES_CONFIG_SECTION,
                    InputManager::InputSourceToString(static_cast<InputSourceType>(i)), false);

  return true;
}

const Threading::ThreadHandle& Host::GetCoreThreadHandle()
{
  return RegTestHost::s_locals.core_thread_handle;
}

bool Host::IsOnCoreThread()
{
  return RegTestHost::s_locals.core_thread_handle.IsCallingThread();
}

void Host::ReportFatalError(std::string_view title, std::string_view message)
{
  ERROR_LOG("ReportFatalError: {}", message);
  abort();
}

void Host::ReportErrorAsync(std::string_view title, std::string_view message)
{
  if (!title.empty() && !message.empty())
    ERROR_LOG("ReportErrorAsync: {}: {}", title, message);
  else if (!message.empty())
    ERROR_LOG("ReportErrorAsync: {}", message);
}

void Host::ReportStatusMessage(std::string_view message)
{
  INFO_LOG("ReportStatusMessage: {}", message);
}

void Host::ConfirmMessageAsync(std::string_view icon, std::string_view title, std::string_view message,
                               ConfirmMessageAsyncCallback callback, std::string_view yes_text,
                               std::string_view no_text)
{
  if (!title.empty() && !message.empty())
    ERROR_LOG("ConfirmMessage: {}: {}", title, message);
  else if (!message.empty())
    ERROR_LOG("ConfirmMessage: {}", message);

  callback(true);
}

void Host::ReportDebuggerEvent(CPU::DebuggerEvent event, std::string_view message)
{
  ERROR_LOG("ReportDebuggerEvent: {}", message);
}

std::span<const std::pair<const char*, const char*>> Host::GetAvailableLanguageList()
{
  return {};
}

const char* Host::GetLanguageName(std::string_view language_code)
{
  return "";
}

bool Host::ChangeLanguage(const char* new_language)
{
  return false;
}

s32 Host::Internal::GetTranslatedStringImpl(std::string_view context, std::string_view msg,
                                            std::string_view disambiguation, char* tbuf, size_t tbuf_space)
{
  if (msg.size() > tbuf_space)
    return -1;
  else if (msg.empty())
    return 0;

  std::memcpy(tbuf, msg.data(), msg.size());
  return static_cast<s32>(msg.size());
}

std::string Host::TranslatePluralToString(const char* context, const char* msg, const char* disambiguation, int count)
{
  TinyString count_str = TinyString::from_format("{}", count);

  std::string ret(msg);
  for (;;)
  {
    std::string::size_type pos = ret.find("%n");
    if (pos == std::string::npos)
      break;

    ret.replace(pos, 2, count_str.view());
  }

  return ret;
}

TinyString Host::TranslatePluralToTinyString(const char* context, const char* msg, const char* disambiguation,
                                             int count)
{
  TinyString ret(msg);
  ret.replace("%n", TinyString::from_format("{}", count));
  return ret;
}

SmallString Host::TranslatePluralToSmallString(const char* context, const char* msg, const char* disambiguation,
                                               int count)
{
  SmallString ret(msg);
  ret.replace("%n", TinyString::from_format("{}", count));
  return ret;
}

void Host::OnSettingsReloaded()
{
}

void Host::CommitBaseSettingChanges()
{
  // noop, in memory
}

void Host::OnSystemStarting()
{
  //
}

void Host::OnSystemStarted(const std::string& disc_path, const std::string& game_serial, const std::string& game_name,
                           GameHash game_hash, const std::string& exe_override)
{
  INFO_LOG("Disc Path: {}", disc_path);
  INFO_LOG("Game Serial: {}", game_serial);
  INFO_LOG("Game Name: {}", game_name);
}

void Host::OnSystemStopping()
{
  using namespace RegTestHost;

  // Also called when boot or setup fails.
  if (!std::exchange(s_locals.running, false))
    return;

  s_locals.game_started = System::IsGameStarted();
  DumpSystemStateHashes();
}

void Host::OnSystemDestroyed()
{
  //
}

void Host::OnSystemPaused()
{
  //
}

void Host::OnSystemResumed()
{
  //
}

void Host::OnSystemAbnormalShutdown(const std::string_view reason)
{
  using namespace RegTestHost;

  // Already logged in core. Don't hash when stopping, the GPU device may be lost.
  s_locals.game_started = System::IsGameStarted();
  s_locals.running = false;
}

void Host::OnVideoThreadRunIdleChanged(bool is_active)
{
  //
}

bool Host::SetScreensaverInhibit(bool inhibit, Error* error)
{
  Error::SetStringView(error, "Not implemented");
  return false;
}

void Host::OnPerformanceCountersUpdated(const GPUBackend* gpu_backend)
{
  //
}

void Host::OnSystemGameChanged(const std::string& disc_path, const std::string& game_serial,
                               const std::string& game_name, GameHash hash, const std::string& exe_override)
{
  //
}

void Host::OnSystemUndoStateAvailabilityChanged(bool available, u64 timestamp)
{
  //
}

void Host::OnMediaCaptureStarted(MediaCaptureMode mode)
{
  //
}

void Host::OnMediaCaptureStopped()
{
  //
}

void Host::OnLinkCableStarted(SIOLinkMode mode)
{
  //
}

void Host::OnLinkCableStopped()
{
  //
}

void Host::OnHTTPDownloaderActiveChanged(bool active)
{
  //
}

void Host::PumpMessagesOnCoreThread(u64 wait_until)
{
  using namespace RegTestHost;

  ProcessCoreThreadEvents();

  // Only the per-frame call counts towards the frame limit, and not once shutdown has begun.
  if (wait_until != 0 || !s_locals.running)
    return;

  s_locals.frames_remaining--;

  const u32 frame = GetFramesExecuted();
  RunScheduledDumps(frame);
  RunScheduledCapture(frame);
  RunScheduledPGXPTrace(frame);
  if (s_locals.hash_interval > 0 && s_locals.frames_remaining > 0 && (frame % s_locals.hash_interval) == 0)
    DumpSystemStateHashes();

  RunScheduledDiscs(frame);
  ApplyScheduledInputs(frame);
  if (s_locals.frames_remaining == 0)
  {
    // Make it obvious when running over a large number of games, cheats/achievements would not be active.
    if (!System::IsGameStarted() && !System::IsReplayingGPUDump())
    {
      ERROR_LOG("*** GAME NOT STARTED *** Entry point 0x{:08X} was not reached after {} frames.",
                System::GetGameEntryPC(), s_locals.frames_to_run);
    }

    System::ShutdownSystem(false);
  }
}

bool RegTestHost::ResolveScheduledInputs()
{
  for (ScheduledInput& input : s_locals.scheduled_inputs)
  {
    const Controller* controller = Pad::GetController(input.pad);
    const ControllerBindingInfo* bi = nullptr;
    if (controller)
    {
      for (const ControllerBindingInfo& it : Controller::GetControllerInfo(controller->GetType()).bindings)
      {
        if (input.binding == it.name)
        {
          bi = &it;
          break;
        }
      }
    }
    if (!bi)
    {
      ERROR_LOG("Controller {} has no binding '{}'.", input.pad + 1, input.binding);
      return false;
    }

    input.bind_index = bi->bind_index;
  }

  return true;
}

void RegTestHost::ApplyScheduledInputs(u32 frame)
{
  for (; s_locals.next_input < s_locals.scheduled_inputs.size() &&
         s_locals.scheduled_inputs[s_locals.next_input].frame <= frame;
       s_locals.next_input++)
  {
    const ScheduledInput& input = s_locals.scheduled_inputs[s_locals.next_input];
    INFO_LOG("Frame {}: controller {} {} = {}", frame, input.pad + 1, input.binding, input.value);
    Pad::GetController(input.pad)->SetBindState(input.bind_index, input.value);
  }
}

bool RegTestHost::ParseScheduledDump(std::string_view spec)
{
  // <frame>:<type>:<path>, path can contain colons
  const std::string_view::size_type type_pos = spec.find(':');
  const std::string_view::size_type path_pos =
    (type_pos != std::string_view::npos) ? spec.find(':', type_pos + 1) : std::string_view::npos;
  if (path_pos == std::string_view::npos)
    return false;

  const std::optional<u32> frame = StringUtil::FromCharsExact<u32>(spec.substr(0, type_pos));
  const std::string_view type = spec.substr(type_pos + 1, path_pos - type_pos - 1);
  const std::string_view path = spec.substr(path_pos + 1);
  if (!frame.has_value() || path.empty() || (type != "state" && type != "ram" && type != "vram" && type != "spuram"))
  {
    return false;
  }

  s_locals.scheduled_dumps.push_back({frame.value(), std::string(type), std::string(path)});
  return true;
}

void RegTestHost::RunScheduledDumps(u32 frame)
{
  for (const ScheduledDump& dump : s_locals.scheduled_dumps)
  {
    if (dump.frame != frame)
      continue;

    INFO_LOG("Frame {}: dumping {} to '{}'", frame, dump.type, dump.path);

    Error error;
    bool result;
    if (dump.type == "state")
    {
      // async tasks run synchronously, so the callback has been called by the time this returns
      bool saved = false;
      result = System::SaveState(dump.path, &error, false, true, [&saved, &error](bool success, const Error& serror) {
        saved = success;
        error = serror;
      });
      result = result && saved;
    }
    else if (dump.type == "ram")
    {
      result = System::DumpRAM(dump.path, &error);
    }
    else if (dump.type == "vram")
    {
      result = System::DumpVRAM(dump.path, &error);
    }
    else
    {
      result = System::DumpSPURAM(dump.path, &error);
    }

    if (!result)
    {
      ERROR_LOG("Failed to dump {} to '{}': {}", dump.type, dump.path, error.GetDescription());
      s_locals.dump_failed = true;
    }
  }
}

void RegTestHost::RunScheduledCapture(u32 frame)
{
  if (!s_locals.capture_mode.has_value())
    return;

  if (frame == s_locals.capture_start)
  {
    INFO_LOG("Frame {}: starting media capture to '{}'", frame, s_locals.capture_path);
    System::StartMediaCapture(s_locals.capture_mode.value(), s_locals.capture_path);

    // With VideoAutoSize, the size is queried on the video thread, then the capture is started via RunOnCoreThread().
    // Finish that now, otherwise the next frame would be missed.
    VideoThread::SyncThread(false);
    ProcessCoreThreadEvents();
    if (!System::GetMediaCapture())
    {
      ERROR_LOG("Failed to start media capture to '{}'", s_locals.capture_path);
      s_locals.dump_failed = true;
    }
  }
  else if (s_locals.capture_end != 0 && frame == s_locals.capture_end)
  {
    INFO_LOG("Frame {}: stopping media capture", frame);
    System::StopMediaCapture();
  }
}

bool RegTestHost::ParseScheduledDisc(std::string_view spec)
{
  // <frame>:<path>, path can contain colons
  const std::string_view::size_type path_pos = spec.find(':');
  if (path_pos == std::string_view::npos)
    return false;

  const std::optional<u32> frame = StringUtil::FromCharsExact<u32>(spec.substr(0, path_pos));
  const std::string_view path = spec.substr(path_pos + 1);
  if (!frame.has_value() || path.empty())
    return false;

  s_locals.scheduled_discs.push_back({frame.value(), std::string(path)});
  return true;
}

void RegTestHost::RunScheduledDiscs(u32 frame)
{
  for (const ScheduledDisc& disc : s_locals.scheduled_discs)
  {
    if (disc.frame != frame)
      continue;

    INFO_LOG("Frame {}: changing disc to '{}'", frame, disc.path);
    if (!System::InsertMedia(disc.path.c_str()))
    {
      ERROR_LOG("Failed to change disc to '{}'", disc.path);
      s_locals.disc_failed = true;
    }
  }
}

bool RegTestHost::ParseFrameRange(std::string_view spec, u32* start, u32* end)
{
  // <start>-<end>
  const std::string_view::size_type end_pos = spec.find('-');
  if (end_pos == std::string_view::npos)
    return false;

  const std::optional<u32> start_value = StringUtil::FromCharsExact<u32>(spec.substr(0, end_pos));
  const std::optional<u32> end_value = StringUtil::FromCharsExact<u32>(spec.substr(end_pos + 1));
  if (!start_value.has_value() || !end_value.has_value() || end_value.value() <= start_value.value())
    return false;

  *start = start_value.value();
  *end = end_value.value();
  return true;
}

bool RegTestHost::ParsePGXPTrace(std::string_view spec)
{
  // <start>-<end>:<path>, path can contain colons
  const std::string_view::size_type path_pos = spec.find(':');
  if (path_pos == std::string_view::npos || (path_pos + 1) == spec.size())
    return false;

  s_locals.pgxp_trace_path = spec.substr(path_pos + 1);
  return ParseFrameRange(spec.substr(0, path_pos), &s_locals.pgxp_trace_start, &s_locals.pgxp_trace_end);
}

bool RegTestHost::CheckPGXPTrace()
{
  if (s_locals.pgxp_trace_path.empty())
  {
    if (s_locals.pgxp_trace_values)
      ERROR_LOG("-pgxptracevalues requires -pgxptrace.");

    return !s_locals.pgxp_trace_values;
  }

  if (s_locals.pgxp_trace_end > s_locals.frames_to_run)
  {
    ERROR_LOG("PGXP trace end frame {} must not be greater than the run length {}.", s_locals.pgxp_trace_end,
              s_locals.frames_to_run);
    return false;
  }

  if (!g_settings.gpu_pgxp_enable)
  {
    ERROR_LOG("-pgxptrace requires -pgxp, and a renderer other than Software.");
    return false;
  }

  // Fail before running all frames up to the trace, and don't leave a trace from a previous run there.
  Error error;
  if (!CPU::PGXP::StartTrace(s_locals.pgxp_trace_path.c_str(), s_locals.pgxp_trace_values, &error))
  {
    ERROR_LOG("Failed to trace PGXP to '{}': {}", s_locals.pgxp_trace_path, error.GetDescription());
    return false;
  }

  CPU::PGXP::StopTrace();
  return true;
}

void RegTestHost::RunScheduledPGXPTrace(u32 frame)
{
  if (s_locals.pgxp_trace_path.empty())
    return;

  if (frame == s_locals.pgxp_trace_start)
  {
    INFO_LOG("Frame {}: starting PGXP trace to '{}'", frame, s_locals.pgxp_trace_path);

    Error error;
    if (!CPU::PGXP::StartTrace(s_locals.pgxp_trace_path.c_str(), s_locals.pgxp_trace_values, &error))
    {
      ERROR_LOG("Failed to trace PGXP to '{}': {}", s_locals.pgxp_trace_path, error.GetDescription());
      s_locals.dump_failed = true;
    }
  }
  else if (frame == s_locals.pgxp_trace_end)
  {
    INFO_LOG("Frame {}: stopping PGXP trace", frame);
    CPU::PGXP::StopTrace();
  }
}

u32 RegTestHost::GetFramesExecuted()
{
  return s_locals.frames_to_run - s_locals.frames_remaining;
}

bool RegTestHost::OpenJSONFile()
{
  if (s_locals.json_path.empty())
  {
    if (!s_locals.trace_points.empty())
      ERROR_LOG("-tracepoint, -watch and -readwatch require -jsonout.");

    return s_locals.trace_points.empty();
  }

  Error error;
  s_locals.json_file = FileSystem::OpenManagedCFile(s_locals.json_path.c_str(), "wb", &error);
  if (!s_locals.json_file)
  {
    ERROR_LOG("Failed to open '{}': {}", s_locals.json_path, error.GetDescription());
    return false;
  }

  s_locals.json = JSONFileWriter(s_locals.json_file.get());
  return true;
}

void RegTestHost::WriteJSONStart()
{
  if (!s_locals.json.IsOpen())
    return;

  // Watchpoints can force the interpreter, regardless of the setting.
  const CPUExecutionMode cpu_mode =
    CPU::g_state.using_debug_dispatcher ? CPUExecutionMode::Interpreter : g_settings.cpu_execution_mode;

  JSONFileWriter& json = s_locals.json;
  json.StartObject();
  json.Key("type");
  json.String("start");
  json.Key("version");
  json.String(g_scm_tag_str);
  json.Key("serial");
  json.String(System::GetGameSerial());
  json.Key("renderer");
  json.String(Settings::GetRendererName(g_settings.gpu_renderer));
  json.Key("cpu");
  json.String(Settings::GetCPUExecutionModeName(cpu_mode));
  json.EndObject();
  json.Flush();
}

bool RegTestHost::WriteJSONEnd(const char* result_name, double elapsed_time_ms)
{
  if (!s_locals.json.IsOpen())
    return true;

  JSONFileWriter& json = s_locals.json;
  json.StartObject();
  json.Key("type");
  json.String("end");
  json.Key("frame");
  json.UInt(GetFramesExecuted());
  json.Key("result");
  json.String(result_name);
  json.Key("game_started");
  json.Bool(s_locals.game_started);
  json.Key("time_ms");
  json.Double(elapsed_time_ms);
  json.Key("fps");
  json.Double(static_cast<double>(GetFramesExecuted()) / elapsed_time_ms * 1000.0);
  json.EndObject();

  Error error;
  const bool result = json.Flush(&error);
  if (!result)
    ERROR_LOG("Failed to write to '{}': {}", s_locals.json_path, error.GetDescription());

  s_locals.json = JSONFileWriter();
  s_locals.json_file.reset();
  return result;
}

int RegTestHost::GetRunResult(bool is_gpu_dump, const char** result_name)
{
  if (s_locals.frames_remaining > 0)
  {
    *result_name = System::IsPaused() ? "paused" : "stopped";
    ERROR_LOG("Execution {} after {} of {} frames.", *result_name, GetFramesExecuted(), s_locals.frames_to_run);
    System::ShutdownSystem(false);
    return EXIT_STOPPED_EARLY;
  }

  if (s_locals.disc_failed)
  {
    *result_name = "disc_failed";
    return EXIT_FAILURE;
  }

  if (s_locals.dump_failed)
  {
    *result_name = "dump_failed";
    return EXIT_FAILURE;
  }

  if (!s_locals.game_started && !is_gpu_dump)
  {
    *result_name = "game_not_started";
    return EXIT_GAME_NOT_STARTED;
  }

  INFO_LOG("Exiting with success.");
  *result_name = "ok";
  return EXIT_SUCCESS;
}

// Breakpoints match addresses regardless of the segment (KUSEG/KSEG0/KSEG1), see CPU::HasBreakpointAtAddress().
static constexpr u32 TRACE_POINT_ADDRESS_MASK = 0x1FFFFFFFu;

bool RegTestHost::ParseTracePoint(std::string_view spec, CPU::BreakpointType type)
{
  // <pc>:<item>[,<item>...], item = register name or <address or register>+<size> (hex)
  std::string_view end;
  const std::string_view::size_type colon = spec.find(':');
  const std::optional<u32> pc = StringUtil::FromCharsWithOptionalBase<u32>(spec.substr(0, colon), 16, &end);
  if (colon == std::string_view::npos || !pc.has_value() || !end.empty())
  {
    ERROR_LOG("Malformed trace point '{}': expected <pc>:<item>[,<item>...].", spec);
    return false;
  }

  for (const TracePoint& tp : s_locals.trace_points)
  {
    if (tp.type == type && (tp.pc & TRACE_POINT_ADDRESS_MASK) == (pc.value() & TRACE_POINT_ADDRESS_MASK))
    {
      ERROR_LOG("Duplicate trace point at 0x{:08X}.", pc.value());
      return false;
    }
  }

  TracePoint tp{pc.value(), type, {}};
  for (const std::string_view item : StringUtil::SplitString(spec.substr(colon + 1), ','))
  {
    const std::string_view::size_type plus = item.find('+');
    const std::string_view base = item.substr(0, plus);

    // pc is always in the record
    const auto reg =
      std::ranges::find_if(CPU::g_debugger_register_list, [&base](const CPU::DebuggerRegisterListEntry& rle) {
        return rle.value_ptr != &CPU::g_state.pc && StringUtil::EqualNoCase(base, rle.name);
      });
    const bool is_reg = (reg != CPU::g_debugger_register_list.end());
    if (plus == std::string_view::npos)
    {
      if (!is_reg)
      {
        ERROR_LOG("Malformed trace point '{}': unknown register '{}'.", spec, item);
        return false;
      }

      tp.items.push_back({reg->name, reg->value_ptr, 0, 0});
      continue;
    }

    std::string_view address_end;
    const std::optional<u32> address =
      is_reg ? std::optional<u32>(0) : StringUtil::FromCharsWithOptionalBase<u32>(base, 16, &address_end);
    const std::optional<u32> size = StringUtil::FromCharsWithOptionalBase<u32>(item.substr(plus + 1), 16, &end);
    if (!address.has_value() || !address_end.empty() || !size.has_value() || !end.empty() || size.value() == 0 ||
        size.value() > Bus::RAM_MAX_SIZE)
    {
      ERROR_LOG("Malformed trace point '{}': invalid memory range '{}', expected <address or register>+<size>.", spec,
                item);
      return false;
    }

    if (is_reg)
      tp.items.push_back({fmt::format("{}+{:x}", reg->name, size.value()), reg->value_ptr, 0, size.value()});
    else
      tp.items.push_back(
        {fmt::format("{:08x}+{:x}", address.value(), size.value()), nullptr, address.value(), size.value()});

    if (s_locals.trace_buffer.size() < size.value())
      s_locals.trace_buffer.resize(size.value());
  }

  if (tp.items.empty())
  {
    ERROR_LOG("Malformed trace point '{}': no items.", spec);
    return false;
  }

  s_locals.trace_points.push_back(std::move(tp));
  return true;
}

bool RegTestHost::AddTracePoints()
{
  for (const TracePoint& tp : s_locals.trace_points)
  {
    if (!CPU::AddBreakpointWithCallback(tp.type, tp.pc, &OnTracePointHit))
    {
      ERROR_LOG("Failed to add trace breakpoint at 0x{:08X}.", tp.pc);
      return false;
    }

    INFO_LOG("Tracing {} item(s) at 0x{:08X}.", tp.items.size(), tp.pc);
  }

  if (CPU::g_state.using_debug_dispatcher && g_settings.cpu_execution_mode != CPUExecutionMode::Interpreter)
    WARNING_LOG("Watches force the interpreter, timing will differ from the selected CPU execution mode.");

  return true;
}

// Called before the instruction at a trace point executes.
CPU::BreakpointCallbackAction RegTestHost::OnTracePointHit(CPU::BreakpointType type, VirtualMemoryAddress /*pc*/,
                                                           VirtualMemoryAddress memaddr)
{
  const auto it = std::ranges::find_if(s_locals.trace_points, [type, memaddr](const TracePoint& tp) {
    return tp.type == type && (tp.pc & TRACE_POINT_ADDRESS_MASK) == (memaddr & TRACE_POINT_ADDRESS_MASK);
  });
  DebugAssert(it != s_locals.trace_points.end());

  JSONFileWriter& json = s_locals.json;
  json.StartObject();
  json.Key("type");
  json.String((type == CPU::BreakpointType::Write) ? "watch" :
                                                     ((type == CPU::BreakpointType::Read) ? "readwatch" : "trace"));
  json.Key("frame");
  json.UInt(GetFramesExecuted());
  json.Key("pc");
  if (type != CPU::BreakpointType::Execute)
  {
    // the load/store instruction, before it reads/writes
    json.Format("{:08x}", CPU::g_state.current_instruction_pc);
    json.Key("addr");
  }
  json.Format("{:08x}", it->pc);
  for (const TracePointItem& item : it->items)
  {
    json.Key(item.key);
    if (item.size == 0)
      json.Format("{:08x}", *item.reg);
    else if (CPU::SafeReadMemoryBytes(item.reg ? *item.reg : item.address, s_locals.trace_buffer.data(), item.size))
      json.Hex(s_locals.trace_buffer.data(), item.size);
    else
      json.Null();
  }
  json.EndObject();

  // write errors are reported at exit
  return json.Flush() ? CPU::BreakpointCallbackAction::Continue : CPU::BreakpointCallbackAction::Remove;
}

void Host::RunOnCoreThread(MoveOnlyFunction<void()> function)
{
  using namespace RegTestHost;

  std::unique_lock lock(s_locals.core_thread_events_mutex);
  s_locals.cpu_thread_events.emplace_back(std::move(function));
}

void RegTestHost::ProcessCoreThreadEvents()
{
  std::unique_lock lock(s_locals.core_thread_events_mutex);

  for (;;)
  {
    if (s_locals.cpu_thread_events.empty())
      break;

    auto event = std::move(s_locals.cpu_thread_events.front());
    s_locals.cpu_thread_events.pop_front();
    lock.unlock();
    event();
    lock.lock();
  }
}

void Host::RunOnUIThread(MoveOnlyFunction<void()> function)
{
  RunOnCoreThread(std::move(function));
}

void Host::QueueAsyncTask(MoveOnlyFunction<void()> function)
{
  // Run synchronously for determinism.
  function();
}

void Host::RequestResizeHostDisplay(s32 width, s32 height)
{
  //
}

void Host::SerializeSettings(SettingsAccessor& intf)
{
  //
}

void Host::OnSettingsResetToDefault(bool host, bool system, bool controller)
{
  //
}

void Host::RequestExitApplication(bool save_state_if_running)
{
  //
}

void Host::RequestExitBigPicture()
{
  //
}

void Host::RequestSystemShutdown(bool allow_confirm, bool save_state, bool check_memcard_busy)
{
  //
}

std::optional<WindowInfo> Host::AcquireRenderWindow(RenderAPI render_api, bool fullscreen, bool exclusive_fullscreen,
                                                    Error* error)
{
  return WindowInfo();
}

WindowInfoType Host::GetRenderWindowInfoType()
{
  return WindowInfoType::Surfaceless;
}

void Host::ReleaseRenderWindow()
{
  //
}

bool Host::CanChangeFullscreenMode(bool new_fullscreen_state)
{
  return false;
}

bool Host::CreateAuxiliaryRenderWindow(s32 x, s32 y, u32 width, u32 height, std::string_view title,
                                       std::string_view icon_name, AuxiliaryRenderWindowUserData userdata,
                                       AuxiliaryRenderWindowHandle* handle, WindowInfo* wi, Error* error)
{
  return false;
}

void Host::DestroyAuxiliaryRenderWindow(AuxiliaryRenderWindowHandle handle, s32* pos_x /* = nullptr */,
                                        s32* pos_y /* = nullptr */, u32* width /* = nullptr */,
                                        u32* height /* = nullptr */)
{
}

void Host::FrameDoneOnVideoThread(GPUBackend* gpu_backend, u32 frame_number)
{
  using namespace RegTestHost;

  // Presenting would normally unbind VRAM, but there's no swap chain. Do it here so render passes are split the same.
  if (g_gpu_device)
  {
    g_gpu_device->SetRenderTargets(nullptr, 0, nullptr);
    gpu_backend->RestoreDeviceContext();
  }

  if (s_locals.frame_dump_interval == 0 || (frame_number % s_locals.frame_dump_interval) != 0 ||
      !VideoPresenter::HasDisplayTexture())
  {
    return;
  }

  // Need to take a copy of the display texture.
  GPUTexture* const read_texture = VideoPresenter::GetDisplayTexture();
  const GSVector4i read_rect = VideoPresenter::GetDisplayTextureRect();
  const u32 read_x = static_cast<u32>(read_rect.x);
  const u32 read_y = static_cast<u32>(read_rect.y);
  const u32 read_width = static_cast<u32>(read_rect.width());
  const u32 read_height = static_cast<u32>(read_rect.height());
  const ImageFormat read_format = GPUTexture::GetImageFormatForTextureFormat(read_texture->GetFormat());
  if (read_format == ImageFormat::None)
    return;

  Image image(read_width, read_height, read_format);
  std::unique_ptr<GPUDownloadTexture> dltex;
  if (g_gpu_device->GetFeatures().memory_import)
  {
    dltex = g_gpu_device->CreateDownloadTexture(read_width, read_height, read_texture->GetFormat(), image.GetPixels(),
                                                image.GetStorageSize(), image.GetPitch());
  }
  if (!dltex)
  {
    if (!(dltex = g_gpu_device->CreateDownloadTexture(read_width, read_height, read_texture->GetFormat())))
    {
      ERROR_LOG("Failed to create {}x{} {} download texture", read_width, read_height,
                GPUTexture::GetFormatName(read_texture->GetFormat()));
      return;
    }
  }

  dltex->CopyFromTexture(0, 0, read_texture, read_x, read_y, read_width, read_height, 0, 0, !dltex->IsImported());
  if (!dltex->ReadTexels(0, 0, read_width, read_height, image.GetPixels(), image.GetPitch()))
  {
    ERROR_LOG("Failed to read {}x{} download texture", read_width, read_height);
    gpu_backend->RestoreDeviceContext();
    return;
  }

  // no more GPU calls
  gpu_backend->RestoreDeviceContext();

  Error error;
  const std::string path = GetFrameDumpPath(frame_number);
  auto fp = FileSystem::OpenManagedCFile(path.c_str(), "wb", &error);
  if (!fp)
  {
    ERROR_LOG("Can't open file '{}': {}", Path::GetFileName(path), error.GetDescription());
    return;
  }

  Host::QueueAsyncTask([path = std::move(path), fp = std::move(fp), image = std::move(image)]() mutable {
    Error error;

    if (image.GetFormat() != ImageFormat::RGBA8)
    {
      std::optional<Image> convert_image = image.ConvertToRGBA8(&error);
      if (!convert_image.has_value())
      {
        ERROR_LOG("Failed to convert {} screenshot to RGBA8: {}", Image::GetFormatName(image.GetFormat()),
                  error.GetDescription());
        image.Invalidate();
      }
      else
      {
        image = std::move(convert_image.value());
      }
    }

    bool result = false;
    if (image.IsValid())
    {
      image.SetAllPixelsOpaque();

      result = image.SaveToFile(path.c_str(), fp.get(), Image::DEFAULT_SAVE_QUALITY, &error);
      if (!result)
        ERROR_LOG("Failed to save screenshot to '{}': '{}'", Path::GetFileName(path), error.GetDescription());
    }

    return result;
  });
}

void Host::OpenURL(std::string_view url)
{
  //
}

std::string Host::GetClipboardText()
{
  return std::string();
}

bool Host::CopyTextToClipboard(std::string_view text)
{
  return false;
}

static TinyString FormatDateOrTime(const char* format, std::time_t timestamp)
{
  TinyString ret;
  if (const std::optional<std::tm> ltime = Common::LocalTime(timestamp))
    ret.resize(static_cast<u32>(std::strftime(ret.data(), ret.buffer_size(), format, &ltime.value())));
  else
    ret = "Invalid";

  return ret;
}

TinyString Host::FormatDate(std::time_t timestamp, bool long_format)
{
  return FormatDateOrTime(long_format ? "%A %B %e %Y" : "%x", timestamp);
}

TinyString Host::FormatTime(std::time_t timestamp, bool long_format)
{
  return FormatDateOrTime("%X", timestamp);
}

TinyString Host::FormatDateTime(std::time_t timestamp, bool long_format)
{
  return FormatDateOrTime(long_format ? "%c" : "%X %x", timestamp);
}

void Host::SetMouseMode(bool relative, bool hide_cursor)
{
  // noop
}

void Host::OnAchievementsLoginRequested(Achievements::LoginRequestReason reason)
{
  // noop
}

void Host::OnAchievementsLoginSuccess(const char* username, u32 points, u32 casual_points, u32 unread_messages)
{
  // noop
}

void Host::OnAchievementsActiveChanged(bool active)
{
  // noop
}

void Host::OnAchievementsHardcoreModeChanged(bool enabled)
{
  // noop
}

#ifdef RC_CLIENT_SUPPORTS_RAINTEGRATION

void Host::OnRAIntegrationMenuChanged()
{
  // noop
}

#endif

const char* Host::GetDefaultFullscreenUITheme()
{
  return "";
}

void Host::OnInputDeviceConnected(InputBindingKey key, std::string_view identifier, std::string_view device_name)
{
  // noop
}

void Host::OnInputDeviceDisconnected(InputBindingKey key, std::string_view identifier)
{
  // noop
}

std::optional<WindowInfo> Host::GetTopLevelWindowInfo()
{
  return std::nullopt;
}

void Host::RefreshGameListAsync(bool invalidate_cache)
{
  // noop
}

void Host::CancelGameListRefresh()
{
  // noop
}

void Host::OnGameListEntriesChanged(std::span<const u32> changed_indices)
{
  // noop
}

static void SignalHandler(int signal)
{
  std::signal(signal, SIG_DFL);

  // MacOS is missing std::quick_exit() despite it being C++11...
#ifndef __APPLE__
  std::quick_exit(1);
#else
  _Exit(1);
#endif
}

void RegTestHost::HookSignals()
{
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

#ifndef _WIN32
  // Ignore SIGCHLD by default on Linux, since we kick off aplay asynchronously.
  struct sigaction sa_chld = {};
  sigemptyset(&sa_chld.sa_mask);
  sa_chld.sa_handler = SIG_IGN;
  sa_chld.sa_flags = SA_RESTART | SA_NOCLDSTOP | SA_NOCLDWAIT;
  sigaction(SIGCHLD, &sa_chld, nullptr);
#endif
}

void RegTestHost::DumpSystemStateHashes()
{
  Error error;
  std::string state_hash, ram_hash, spu_ram_hash;

  INFO_LOG("Hashes after {} frames:", GetFramesExecuted());

  // don't save full state on gpu dump, it's not going to be complete...
  if (!System::IsReplayingGPUDump())
  {
    DynamicHeapArray<u8> state_data(System::GetMaxSaveStateSize(false, false));
    size_t state_data_size;
    if (!System::SaveStateDataToBuffer(state_data, &state_data_size, &error))
    {
      ERROR_LOG("Failed to save system state: {}", error.GetDescription());
      return;
    }

    state_hash = SHA256Digest::DigestToString(SHA256Digest::GetDigest(state_data.cspan(0, state_data_size)));
    ram_hash = SHA256Digest::DigestToString(SHA256Digest::GetDigest(std::span<const u8>(g_bus.ram, g_bus.ram_size)));
    spu_ram_hash = SHA256Digest::DigestToString(SHA256Digest::GetDigest(SPU::GetRAM()));
    INFO_LOG("Save State Hash: {}", state_hash);
    INFO_LOG("RAM Hash: {}", ram_hash);
    INFO_LOG("SPU RAM Hash: {}", spu_ram_hash);
  }
  else
  {
    // Saving state reads back VRAM, but GPU dumps skip that above. Download it from the hardware renderers, and wait
    // for the software renderer to finish drawing.
    GPUBackendReadVRAMCommand* cmd = GPUBackend::NewReadVRAMCommand();
    cmd->x = 0;
    cmd->y = 0;
    cmd->width = VRAM_WIDTH;
    cmd->height = Truncate16(GPU::GetVRAMHeight());
    GPUBackend::PushCommandAndSync(cmd, false);
  }

  const std::string vram_hash = SHA256Digest::DigestToString(SHA256Digest::GetDigest(
    std::span<const u8>(reinterpret_cast<const u8*>(g_vram), VRAM_WIDTH * GPU::GetVRAMHeight() * sizeof(u16))));
  INFO_LOG("VRAM Hash: {}", vram_hash);

  if (!s_locals.json.IsOpen())
    return;

  JSONFileWriter& json = s_locals.json;
  json.StartObject();
  json.Key("type");
  json.String("hash");
  json.Key("frame");
  json.UInt(GetFramesExecuted());
  if (!state_hash.empty())
  {
    json.Key("state");
    json.String(state_hash);
    json.Key("ram");
    json.String(ram_hash);
    json.Key("spuram");
    json.String(spu_ram_hash);
  }
  json.Key("vram");
  json.String(vram_hash);
  json.EndObject();
  json.Flush();
}

void RegTestHost::InitializeEarlyConsole()
{
  const bool was_console_enabled = Log::IsConsoleOutputEnabled();
  if (!was_console_enabled)
  {
    Log::SetConsoleOutputParams(true);
    Log::SetLogLevel(Log::Level::Info);
  }
}

void RegTestHost::PrintCommandLineVersion()
{
  InitializeEarlyConsole();
  std::fprintf(stderr, "DuckStation Regression Test Runner Version %s (%s)\n", g_scm_tag_str, g_scm_branch_str);
  std::fprintf(stderr, "https://github.com/stenzek/duckstation\n");
  std::fprintf(stderr, "\n");
}

void RegTestHost::PrintCommandLineHelp(const char* progname)
{
  InitializeEarlyConsole();
  PrintCommandLineVersion();
  std::fprintf(stderr, "Usage: %s [parameters] [--] [boot filename]\n", progname);
  std::fprintf(stderr, "\n");
  std::fprintf(stderr, "  -help: Displays this information and exits.\n");
  std::fprintf(stderr, "  -version: Displays version information and exits.\n");
  std::fprintf(stderr, "  -dumpdir: Set frame dump base directory (will be dumped to basedir/gametitle).\n");
  std::fprintf(stderr, "  -dumpinterval: Dumps every N frames.\n");
  std::fprintf(stderr, "  -frames: Sets the number of frames to execute.\n");
  std::fprintf(stderr, "  -input <frame>:<pad>:<binding>:<value>: Sets binding (e.g. Cross) on pad (1-8) to value\n"
                       "    (0-1, scaled by stick sensitivity for axes) after frame completes. Frame 0 is before\n"
                       "    execution, after any save state is loaded. Can be repeated.\n");
  std::fprintf(stderr,
               "  -dump <frame>:<type>:<path>: Dumps state, ram, vram or spuram to path after frame completes,\n"
               "    before any inputs for that frame are applied. The path for vram must end in .png or .bin.\n"
               "    Can be repeated.\n");
  std::fprintf(stderr, "  -disc <frame>:<path>: Changes the disc to path after frame completes. Can be repeated.\n");
  std::fprintf(stderr,
               "  -capture <video|audio|both>:<path>: Captures video, audio or both to path. The container is\n"
               "    chosen from the extension (e.g. .mp4, .mkv, .wav). Use -setting MediaCapture/<key>=<value>\n"
               "    for codec, bitrate and size options.\n");
  std::fprintf(stderr, "  -capturerange <start>-<end>: Only captures after frame <start> completes until frame <end>\n"
                       "    completes. Frame 0 is before execution.\n");
  std::fprintf(stderr, "  -hashinterval <frames>: Hashes system state every N frames, as well as at the end.\n");
  std::fprintf(stderr,
               "  -jsonout <path>: Writes hashes, trace points and the result to path, one JSON object per line.\n"
               "    A missing \"end\" record means that the runner did not exit cleanly.\n");
  std::fprintf(stderr,
               "  -tracepoint <pc>:<item>[,<item>...]: Each time the CPU is about to execute the instruction at\n"
               "    <pc>, writes the items to the -jsonout file. An item is a register name (e.g. v0), or\n"
               "    <address>+<size> or <register>+<size> for memory. Numbers are hex, use a 0x prefix for\n"
               "    addresses which are also register names. Memory is written in memory order, or null if\n"
               "    unreadable. Only the blocks containing <pc> are interpreted. Can be repeated with different\n"
               "    <pc> values.\n");
  std::fprintf(stderr,
               "  -watch <address>:<item>[,<item>...]: Like -tracepoint, but each time the CPU is about to write\n"
               "    to exactly <address>. The record has type \"watch\", pc is the store instruction and addr is\n"
               "    <address>; items show the state before the write. Forces the interpreter when using the\n"
               "    cached interpreter.\n");
  std::fprintf(stderr,
               "  -readwatch <address>:<item>[,<item>...]: Like -watch, but each time the CPU is about to read\n"
               "    from exactly <address>. The record has type \"readwatch\", pc is the load instruction.\n");
  std::fprintf(stderr, "  -state <path>: Loads the specified save state after booting.\n");
  std::fprintf(stderr, "  -log <level>: Sets the log level. Defaults to info.\n");
  std::fprintf(stderr, "  -console: Enables console logging output.\n");
  std::fprintf(stderr, "  -pgxp: Enables PGXP.\n");
  std::fprintf(stderr, "  -pgxp-cpu: Forces PGXP CPU mode.\n");
  std::fprintf(stderr,
               "  -pgxptrace <start>-<end>:<path>: Writes native and precise positions of all vertices to path, after\n"
               "    frame <start> completes until frame <end> completes. Requires building with ENABLE_PGXP_TRACING.\n"
               "    Can be read with scripts/pgxp_vertex_log.py.\n");
  std::fprintf(stderr,
               "  -pgxptracevalues: Also writes all instructions which use PGXP values, about 15 MB per frame.\n"
               "    Requires one of the interpreters.\n");
  std::fprintf(stderr, "  -renderer <renderer>: Sets the graphics renderer. Default to software. Null drops all GPU\n"
                       "    commands, for benchmarking; frame, VRAM, state and video dumps are not supported.\n");
  std::fprintf(stderr, "  -upscale <multiplier>: Enables upscaled rendering at the specified multiplier.\n");
  std::fprintf(stderr, "  -setting <section>/<key>=<value>: Sets a setting, e.g. GPU/ResolutionScale=2.\n");
  std::fprintf(stderr, "  --: Signals that no more arguments will follow and the remaining\n"
                       "    parameters make up the filename. Use when the filename contains\n"
                       "    spaces or starts with a dash.\n");
  std::fprintf(stderr, "\n");
  std::fprintf(stderr,
               "Exit codes: 0 on success, %d if the game did not start, %d if stopped before all frames were\n"
               "run (e.g. paused by a breakpoint), anything else is a failure.\n",
               EXIT_GAME_NOT_STARTED, EXIT_STOPPED_EARLY);
  std::fprintf(stderr, "\n");
}

static std::optional<SystemBootParameters>& AutoBoot(std::optional<SystemBootParameters>& autoboot)
{
  if (!autoboot)
    autoboot.emplace();

  return autoboot;
}

bool RegTestHost::ParseCommandLineParameters(int argc, char* argv[], std::optional<SystemBootParameters>& autoboot)
{
  bool no_more_args = false;
  for (int i = 1; i < argc; i++)
  {
    if (!no_more_args)
    {
#define CHECK_ARG(str) !std::strcmp(argv[i], str)
#define CHECK_ARG_PARAM(str) (!std::strcmp(argv[i], str) && ((i + 1) < argc))

      if (CHECK_ARG("-help"))
      {
        PrintCommandLineHelp(argv[0]);
        return false;
      }
      else if (CHECK_ARG("-version"))
      {
        PrintCommandLineVersion();
        return false;
      }
      else if (CHECK_ARG_PARAM("-dumpdir"))
      {
        s_locals.dump_base_directory = argv[++i];
        if (s_locals.dump_base_directory.empty())
        {
          ERROR_LOG("Invalid dump directory specified.");
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-dumpinterval"))
      {
        s_locals.frame_dump_interval = StringUtil::FromCharsExact<u32>(argv[++i]).value_or(0);
        if (s_locals.frame_dump_interval <= 0)
        {
          ERROR_LOG("Invalid dump interval specified: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-state"))
      {
        AutoBoot(autoboot)->save_state = argv[++i];
        continue;
      }
      else if (CHECK_ARG_PARAM("-frames"))
      {
        s_locals.frames_to_run = StringUtil::FromCharsExact<u32>(argv[++i]).value_or(0);
        if (s_locals.frames_to_run == 0)
        {
          ERROR_LOG("Invalid frame count specified: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-input"))
      {
        const std::vector<std::string_view> fields = StringUtil::SplitString(argv[++i], ':', false);
        std::optional<u32> frame, pad;
        std::optional<float> value;
        if (fields.size() == 4)
        {
          frame = StringUtil::FromCharsExact<u32>(fields[0]);
          pad = StringUtil::FromCharsExact<u32>(fields[1]);
          value = StringUtil::FromCharsExact<float>(fields[3]);
        }
        if (!frame.has_value() || !pad.has_value() || pad.value() == 0 || pad.value() > NUM_CONTROLLER_AND_CARD_PORTS ||
            fields[2].empty() || !value.has_value() || !(value.value() >= 0.0f && value.value() <= 1.0f))
        {
          ERROR_LOG("Invalid input: {}", argv[i]);
          return false;
        }

        s_locals.scheduled_inputs.push_back({frame.value(), pad.value() - 1, std::string(fields[2]), 0, value.value()});
        continue;
      }
      else if (CHECK_ARG_PARAM("-tracepoint"))
      {
        if (!ParseTracePoint(argv[++i], CPU::BreakpointType::Execute))
          return false;

        continue;
      }
      else if (CHECK_ARG_PARAM("-watch"))
      {
        if (!ParseTracePoint(argv[++i], CPU::BreakpointType::Write))
          return false;

        continue;
      }
      else if (CHECK_ARG_PARAM("-readwatch"))
      {
        if (!ParseTracePoint(argv[++i], CPU::BreakpointType::Read))
          return false;

        continue;
      }
      else if (CHECK_ARG_PARAM("-jsonout"))
      {
        s_locals.json_path = argv[++i];
        continue;
      }
      else if (CHECK_ARG_PARAM("-dump"))
      {
        if (!ParseScheduledDump(argv[++i]))
        {
          ERROR_LOG("Invalid dump: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-disc"))
      {
        if (!ParseScheduledDisc(argv[++i]))
        {
          ERROR_LOG("Invalid disc: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-capture"))
      {
        // <mode>:<path>, path can contain colons
        const std::string_view spec = argv[++i];
        const std::string_view::size_type path_pos = spec.find(':');
        const std::string_view mode = spec.substr(0, path_pos);
        if (path_pos != std::string_view::npos && path_pos + 1 < spec.size())
        {
          if (mode == "video")
            s_locals.capture_mode = MediaCaptureMode::VideoOnly;
          else if (mode == "audio")
            s_locals.capture_mode = MediaCaptureMode::AudioOnly;
          else if (mode == "both")
            s_locals.capture_mode = MediaCaptureMode::AudioAndVideo;
        }
        if (!s_locals.capture_mode.has_value())
        {
          ERROR_LOG("Invalid capture: {}", spec);
          return false;
        }

        s_locals.capture_path = spec.substr(path_pos + 1);
        continue;
      }
      else if (CHECK_ARG_PARAM("-capturerange"))
      {
        if (!ParseFrameRange(argv[++i], &s_locals.capture_start, &s_locals.capture_end))
        {
          ERROR_LOG("Invalid capture range: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-pgxptrace"))
      {
        if (!ParsePGXPTrace(argv[++i]))
        {
          ERROR_LOG("Invalid PGXP trace: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG("-pgxptracevalues"))
      {
        s_locals.pgxp_trace_values = true;
        continue;
      }
      else if (CHECK_ARG_PARAM("-hashinterval"))
      {
        s_locals.hash_interval = StringUtil::FromCharsExact<u32>(argv[++i]).value_or(0);
        if (s_locals.hash_interval == 0)
        {
          ERROR_LOG("Invalid hash interval specified: {}", argv[i]);
          return false;
        }

        continue;
      }
      else if (CHECK_ARG_PARAM("-log"))
      {
        std::optional<Log::Level> level = Settings::ParseLogLevelName(argv[++i]);
        if (!level.has_value())
        {
          ERROR_LOG("Invalid log level specified.");
          return false;
        }

        Log::SetLogLevel(level.value());
        Core::SetBaseStringSettingValue(Settings::LOGGING_SECTION_NAME, "LogLevel",
                                        Settings::GetLogLevelName(level.value()));
        continue;
      }
      else if (CHECK_ARG("-console"))
      {
        Log::SetConsoleOutputParams(true);
        Core::SetBaseBoolSettingValue(Settings::LOGGING_SECTION_NAME, "LogToConsole", true);
        continue;
      }
      else if (CHECK_ARG_PARAM("-renderer"))
      {
        std::optional<GPURenderer> renderer = Settings::ParseRendererName(argv[++i]);
        if (!renderer.has_value())
        {
          ERROR_LOG("Invalid renderer specified.");
          return false;
        }

        Core::SetBaseStringSettingValue(Settings::GPU_SECTION_NAME, "Renderer",
                                        Settings::GetRendererName(renderer.value()));
        continue;
      }
      else if (CHECK_ARG_PARAM("-upscale"))
      {
        const u32 upscale = StringUtil::FromCharsExact<u32>(argv[++i]).value_or(0);
        if (upscale == 0)
        {
          ERROR_LOG("Invalid upscale value.");
          return false;
        }

        INFO_LOG("Setting upscale to {}.", upscale);
        Core::SetBaseIntSettingValue(Settings::GPU_SECTION_NAME, "ResolutionScale", static_cast<s32>(upscale));
        continue;
      }
      else if (CHECK_ARG_PARAM("-cpu"))
      {
        const std::optional<CPUExecutionMode> cpu = Settings::ParseCPUExecutionMode(argv[++i]);
        if (!cpu.has_value())
        {
          ERROR_LOG("Invalid CPU execution mode.");
          return false;
        }

        INFO_LOG("Setting CPU execution mode to {}.", Settings::GetCPUExecutionModeName(cpu.value()));
        Core::SetBaseStringSettingValue(Settings::CPU_SECTION_NAME, "ExecutionMode",
                                        Settings::GetCPUExecutionModeName(cpu.value()));
        continue;
      }
      else if (CHECK_ARG("-pgxp"))
      {
        INFO_LOG("Enabling PGXP.");
        Core::SetBaseBoolSettingValue(Settings::GPU_SECTION_NAME, "PGXPEnable", true);
        continue;
      }
      else if (CHECK_ARG("-pgxp-cpu"))
      {
        INFO_LOG("Enabling PGXP CPU mode.");
        Core::SetBaseBoolSettingValue(Settings::GPU_SECTION_NAME, "PGXPEnable", true);
        Core::SetBaseStringSettingValue(Settings::GPU_SECTION_NAME, "PGXPCPU",
                                        Settings::GetSettingOverrideModeName(SettingOverrideMode::Enabled));
        continue;
      }
      else if (CHECK_ARG_PARAM("-setting"))
      {
        const std::string_view setting = argv[++i];
        const std::string_view::size_type value_pos = setting.find('=');
        const std::string_view::size_type key_pos = setting.rfind('/', value_pos);
        if (key_pos == 0 || key_pos == std::string_view::npos || value_pos == std::string_view::npos ||
            value_pos == (key_pos + 1))
        {
          ERROR_LOG("Invalid setting '{}', expected <section>/<key>=<value>.", setting);
          return false;
        }

        const std::string section(setting.substr(0, key_pos));
        const std::string key(setting.substr(key_pos + 1, value_pos - key_pos - 1));
        const std::string value(setting.substr(value_pos + 1));
        INFO_LOG("Setting {}/{} to '{}'.", section, key, value);
        Core::SetBaseStringSettingValue(section.c_str(), key.c_str(), value.c_str());
        continue;
      }
      else if (CHECK_ARG("--"))
      {
        no_more_args = true;
        continue;
      }
      else if (argv[i][0] == '-')
      {
        ERROR_LOG("Unknown parameter: '{}'", argv[i]);
        return false;
      }

#undef CHECK_ARG
#undef CHECK_ARG_PARAM
    }

    if (autoboot && !autoboot->path.empty())
      autoboot->path += ' ';
    AutoBoot(autoboot)->path += argv[i];
  }

  std::ranges::stable_sort(s_locals.scheduled_inputs, {}, &ScheduledInput::frame);
  return true;
}

bool RegTestHost::SetNewDataRoot(const std::string& filename)
{
  if (!s_locals.dump_base_directory.empty())
  {
    std::string game_subdir = Path::SanitizeFileName(Path::GetFileTitle(filename));
    INFO_LOG("Writing to subdirectory '{}'", game_subdir);

    std::string dump_directory = Path::Combine(s_locals.dump_base_directory, game_subdir);
    if (!FileSystem::DirectoryExists(dump_directory.c_str()))
    {
      INFO_LOG("Creating directory '{}'...", dump_directory);
      if (!FileSystem::CreateDirectory(dump_directory.c_str(), true))
        Panic("Failed to create dump directory.");
    }

    // Switch to file logging, unless explicitly set.
    INFO_LOG("Dumping frames to '{}'...", dump_directory);

    const auto lock = Core::GetSettingsLock();
    EmuFolders::DataRoot = std::move(dump_directory);
    SettingsInterface& si = *Core::GetBaseSettingsLayer();
    if (!si.ContainsValue(Settings::LOGGING_SECTION_NAME, "LogToFile"))
      si.SetBoolValue(Settings::LOGGING_SECTION_NAME, "LogToFile", true);
    Settings::UpdateLogConfig(si);
  }

  return true;
}

std::string RegTestHost::GetFrameDumpPath(u32 frame)
{
  return Path::Combine(EmuFolders::DataRoot, fmt::format("frame_{:05d}.png", frame));
}

int main(int argc, char* argv[])
{
  using namespace RegTestHost;

  CrashHandler::Install(&Bus::CleanupMemoryMap);

  Error error;
  if (!Core::PerformEarlyHardwareChecks(&error))
  {
    std::fprintf(stderr, "ERROR: PerformEarlyHardwareChecks() failed: %s\n", error.GetDescription().c_str());
    return EXIT_FAILURE;
  }

  if (!InitializeFoldersAndConfig(&error))
  {
    std::fprintf(stderr, "ERROR: Failed to initialize config: %s\n", error.GetDescription().c_str());
    return EXIT_FAILURE;
  }

  if (!Core::ProcessStartup(&error))
  {
    std::fprintf(stderr, "ERROR: ProcessStartup() failed: %s\n", error.GetDescription().c_str());
    return EXIT_FAILURE;
  }

  std::optional<SystemBootParameters> autoboot;
  if (!ParseCommandLineParameters(argc, argv, autoboot))
    return EXIT_FAILURE;

  if (!autoboot || autoboot->path.empty())
  {
    ERROR_LOG("No boot path specified.");
    return EXIT_FAILURE;
  }

  if (!SetNewDataRoot(autoboot->path) || !OpenJSONFile())
    return EXIT_FAILURE;

  s_locals.frames_remaining = s_locals.frames_to_run;
  s_locals.core_thread_handle = Threading::ThreadHandle::GetForCallingThread();
  if (!Core::CoreThreadInitialize(&error))
  {
    ERROR_LOG("CoreThreadInitialize() failed: {}", error.GetDescription());
    return EXIT_FAILURE;
  }

  HookSignals();

  int result = EXIT_FAILURE;
  const char* result_name = "setup_failed";
  double elapsed_time_ms = 0.0;
  bool is_gpu_dump = false;
  INFO_LOG("Trying to boot '{}'...", autoboot->path);
  if (System::BootSystem(std::move(autoboot.value()), &error) != System::BootResult::Success)
  {
    ERROR_LOG("Failed to boot system: {}", error.GetDescription());
    result_name = "boot_failed";
    goto cleanup;
  }

  is_gpu_dump = System::IsReplayingGPUDump();
  if (is_gpu_dump && !s_locals.dump_base_directory.empty())
  {
    INFO_LOG("Replaying GPU dump, dumping all frames.");
    s_locals.frame_dump_interval = 1;
    s_locals.frames_to_run = static_cast<u32>(System::GetGPUDumpFrameCount());
    s_locals.frames_remaining = s_locals.frames_to_run;
  }

  // The null renderer never writes VRAM, so anything derived from it would be garbage.
  if (g_settings.gpu_renderer == GPURenderer::Null &&
      (s_locals.frame_dump_interval > 0 ||
       std::ranges::any_of(s_locals.scheduled_dumps,
                           [](const ScheduledDump& dump) { return (dump.type == "vram" || dump.type == "state"); }) ||
       (s_locals.capture_mode.has_value() && s_locals.capture_mode.value() != MediaCaptureMode::AudioOnly)))
  {
    ERROR_LOG("Frame, VRAM, state and video dumps are not supported with the null renderer.");
    System::ShutdownSystem(false);
    goto cleanup;
  }

  if (s_locals.frame_dump_interval > 0)
  {
    if (s_locals.dump_base_directory.empty())
    {
      ERROR_LOG("Dump directory not specified.");
      goto cleanup;
    }

    INFO_LOG("Dumping every {}th frame to '{}'.", s_locals.frame_dump_interval, s_locals.dump_base_directory);
  }

  if (!s_locals.scheduled_inputs.empty() && s_locals.scheduled_inputs.back().frame >= s_locals.frames_to_run)
  {
    ERROR_LOG("Input frame {} must be less than the run length {}.", s_locals.scheduled_inputs.back().frame,
              s_locals.frames_to_run);
    System::ShutdownSystem(false);
    goto cleanup;
  }

  for (const ScheduledDump& dump : s_locals.scheduled_dumps)
  {
    if (dump.frame > s_locals.frames_to_run)
    {
      ERROR_LOG("Dump frame {} must not be greater than the run length {}.", dump.frame, s_locals.frames_to_run);
      System::ShutdownSystem(false);
      goto cleanup;
    }
  }

  for (const ScheduledDisc& disc : s_locals.scheduled_discs)
  {
    if (disc.frame >= s_locals.frames_to_run)
    {
      ERROR_LOG("Disc frame {} must be less than the run length {}.", disc.frame, s_locals.frames_to_run);
      System::ShutdownSystem(false);
      goto cleanup;
    }
  }

  if (s_locals.capture_end != 0 && !s_locals.capture_mode.has_value())
  {
    ERROR_LOG("-capturerange requires -capture.");
    System::ShutdownSystem(false);
    goto cleanup;
  }
  else if (s_locals.capture_end > s_locals.frames_to_run)
  {
    ERROR_LOG("Capture end frame {} must not be greater than the run length {}.", s_locals.capture_end,
              s_locals.frames_to_run);
    System::ShutdownSystem(false);
    goto cleanup;
  }

  if (!ResolveScheduledInputs() || !AddTracePoints() || !CheckPGXPTrace())
  {
    System::ShutdownSystem(false);
    goto cleanup;
  }

  INFO_LOG("Running for {} frames...", s_locals.frames_to_run);
  s_locals.frames_remaining = s_locals.frames_to_run;
  WriteJSONStart();
  RunScheduledDumps(0);
  RunScheduledCapture(0);
  RunScheduledDiscs(0);
  RunScheduledPGXPTrace(0);
  ApplyScheduledInputs(0);

  {
    const Timer::Value start_time = Timer::GetCurrentValue();

    s_locals.running = true;
    System::Execute();

    const Timer::Value elapsed_time = Timer::GetCurrentValue() - start_time;
    elapsed_time_ms = Timer::ConvertValueToMilliseconds(elapsed_time);
    INFO_LOG("Total execution time: {:.2f}ms, average frame time {:.2f}ms, {:.2f} FPS", elapsed_time_ms,
             elapsed_time_ms / static_cast<double>(GetFramesExecuted()),
             static_cast<double>(GetFramesExecuted()) / elapsed_time_ms * 1000.0);
  }

  result = GetRunResult(is_gpu_dump, &result_name);

cleanup:
  if (!WriteJSONEnd(result_name, elapsed_time_ms))
    result = EXIT_FAILURE;

  ProcessCoreThreadEvents();
  Core::CoreThreadShutdown();
  s_locals.core_thread_handle = {};
  Core::ProcessShutdown();
  return result;
}
