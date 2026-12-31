// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "settings.h"
#include "achievements.h"
#include "cheats.h"
#include "controller.h"
#include "core.h"
#include "game_list.h"
#include "gpu_types.h"
#include "gte_types.h"
#include "host.h"
#include "imgui_overlays.h"
#include "system.h"

#include "util/gpu_device.h"
#include "util/imgui_manager.h"
#include "util/input_manager.h"
#include "util/media_capture.h"
#include "util/postprocessing.h"
#include "util/translation.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/memmap.h"
#include "common/path.h"
#include "common/string_util.h"

#include "IconsEmoji.h"
#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <numeric>

LOG_CHANNEL(Settings);

ALIGN_TO_CACHE_LINE Settings g_settings;
ALIGN_TO_CACHE_LINE GPUSettings g_gpu_settings;

const std::array<float, 4> GPUSettings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS = {{
  15.0f, // Error
  10.0f, // Warning
  5.0f,  // Info
  2.5f,  // Quick
}};
static_assert(static_cast<size_t>(OSDMessageType::Persistent) ==
              GPUSettings::DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS.size());

GPUSettings::GPUSettings()
{
  SetPGXPDepthClearThreshold(DEFAULT_GPU_PGXP_DEPTH_THRESHOLD);
}

float GPUSettings::GetPGXPDepthClearThreshold() const
{
  return gpu_pgxp_depth_clear_threshold * static_cast<float>(GTE::MAX_Z);
}

void GPUSettings::SetPGXPDepthClearThreshold(float value)
{
  gpu_pgxp_depth_clear_threshold = value / static_cast<float>(GTE::MAX_Z);
}

#ifdef DYNAMIC_HOST_PAGE_SIZE
// See note in settings.h - 16K ends up faster with LUT because of nearby code/data.
const CPUFastmemMode Settings::DEFAULT_CPU_FASTMEM_MODE =
  (MemMap::GetRuntimePageSize() > 4096) ? CPUFastmemMode::LUT : CPUFastmemMode::MMap;
#endif

#if defined(_WIN32)
const MediaCaptureBackend Settings::DEFAULT_MEDIA_CAPTURE_BACKEND = MediaCaptureBackend::MediaFoundation;
#else
const MediaCaptureBackend Settings::DEFAULT_MEDIA_CAPTURE_BACKEND = MediaCaptureBackend::FFmpeg;
#endif

const char* const Settings::INTERFACE_SECTION_NAME = "Main";
const char* const Settings::UI_SECTION_NAME = "UI";
const char* const Settings::GPU_SECTION_NAME = "GPU";
const char* const Settings::DISPLAY_SECTION_NAME = "Display";
const char* const Settings::CONSOLE_SECTION_NAME = "Console";
const char* const Settings::CPU_SECTION_NAME = "CPU";
const char* const Settings::CDROM_SECTION_NAME = "CDROM";
const char* const Settings::AUDIO_SECTION_NAME = "Audio";
const char* const Settings::BIOS_SECTION_NAME = "BIOS";
const char* const Settings::MEMORY_CARDS_SECTION_NAME = "MemoryCards";
const char* const Settings::ACHIEVEMENTS_SECTION_NAME = "Cheevos";
const char* const Settings::HACKS_SECTION_NAME = "Hacks";
const char* const Settings::DEBUG_SECTION_NAME = "Debug";
const char* const Settings::SIO_SECTION_NAME = "SIO";
const char* const Settings::PCDRV_SECTION_NAME = "PCDrv";
const char* const Settings::PIO_SECTION_NAME = "PIO";
const char* const Settings::TEXTURE_REPLACEMENTS_SECTION_NAME = "TextureReplacements";
const char* const Settings::LOGGING_SECTION_NAME = "Logging";
const char* const Settings::CONTROLLER_PORTS_SECTION_NAME = "ControllerPorts";
const char* const Settings::HOTKEYS_SECTION_NAME = "Hotkeys";
const char* const Settings::BORDER_OVERLAY_SECTION_NAME = "BorderOverlay";
const char* const Settings::DEBUG_WINDOWS_SECTION_NAME = "DebugWindows";

std::span<const char* const> Settings::GetSectionSaveOrder()
{
  static const std::array order = {
    // clang-format off
    Cheats::PATCHES_CONFIG_SECTION,
    Cheats::CHEATS_CONFIG_SECTION,
    INTERFACE_SECTION_NAME,
    UI_SECTION_NAME,
    "AutoUpdater",
    EmuFolders::CONFIG_SECTION_NAME,
    GameList::CONFIG_SECTION_NAME,
    ACHIEVEMENTS_SECTION_NAME,
    LOGGING_SECTION_NAME,
    BIOS_SECTION_NAME,
    CONSOLE_SECTION_NAME,
    CPU_SECTION_NAME,
    GPU_SECTION_NAME,
    DISPLAY_SECTION_NAME,
    CDROM_SECTION_NAME,
    AUDIO_SECTION_NAME,
    MEMORY_CARDS_SECTION_NAME,
    TEXTURE_REPLACEMENTS_SECTION_NAME,
    MediaCapture::CONFIG_SECTION_NAME,
    PostProcessing::Config::INTERNAL_CHAIN_SECTION_NAME,
    PostProcessing::Config::DISPLAY_CHAIN_SECTION_NAME,
    BORDER_OVERLAY_SECTION_NAME,
    InputManager::SOURCES_CONFIG_SECTION,
    "SDLExtra",
    CONTROLLER_PORTS_SECTION_NAME,
    "Pad1",
    "Pad2",
    "Pad3",
    "Pad4",
    "Pad5",
    "Pad6",
    "Pad7",
    "Pad8",
    HOTKEYS_SECTION_NAME,
    PIO_SECTION_NAME,
    SIO_SECTION_NAME,
    PCDRV_SECTION_NAME,
    DEBUG_SECTION_NAME,
    DEBUG_WINDOWS_SECTION_NAME,
    HACKS_SECTION_NAME,
    // clang-format on
  };

  return order;
}

Settings::Settings()
{
  display_osd_margin = ImGuiManager::DEFAULT_SCREEN_MARGIN;
  controller_types[0] = DEFAULT_CONTROLLER_1_TYPE;
  memory_card_types[0] = DEFAULT_MEMORY_CARD_1_TYPE;
  for (u32 i = 1; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
  {
    controller_types[i] = DEFAULT_CONTROLLER_2_TYPE;
    memory_card_types[i] = DEFAULT_MEMORY_CARD_2_TYPE;
  }
}

bool Settings::HasAnyPerGameMemoryCards() const
{
  return std::ranges::any_of(memory_card_types, [](MemoryCardType t) {
    return (t == MemoryCardType::PerGame || t == MemoryCardType::PerGameTitle);
  });
}

void Settings::CPUOverclockPercentToFraction(u32 percent, u32* numerator, u32* denominator)
{
  const u32 percent_gcd = std::gcd(percent, 100);
  *numerator = percent / percent_gcd;
  *denominator = 100u / percent_gcd;
}

u32 Settings::CPUOverclockFractionToPercent(u32 numerator, u32 denominator)
{
  return (numerator * 100u) / denominator;
}

void Settings::SetCPUOverclockPercent(u32 percent)
{
  CPUOverclockPercentToFraction(std::clamp(percent, MIN_CPU_OVERCLOCK_PERCENT, MAX_CPU_OVERCLOCK_PERCENT),
                                &cpu_overclock_numerator, &cpu_overclock_denominator);
}

u32 Settings::GetCPUOverclockPercent() const
{
  return CPUOverclockFractionToPercent(cpu_overclock_numerator, cpu_overclock_denominator);
}

void Settings::UpdateOverclockActive()
{
  cpu_overclock_active = (cpu_overclock_enable && (cpu_overclock_numerator != 1 || cpu_overclock_denominator != 1));
}

SettingsAccessor::~SettingsAccessor() = default;

bool SettingsAccessor::Bool(bool value, const char* section, const char* key, bool default_value, SettingFlags flags)
{
  const SettingsInterface* si = Access(section, key, flags);
  return si ? si->GetBoolValue(section, key, default_value) : value;
}

float SettingsAccessor::Float(float value, const char* section, const char* key, float default_value,
                              SettingFlags flags)
{
  const SettingsInterface* si = Access(section, key, flags);
  return si ? si->GetFloatValue(section, key, default_value) : value;
}

float SettingsAccessor::Float(float value, const char* section, const char* key, float default_value, float min_value,
                              float max_value, SettingFlags flags)
{
  const SettingsInterface* si = Access(section, key, flags);
  return si ? std::clamp(si->GetFloatValue(section, key, default_value), min_value, max_value) : value;
}

template<typename T>
T SettingsAccessor::Int(T value, const char* section, const char* key, std::type_identity_t<T> default_value,
                        SettingFlags flags)
{
  return Int(value, section, key, default_value, std::numeric_limits<T>::min(), std::numeric_limits<T>::max(), flags);
}

template<typename T>
T SettingsAccessor::Int(T value, const char* section, const char* key, std::type_identity_t<T> default_value,
                        std::type_identity_t<T> min_value, std::type_identity_t<T> max_value, SettingFlags flags)
{
  const SettingsInterface* si = Access(section, key, flags);
  if (!si)
    return value;

  static_assert(sizeof(T) <= sizeof(u32));
  if constexpr (std::is_unsigned_v<T>)
    return static_cast<T>(std::clamp<u32>(si->GetUIntValue(section, key, default_value), min_value, max_value));
  else
    return static_cast<T>(std::clamp<s32>(si->GetIntValue(section, key, default_value), min_value, max_value));
}

template<typename T, typename ParseFunction>
T SettingsAccessor::Enum(T value, const char* section, const char* key, std::type_identity_t<T> default_value,
                         ParseFunction parse_function, SettingFlags flags)
{
  const SettingsInterface* si = Access(section, key, flags);
  return si ? parse_function(si->GetStringViewValue(section, key)).value_or(default_value) : value;
}

void SettingsAccessor::String(std::string& value, const char* section, const char* key, std::string_view default_value,
                              SettingFlags flags)
{
  if (const SettingsInterface* si = Access(section, key, flags))
    value = si->GetStringViewValue(section, key, default_value);
}

void SettingsAccessor::Key(const char* section, const char* key, SettingFlags flags)
{
  Access(section, key, flags);
}

void SettingsAccessor::Section(const char* section, SettingFlags flags)
{
  AccessSection(section, flags);
}

SettingsClearer::SettingsClearer(SettingsInterface& si, SettingFlags skip_flags) : m_si(si), m_skip_flags(skip_flags)
{
}

const SettingsInterface* SettingsClearer::Access(const char* section, const char* key, SettingFlags flags)
{
  if ((flags & m_skip_flags) == SettingFlags::None)
    m_si.DeleteValue(section, key);

  return nullptr;
}

void SettingsClearer::AccessSection(const char* section, SettingFlags flags)
{
  if ((flags & m_skip_flags) == SettingFlags::None)
    m_si.ClearSection(section);
}

SettingsCopier::SettingsCopier(SettingsInterface& dst, const SettingsInterface& src, SettingFlags skip_flags)
  : m_dst(dst), m_src(src), m_skip_flags(skip_flags)
{
}

const SettingsInterface* SettingsCopier::Access(const char* section, const char* key, SettingFlags flags)
{
  if ((flags & m_skip_flags) != SettingFlags::None)
    return nullptr;

  std::string_view value;
  if (m_src.LookupValue(section, key, &value))
    m_dst.StoreValue(section, key, value);
  else
    m_dst.DeleteValue(section, key);

  return nullptr;
}

void SettingsCopier::AccessSection(const char* section, SettingFlags flags)
{
  if ((flags & m_skip_flags) == SettingFlags::None)
    m_dst.SetKeyValueList(section, m_src.GetKeyValueList(section));
}

namespace {

class SettingsLoader final : public SettingsAccessor
{
public:
  SettingsLoader(const SettingsInterface& si, const SettingsInterface& controller_si)
    : m_si(si), m_controller_si(controller_si)
  {
  }

protected:
  const SettingsInterface* Access(const char* section, const char* key, SettingFlags flags) override
  {
    return ((flags & SettingFlags::ControllerLayer) != SettingFlags::None) ? &m_controller_si : &m_si;
  }

  void AccessSection(const char* section, SettingFlags flags) override {}

private:
  const SettingsInterface& m_si;
  const SettingsInterface& m_controller_si;
};

} // namespace

static std::optional<ControllerType> ParseControllerTypeName(std::string_view name)
{
  const ControllerInfo* cinfo = Controller::GetControllerInfo(name);
  return cinfo ? std::optional<ControllerType>(cinfo->type) : std::nullopt;
}

void Settings::Load(const SettingsInterface& si, const SettingsInterface& controller_si)
{
  SettingsLoader loader(si, controller_si);
  Serialize(loader);

  // Mute is applied through the volume, the hotkey restores it from the config.
  if (cdrom_mute_cd_audio)
    cdrom_cd_audio_volume = 0;
}

void Settings::LoadPGXPSettings(const SettingsInterface& si)
{
  SettingsLoader loader(si, si);
  SerializePGXPSettings(loader);
}

#define BOOL_SETTING(field, ...) field = intf.Bool(field, __VA_ARGS__)
#define INT_SETTING(field, ...) field = intf.Int(field, __VA_ARGS__)
#define FLOAT_SETTING(field, ...) field = intf.Float(field, __VA_ARGS__)
#define ENUM_SETTING(field, ...) field = intf.Enum(field, __VA_ARGS__)
#define STRING_SETTING(field, ...) intf.String(field, __VA_ARGS__)

void Settings::Serialize(SettingsAccessor& intf)
{
  TinyString skey;

  ENUM_SETTING(region, CONSOLE_SECTION_NAME, "Region", DEFAULT_CONSOLE_REGION, &ParseConsoleRegionName);
  ENUM_SETTING(gpu_vram_size, CONSOLE_SECTION_NAME, "VRAMSize", DEFAULT_GPU_VRAM_SIZE, &ParseGPUVRAMSize);

  FLOAT_SETTING(emulation_speed, INTERFACE_SECTION_NAME, "EmulationSpeed", 1.0f);
  FLOAT_SETTING(fast_forward_speed, INTERFACE_SECTION_NAME, "FastForwardSpeed", 0.0f);
  FLOAT_SETTING(turbo_speed, INTERFACE_SECTION_NAME, "TurboSpeed", 0.0f);
  BOOL_SETTING(fast_forward_loading, INTERFACE_SECTION_NAME, "FastForwardLoading", false);
  BOOL_SETTING(sync_to_host_refresh_rate, INTERFACE_SECTION_NAME, "SyncToHostRefreshRate", false, SettingFlags::NoCopy);
  BOOL_SETTING(inhibit_screensaver, INTERFACE_SECTION_NAME, "InhibitScreensaver", true, SettingFlags::NoCopy);
  BOOL_SETTING(pause_on_focus_loss, INTERFACE_SECTION_NAME, "PauseOnFocusLoss", false, SettingFlags::NoCopy);
  BOOL_SETTING(mute_on_focus_loss, INTERFACE_SECTION_NAME, "MuteOnFocusLoss", false, SettingFlags::NoCopy);
  BOOL_SETTING(reduce_idle_frame_rate, INTERFACE_SECTION_NAME, "ReduceIdleFrameRate", true, SettingFlags::NoCopy);
  BOOL_SETTING(pause_on_controller_disconnection, INTERFACE_SECTION_NAME, "PauseOnControllerDisconnection", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(disable_background_input, INTERFACE_SECTION_NAME, "DisableBackgroundInput", false);
  BOOL_SETTING(save_state_on_exit, INTERFACE_SECTION_NAME, "SaveStateOnExit", true, SettingFlags::NoCopy);
  BOOL_SETTING(create_save_state_backups, INTERFACE_SECTION_NAME, "CreateSaveStateBackups", DEFAULT_SAVE_STATE_BACKUPS,
               SettingFlags::NoCopy);
  BOOL_SETTING(confirm_power_off, INTERFACE_SECTION_NAME, "ConfirmPowerOff", true, SettingFlags::NoCopy);
  BOOL_SETTING(load_devices_from_save_states, INTERFACE_SECTION_NAME, "LoadDevicesFromSaveStates", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(apply_compatibility_settings, INTERFACE_SECTION_NAME, "ApplyCompatibilitySettings", true,
               SettingFlags::NoCopy);
  BOOL_SETTING(apply_game_settings, INTERFACE_SECTION_NAME, "ApplyGameSettings", true, SettingFlags::NoCopy);
  BOOL_SETTING(auto_enable_patches, INTERFACE_SECTION_NAME, "AutoEnablePatches", true);
  BOOL_SETTING(apply_patches_without_restart, INTERFACE_SECTION_NAME, "ApplyPatchesWithoutRestart", false);
  BOOL_SETTING(disable_all_enhancements, INTERFACE_SECTION_NAME, "DisableAllEnhancements", false, SettingFlags::NoCopy);
  BOOL_SETTING(enable_discord_presence, INTERFACE_SECTION_NAME, "EnableDiscordPresence", false, SettingFlags::NoCopy);
  BOOL_SETTING(rewind_enable, INTERFACE_SECTION_NAME, "RewindEnable", false);
  FLOAT_SETTING(rewind_save_frequency, INTERFACE_SECTION_NAME, "RewindFrequency", DEFAULT_REWIND_SAVE_FREQUENCY);
  INT_SETTING(rewind_buffer_size_mb, INTERFACE_SECTION_NAME, "RewindBufferSizeMB", DEFAULT_REWIND_BUFFER_SIZE_MB, 1,
              65535);
  INT_SETTING(runahead_frames, INTERFACE_SECTION_NAME, "RunaheadFrameCount", 0, 0, MAX_RUNAHEAD_FRAMES);
  BOOL_SETTING(runahead_for_analog_input, INTERFACE_SECTION_NAME, "RunaheadForAnalogInput", false);

  ENUM_SETTING(cpu_execution_mode, CPU_SECTION_NAME, "ExecutionMode", DEFAULT_CPU_EXECUTION_MODE,
               &ParseCPUExecutionMode);
  INT_SETTING(cpu_overclock_numerator, CPU_SECTION_NAME, "OverclockNumerator", 1, 1, std::numeric_limits<u32>::max());
  INT_SETTING(cpu_overclock_denominator, CPU_SECTION_NAME, "OverclockDenominator", 1, 1,
              std::numeric_limits<u32>::max());
  BOOL_SETTING(cpu_overclock_enable, CPU_SECTION_NAME, "OverclockEnable", false);

  // Hand-edited ratios aren't reduced, e.g. 16777216/16777216, and the SPU's tick divider (numerator * 768) overflows
  // a TickCount above ~2.8 million. Reduce them, and use the nearest percentage if the numerator is still too large,
  // or the ratio is below the minimum percentage.
  const u32 overclock_gcd = std::gcd(cpu_overclock_numerator, cpu_overclock_denominator);
  cpu_overclock_numerator /= overclock_gcd;
  cpu_overclock_denominator /= overclock_gcd;
  if (cpu_overclock_numerator > static_cast<u32>(std::numeric_limits<TickCount>::max() / 768) ||
      (static_cast<u64>(cpu_overclock_numerator) * 100) <
        (static_cast<u64>(cpu_overclock_denominator) * MIN_CPU_OVERCLOCK_PERCENT))
  {
    SetCPUOverclockPercent(
      static_cast<u32>(std::clamp<u64>((static_cast<u64>(cpu_overclock_numerator) * 100) / cpu_overclock_denominator,
                                       MIN_CPU_OVERCLOCK_PERCENT, MAX_CPU_OVERCLOCK_PERCENT)));
  }

  if ((static_cast<u64>(cpu_overclock_numerator) * 100) >
      (static_cast<u64>(cpu_overclock_denominator) * MAX_CPU_OVERCLOCK_PERCENT))
  {
    SetCPUOverclockPercent(MAX_CPU_OVERCLOCK_PERCENT);
  }
  UpdateOverclockActive();

  BOOL_SETTING(cpu_recompiler_memory_exceptions, CPU_SECTION_NAME, "RecompilerMemoryExceptions", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(cpu_recompiler_block_linking, CPU_SECTION_NAME, "RecompilerBlockLinking", true, SettingFlags::NoCopy);
  BOOL_SETTING(cpu_recompiler_icache, CPU_SECTION_NAME, "RecompilerICache", false, SettingFlags::NoCopy);
  ENUM_SETTING(cpu_fastmem_mode, CPU_SECTION_NAME, "FastmemMode", DEFAULT_CPU_FASTMEM_MODE, &ParseCPUFastmemMode,
               SettingFlags::NoCopy);
  BOOL_SETTING(cpu_idle_fast_forward, CPU_SECTION_NAME, "IdleFastForward", true, SettingFlags::NoCopy);
  BOOL_SETTING(cpu_idle_timeout_scale, CPU_SECTION_NAME, "IdleTimeoutScale", true, SettingFlags::NoCopy);
  ENUM_SETTING(cpu_ram_size, CPU_SECTION_NAME, "RAMSize", DEFAULT_CPU_RAM_SIZE, &ParseCPURAMSize);

  ENUM_SETTING(gpu_renderer, GPU_SECTION_NAME, "Renderer", DEFAULT_GPU_RENDERER, &ParseRendererName);
  STRING_SETTING(gpu_adapter, GPU_SECTION_NAME, "Adapter");
  INT_SETTING(gpu_resolution_scale, GPU_SECTION_NAME, "ResolutionScale", 1u);
  gpu_automatic_resolution_scale = (gpu_resolution_scale == 0);
  INT_SETTING(gpu_multisamples, GPU_SECTION_NAME, "Multisamples", 1u);
  BOOL_SETTING(gpu_use_debug_device, GPU_SECTION_NAME, "UseDebugDevice", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_use_debug_device_gpu_validation, GPU_SECTION_NAME, "UseGPUBasedValidation", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(gpu_prefer_gles_context, GPU_SECTION_NAME, "PreferGLESContext", DEFAULT_GPU_PREFER_GLES_CONTEXT,
               SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_shader_cache, GPU_SECTION_NAME, "DisableShaderCache", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_dual_source_blend, GPU_SECTION_NAME, "DisableDualSourceBlend", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_framebuffer_fetch, GPU_SECTION_NAME, "DisableFramebufferFetch", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_texture_buffers, GPU_SECTION_NAME, "DisableTextureBuffers", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_texture_copy_to_self, GPU_SECTION_NAME, "DisableTextureCopyToSelf", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_memory_import, GPU_SECTION_NAME, "DisableMemoryImport", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_raster_order_views, GPU_SECTION_NAME, "DisableRasterOrderViews", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_compute_shaders, GPU_SECTION_NAME, "DisableComputeShaders", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_disable_compressed_textures, GPU_SECTION_NAME, "DisableCompressedTextures", false,
               SettingFlags::NoCopy);
  BOOL_SETTING(gpu_per_sample_shading, GPU_SECTION_NAME, "PerSampleShading", false);
  BOOL_SETTING(gpu_use_thread, GPU_SECTION_NAME, "UseThread", true);
  INT_SETTING(gpu_max_queued_frames, GPU_SECTION_NAME, "MaxQueuedFrames", DEFAULT_GPU_MAX_QUEUED_FRAMES);
  BOOL_SETTING(gpu_use_software_renderer_for_readbacks, GPU_SECTION_NAME, "UseSoftwareRendererForReadbacks", false);
  BOOL_SETTING(gpu_scaled_interlacing, GPU_SECTION_NAME, "ScaledInterlacing", true);
  BOOL_SETTING(gpu_force_round_texcoords, GPU_SECTION_NAME, "ForceRoundTextureCoordinates", false);
  BOOL_SETTING(gpu_disable_upscaled_direct_textures, GPU_SECTION_NAME, "DisableUpscaledDirectTextures", false);
  BOOL_SETTING(gpu_filter_framebuffer_uploads, GPU_SECTION_NAME, "FilterFramebufferUploads", false);
  INT_SETTING(gpu_filter_framebuffer_uploads_minimum_width, GPU_SECTION_NAME, "FilterFramebufferUploadsMinimumWidth", 1,
              1, VRAM_WIDTH);
  INT_SETTING(gpu_filter_framebuffer_uploads_minimum_height, GPU_SECTION_NAME, "FilterFramebufferUploadsMinimumHeight",
              1, 1, VRAM_1MB_HEIGHT);
  ENUM_SETTING(gpu_texture_filter, GPU_SECTION_NAME, "TextureFilter", DEFAULT_GPU_TEXTURE_FILTER,
               &ParseTextureFilterName);
  ENUM_SETTING(gpu_sprite_texture_filter, GPU_SECTION_NAME, "SpriteTextureFilter", DEFAULT_GPU_TEXTURE_FILTER,
               &ParseTextureFilterName);
  ENUM_SETTING(gpu_dithering_mode, GPU_SECTION_NAME, "DitheringMode", DEFAULT_GPU_DITHERING_MODE,
               &ParseGPUDitheringModeName);
  ENUM_SETTING(gpu_line_detect_mode, GPU_SECTION_NAME, "LineDetectMode", DEFAULT_GPU_LINE_DETECT_MODE,
               &ParseLineDetectModeName);
  ENUM_SETTING(gpu_downsample_mode, GPU_SECTION_NAME, "DownsampleMode", DEFAULT_GPU_DOWNSAMPLE_MODE,
               &ParseDownsampleModeName);
  INT_SETTING(gpu_downsample_scale, GPU_SECTION_NAME, "DownsampleScale", 1);
  ENUM_SETTING(gpu_wireframe_mode, GPU_SECTION_NAME, "WireframeMode", DEFAULT_GPU_WIREFRAME_MODE,
               &ParseGPUWireframeMode);
  ENUM_SETTING(gpu_force_video_timing, GPU_SECTION_NAME, "ForceVideoTiming", DEFAULT_FORCE_VIDEO_TIMING_MODE,
               &ParseForceVideoTimingName);
  BOOL_SETTING(gpu_mid_frame_scanout, GPU_SECTION_NAME, "MidFrameScanout", false);
  BOOL_SETTING(gpu_disable_textures, GPU_SECTION_NAME, "DisableTextures", false);
  BOOL_SETTING(gpu_disable_vertex_lighting, GPU_SECTION_NAME, "DisableVertexLighting", false);
  BOOL_SETTING(gpu_widescreen_hack, GPU_SECTION_NAME, "WidescreenHack", false);
  gpu_widescreen_rendering = gpu_widescreen_hack;
  BOOL_SETTING(gpu_modulation_crop, GPU_SECTION_NAME, "EnableModulationCrop", false);
  BOOL_SETTING(gpu_sw_texture_cache, GPU_SECTION_NAME, "EnableSoftwareTextureCache", false);
  BOOL_SETTING(gpu_texture_cache, GPU_SECTION_NAME, "EnableTextureCache", false);
  BOOL_SETTING(display_24bit_deblocking, GPU_SECTION_NAME, "Deblocking24Bit", false);
  BOOL_SETTING(display_24bit_chroma_smoothing, GPU_SECTION_NAME, "ChromaSmoothing24Bit", false);
  BOOL_SETTING(gpu_pgxp_enable, GPU_SECTION_NAME, "PGXPEnable", false);
  SerializePGXPSettings(intf);
  BOOL_SETTING(gpu_dump_fast_replay_mode, GPU_SECTION_NAME, "DumpFastReplayMode", false);
  ENUM_SETTING(display_deinterlacing_mode, GPU_SECTION_NAME, "DeinterlacingMode", DEFAULT_DISPLAY_DEINTERLACING_MODE,
               &ParseDisplayDeinterlacingMode);

  ENUM_SETTING(display_crop_mode, DISPLAY_SECTION_NAME, "CropMode", DEFAULT_DISPLAY_CROP_MODE, &ParseDisplayCropMode);
  ENUM_SETTING(display_aspect_ratio, DISPLAY_SECTION_NAME, "AspectRatio", DEFAULT_DISPLAY_ASPECT_RATIO,
               &ParseDisplayAspectRatio);
  ENUM_SETTING(display_fine_crop_mode, DISPLAY_SECTION_NAME, "FineCropMode", DEFAULT_DISPLAY_FINE_CROP_MODE,
               &ParseDisplayFineCropMode);
  INT_SETTING(display_fine_crop_amount[0], DISPLAY_SECTION_NAME, "FineCropLeft", 0);
  INT_SETTING(display_fine_crop_amount[1], DISPLAY_SECTION_NAME, "FineCropTop", 0);
  INT_SETTING(display_fine_crop_amount[2], DISPLAY_SECTION_NAME, "FineCropRight", 0);
  INT_SETTING(display_fine_crop_amount[3], DISPLAY_SECTION_NAME, "FineCropBottom", 0);
  ENUM_SETTING(display_alignment, DISPLAY_SECTION_NAME, "Alignment", DEFAULT_DISPLAY_ALIGNMENT, &ParseDisplayAlignment);
  ENUM_SETTING(display_rotation, DISPLAY_SECTION_NAME, "Rotation", DEFAULT_DISPLAY_ROTATION, &ParseDisplayRotation);
  ENUM_SETTING(display_scaling, DISPLAY_SECTION_NAME, "Scaling", DEFAULT_DISPLAY_SCALING, &ParseDisplayScaling);
  ENUM_SETTING(display_scaling_24bit, DISPLAY_SECTION_NAME, "Scaling24Bit", DEFAULT_DISPLAY_SCALING,
               &ParseDisplayScaling);
  ENUM_SETTING(display_exclusive_fullscreen_control, DISPLAY_SECTION_NAME, "ExclusiveFullscreenControl",
               SettingOverrideMode::Automatic, &ParseSettingOverrideModeName);
  ENUM_SETTING(display_screenshot_mode, DISPLAY_SECTION_NAME, "ScreenshotMode", DEFAULT_DISPLAY_SCREENSHOT_MODE,
               &ParseDisplayScreenshotMode);
  ENUM_SETTING(display_screenshot_format, DISPLAY_SECTION_NAME, "ScreenshotFormat", DEFAULT_DISPLAY_SCREENSHOT_FORMAT,
               &ParseDisplayScreenshotFormat);
  ENUM_SETTING(display_screenshot_filename_format, DISPLAY_SECTION_NAME, "ScreenshotFileNameFormat",
               DEFAULT_DISPLAY_SCREENSHOT_FILENAME_FORMAT, &ParseCaptureFileNameFormat);
  INT_SETTING(display_screenshot_quality, DISPLAY_SECTION_NAME, "ScreenshotQuality", DEFAULT_DISPLAY_SCREENSHOT_QUALITY,
              1, 100);
  BOOL_SETTING(display_optimal_frame_pacing, DISPLAY_SECTION_NAME, "OptimalFramePacing", DEFAULT_OPTIMAL_FRAME_PACING);
  BOOL_SETTING(display_pre_frame_sleep, DISPLAY_SECTION_NAME, "PreFrameSleep", false);
  FLOAT_SETTING(display_pre_frame_sleep_buffer, DISPLAY_SECTION_NAME, "PreFrameSleepBuffer",
                DEFAULT_DISPLAY_PRE_FRAME_SLEEP_BUFFER);
  BOOL_SETTING(display_skip_presenting_duplicate_frames, DISPLAY_SECTION_NAME, "SkipPresentingDuplicateFrames", false);
  BOOL_SETTING(display_vsync, DISPLAY_SECTION_NAME, "VSync", false);
  ENUM_SETTING(display_mailbox_presentation, DISPLAY_SECTION_NAME, "MailboxPresentation",
               SettingOverrideMode::Automatic, &ParseSettingOverrideModeName);
  BOOL_SETTING(display_force_4_3_for_24bit, DISPLAY_SECTION_NAME, "Force4_3For24Bit", false);
  INT_SETTING(display_active_start_offset, DISPLAY_SECTION_NAME, "ActiveStartOffset", 0, SettingFlags::NoCopy);
  INT_SETTING(display_active_end_offset, DISPLAY_SECTION_NAME, "ActiveEndOffset", 0, SettingFlags::NoCopy);
  INT_SETTING(display_line_start_offset, DISPLAY_SECTION_NAME, "LineStartOffset", 0, SettingFlags::NoCopy);
  INT_SETTING(display_line_end_offset, DISPLAY_SECTION_NAME, "LineEndOffset", 0, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_messages, DISPLAY_SECTION_NAME, "ShowOSDMessages", true, SettingFlags::NoCopy);
  BOOL_SETTING(display_animate_messages, DISPLAY_SECTION_NAME, "AnimateOSDMessages", true, SettingFlags::NoCopy);
  BOOL_SETTING(display_blur_message_backgrounds, DISPLAY_SECTION_NAME, "BlurOSDMessageBackgrounds", true,
               SettingFlags::NoCopy);
  BOOL_SETTING(display_show_fps, DISPLAY_SECTION_NAME, "ShowFPS", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_speed, DISPLAY_SECTION_NAME, "ShowSpeed", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_gpu_stats, DISPLAY_SECTION_NAME, "ShowGPUStatistics", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_resolution, DISPLAY_SECTION_NAME, "ShowResolution", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_latency_stats, DISPLAY_SECTION_NAME, "ShowLatencyStatistics", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_sio_stats, DISPLAY_SECTION_NAME, "ShowSIOStatistics", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_cpu_usage, DISPLAY_SECTION_NAME, "ShowCPU", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_gpu_usage, DISPLAY_SECTION_NAME, "ShowGPU", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_frame_times, DISPLAY_SECTION_NAME, "ShowFrameTimes", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_frame_number, DISPLAY_SECTION_NAME, "ShowFrameNumber", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_status_indicators, DISPLAY_SECTION_NAME, "ShowStatusIndicators", true,
               SettingFlags::NoCopy);
  BOOL_SETTING(display_show_inputs, DISPLAY_SECTION_NAME, "ShowInputs", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_show_enhancements, DISPLAY_SECTION_NAME, "ShowEnhancements", false, SettingFlags::NoCopy);
  BOOL_SETTING(display_auto_resize_window, DISPLAY_SECTION_NAME, "AutoResizeWindow", false);
  FLOAT_SETTING(display_osd_scale, DISPLAY_SECTION_NAME, "OSDScale", DEFAULT_OSD_SCALE, SettingFlags::NoCopy);
  FLOAT_SETTING(display_osd_margin, DISPLAY_SECTION_NAME, "OSDMargin", ImGuiManager::DEFAULT_SCREEN_MARGIN, 0.0f,
                std::numeric_limits<float>::max(), SettingFlags::NoCopy);

  for (size_t i = 0; i < display_osd_message_duration.size(); i++)
  {
    skey.format("OSD{}Duration", GetDisplayOSDMessageTypeName(static_cast<OSDMessageType>(i)));
    FLOAT_SETTING(display_osd_message_duration[i], DISPLAY_SECTION_NAME, skey.c_str(),
                  DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS[i], SettingFlags::NoCopy);
  }
  ENUM_SETTING(display_osd_message_location, DISPLAY_SECTION_NAME, "OSDMessageLocation", DEFAULT_OSD_MESSAGE_LOCATION,
               &ParseNotificationLocation, SettingFlags::NoCopy);

  ENUM_SETTING(save_state_compression, INTERFACE_SECTION_NAME, "SaveStateCompression",
               DEFAULT_SAVE_STATE_COMPRESSION_MODE, &ParseSaveStateCompressionModeName, SettingFlags::NoCopy);

  INT_SETTING(cdrom_readahead_sectors, CDROM_SECTION_NAME, "ReadaheadSectors", DEFAULT_CDROM_READAHEAD_SECTORS,
              SettingFlags::NoCopy);
  INT_SETTING(cdrom_physical_readahead_sectors, CDROM_SECTION_NAME, "PhysicalReadaheadSectors",
              DEFAULT_CDROM_PHYSICAL_READAHEAD_SECTORS, SettingFlags::NoCopy);
  ENUM_SETTING(cdrom_mechacon_version, CDROM_SECTION_NAME, "MechaconVersion", DEFAULT_CDROM_MECHACON_VERSION,
               &ParseCDROMMechVersionName, SettingFlags::NoCopy);
  BOOL_SETTING(cdrom_region_check, CDROM_SECTION_NAME, "RegionCheck", false, SettingFlags::NoCopy);
  BOOL_SETTING(cdrom_subq_skew, CDROM_SECTION_NAME, "SubQSkew", false, SettingFlags::NoCopy);
  BOOL_SETTING(cdrom_load_image_to_ram, CDROM_SECTION_NAME, "LoadImageToRAM", false);
  BOOL_SETTING(cdrom_load_image_patches, CDROM_SECTION_NAME, "LoadImagePatches", false);
  BOOL_SETTING(cdrom_mute_cd_audio, CDROM_SECTION_NAME, "MuteCDAudio", false);
  INT_SETTING(cdrom_cd_audio_volume, CDROM_SECTION_NAME, "CDAudioVolume", 100, 0, 200);
  BOOL_SETTING(cdrom_auto_disc_change, CDROM_SECTION_NAME, "AutoDiscChange", false);
  INT_SETTING(cdrom_read_speedup, CDROM_SECTION_NAME, "ReadSpeedup", 1);
  INT_SETTING(cdrom_seek_speedup, CDROM_SECTION_NAME, "SeekSpeedup", 1);
  INT_SETTING(cdrom_max_seek_speedup_cycles, CDROM_SECTION_NAME, "MaxSeekSpeedupCycles",
              DEFAULT_CDROM_MAX_SEEK_SPEEDUP_CYCLES, 1, MAX_CDROM_MAX_SEEK_SPEEDUP_CYCLES, SettingFlags::NoCopy);
  INT_SETTING(cdrom_max_read_speedup_cycles, CDROM_SECTION_NAME, "MaxReadSpeedupCycles",
              DEFAULT_CDROM_MAX_READ_SPEEDUP_CYCLES, 1, MAX_CDROM_MAX_READ_SPEEDUP_CYCLES, SettingFlags::NoCopy);
  BOOL_SETTING(mdec_disable_cdrom_speedup, CDROM_SECTION_NAME, "DisableSpeedupOnMDEC", false, SettingFlags::NoCopy);

  ENUM_SETTING(audio_backend, AUDIO_SECTION_NAME, "Backend", AudioStream::DEFAULT_BACKEND,
               &AudioStream::ParseBackendName);
  STRING_SETTING(audio_driver, AUDIO_SECTION_NAME, "Driver");
  STRING_SETTING(audio_output_device, AUDIO_SECTION_NAME, "OutputDevice");
  ENUM_SETTING(audio_stretch_mode, AUDIO_SECTION_NAME, "StretchMode", DEFAULT_AUDIO_STRETCH_MODE,
               &ParseAudioStretchMode);
  INT_SETTING(audio_output_latency_ms, AUDIO_SECTION_NAME, "OutputLatencyMS", DEFAULT_AUDIO_OUTPUT_LATENCY_MS);
  BOOL_SETTING(audio_output_latency_minimal, AUDIO_SECTION_NAME, "OutputLatencyMinimal",
               DEFAULT_AUDIO_OUTPUT_LATENCY_MINIMAL);
  INT_SETTING(audio_buffer_ms, AUDIO_SECTION_NAME, "BufferMS", DEFAULT_AUDIO_BUFFER_MS, 10,
              std::numeric_limits<u16>::max());
  INT_SETTING(audio_stretch_sequence_length_ms, AUDIO_SECTION_NAME, "StretchSequenceLengthMS",
              DEFAULT_AUDIO_STRETCH_SEQUENCE_LENGTH);
  INT_SETTING(audio_stretch_seekwindow_ms, AUDIO_SECTION_NAME, "StretchSeekWindowMS", DEFAULT_AUDIO_STRETCH_SEEKWINDOW);
  INT_SETTING(audio_stretch_overlap_ms, AUDIO_SECTION_NAME, "StretchOverlapMS", DEFAULT_AUDIO_STRETCH_OVERLAP);
  BOOL_SETTING(audio_stretch_use_quickseek, AUDIO_SECTION_NAME, "StretchUseQuickSeek",
               DEFAULT_AUDIO_STRETCH_USE_QUICKSEEK);
  BOOL_SETTING(audio_stretch_use_aa_filter, AUDIO_SECTION_NAME, "StretchUseAAFilter",
               DEFAULT_AUDIO_STRETCH_USE_AA_FILTER);
  ENUM_SETTING(audio_surround_mode, AUDIO_SECTION_NAME, "SurroundMode", DEFAULT_AUDIO_SURROUND_MODE,
               &AudioMatrixDecoder::ParseMode);
  BOOL_SETTING(audio_surround_lfe, AUDIO_SECTION_NAME, "SurroundLFE", DEFAULT_AUDIO_SURROUND_LFE);
  BOOL_SETTING(audio_surround_rear_ambience, AUDIO_SECTION_NAME, "SurroundRearAmbience",
               DEFAULT_AUDIO_SURROUND_REAR_AMBIENCE);
  BOOL_SETTING(audio_surround_multiband, AUDIO_SECTION_NAME, "SurroundMultiBand", DEFAULT_AUDIO_SURROUND_MULTIBAND);
  INT_SETTING(audio_output_volume, AUDIO_SECTION_NAME, "OutputVolume", 100);
  INT_SETTING(audio_fast_forward_volume, AUDIO_SECTION_NAME, "FastForwardVolume", 100);
  INT_SETTING(audio_sound_effect_volume, AUDIO_SECTION_NAME, "SoundEffectVolume", 100);
  BOOL_SETTING(audio_output_muted, AUDIO_SECTION_NAME, "OutputMuted", false);

  BOOL_SETTING(bios_tty_logging, BIOS_SECTION_NAME, "TTYLogging", false);
  BOOL_SETTING(bios_patch_fast_boot, BIOS_SECTION_NAME, "PatchFastBoot", DEFAULT_FAST_BOOT_VALUE);
  BOOL_SETTING(bios_fast_forward_boot, BIOS_SECTION_NAME, "FastForwardBoot", false);
  BOOL_SETTING(bios_reset_spu_on_game_start, BIOS_SECTION_NAME, "ResetSPUOnGameStart", false);

  ENUM_SETTING(multitap_mode, CONTROLLER_PORTS_SECTION_NAME, "MultitapMode", DEFAULT_MULTITAP_MODE,
               &ParseMultitapModeName, SettingFlags::NoCopy | SettingFlags::ControllerLayer);

  const std::array<bool, 2> mtap_enabled = Controller::GetMultitapEnabledPorts(multitap_mode);
  for (u32 pad = 0; pad < NUM_CONTROLLER_AND_CARD_PORTS; pad++)
  {
    ENUM_SETTING(controller_types[pad], Controller::GetSettingsSection(pad).c_str(), "Type",
                 (pad == 0) ? DEFAULT_CONTROLLER_1_TYPE : DEFAULT_CONTROLLER_2_TYPE, &ParseControllerTypeName,
                 SettingFlags::NoCopy | SettingFlags::ControllerLayer);
    skey.format("Card{}Type", pad + 1);
    ENUM_SETTING(memory_card_types[pad], MEMORY_CARDS_SECTION_NAME, skey.c_str(),
                 (pad == 0) ? DEFAULT_MEMORY_CARD_1_TYPE : DEFAULT_MEMORY_CARD_2_TYPE, &ParseMemoryCardTypeName);
    skey.format("Card{}Path", pad + 1);
    STRING_SETTING(memory_card_paths[pad], MEMORY_CARDS_SECTION_NAME, skey.c_str());

    // Ignore types when multitap not enabled
    if (Controller::PadIsMultitapSlot(pad) && !mtap_enabled[std::get<0>(Controller::ConvertPadToPortAndSlot(pad))])
    {
      controller_types[pad] = ControllerType::None;
      memory_card_types[pad] = MemoryCardType::None;
    }
  }

  BOOL_SETTING(memory_card_use_playlist_title, MEMORY_CARDS_SECTION_NAME, "UsePlaylistTitle", true);
  BOOL_SETTING(memory_card_fast_forward_access, MEMORY_CARDS_SECTION_NAME, "FastForwardAccess", false);

  BOOL_SETTING(achievements_enabled, ACHIEVEMENTS_SECTION_NAME, "Enabled", false);
  BOOL_SETTING(achievements_hardcore_mode, ACHIEVEMENTS_SECTION_NAME, "ChallengeMode", false);
  BOOL_SETTING(achievements_encore_mode, ACHIEVEMENTS_SECTION_NAME, "EncoreMode", false);
  BOOL_SETTING(achievements_spectator_mode, ACHIEVEMENTS_SECTION_NAME, "SpectatorMode", false);
  BOOL_SETTING(achievements_track_unpromoted, ACHIEVEMENTS_SECTION_NAME, "UnofficialTestMode", false);
  BOOL_SETTING(achievements_use_raintegration, ACHIEVEMENTS_SECTION_NAME, "UseRAIntegration", false);
  BOOL_SETTING(achievements_notifications, ACHIEVEMENTS_SECTION_NAME, "Notifications", true);
  BOOL_SETTING(achievements_leaderboard_notifications, ACHIEVEMENTS_SECTION_NAME, "LeaderboardNotifications", true);
  BOOL_SETTING(achievements_leaderboard_trackers, ACHIEVEMENTS_SECTION_NAME, "LeaderboardTrackers", true);
  BOOL_SETTING(achievements_sound_effects, ACHIEVEMENTS_SECTION_NAME, "SoundEffects", true);
  BOOL_SETTING(achievements_prefetch_badges, ACHIEVEMENTS_SECTION_NAME, "PrefetchBadges",
               DEFAULT_ACHIEVEMENT_BADGE_PREFETCH);
  BOOL_SETTING(achievements_rich_presence_monitor, ACHIEVEMENTS_SECTION_NAME, "RichPresenceMonitor", false);
  ENUM_SETTING(achievements_notification_location, ACHIEVEMENTS_SECTION_NAME, "NotificationLocation",
               DEFAULT_ACHIEVEMENT_NOTIFICATION_LOCATION, &ParseNotificationLocation);
  ENUM_SETTING(achievements_indicator_location, ACHIEVEMENTS_SECTION_NAME, "IndicatorLocation",
               DEFAULT_ACHIEVEMENT_INDICATOR_LOCATION, &ParseNotificationLocation);
  ENUM_SETTING(achievements_challenge_indicator_mode, ACHIEVEMENTS_SECTION_NAME, "ChallengeIndicatorMode",
               DEFAULT_ACHIEVEMENT_CHALLENGE_INDICATOR_MODE, &ParseAchievementChallengeIndicatorMode);
  ENUM_SETTING(achievements_progress_indicator_mode, ACHIEVEMENTS_SECTION_NAME, "ProgressIndicatorMode",
               DEFAULT_ACHIEVEMENT_PROGRESS_INDICATOR_MODE, &ParseAchievementProgressIndicatorMode);
  INT_SETTING(achievements_notification_duration, ACHIEVEMENTS_SECTION_NAME, "NotificationsDuration",
              DEFAULT_ACHIEVEMENT_NOTIFICATION_TIME);
  INT_SETTING(achievements_leaderboard_duration, ACHIEVEMENTS_SECTION_NAME, "LeaderboardsDuration",
              DEFAULT_LEADERBOARD_NOTIFICATION_TIME);
  INT_SETTING(achievements_notification_scale, ACHIEVEMENTS_SECTION_NAME, "NotificationScale",
              ACHIEVEMENT_NOTIFICATION_SCALE_AUTO);
  INT_SETTING(achievements_indicator_scale, ACHIEVEMENTS_SECTION_NAME, "IndicatorScale",
              ACHIEVEMENT_NOTIFICATION_SCALE_AUTO);

  INT_SETTING(dma_max_slice_cycles, HACKS_SECTION_NAME, "DMAMaxSliceCycles", DEFAULT_DMA_MAX_SLICE_CYCLES,
              SettingFlags::NoCopy);
  INT_SETTING(dma_halt_cycles, HACKS_SECTION_NAME, "DMAHaltCycles", DEFAULT_DMA_HALT_CYCLES, SettingFlags::NoCopy);
  INT_SETTING(gpu_max_run_ahead_cycles, HACKS_SECTION_NAME, "GPUMaxRunAheadCycles", DEFAULT_GPU_MAX_RUN_AHEAD_CYCLES,
              SettingFlags::NoCopy);
  BOOL_SETTING(gpu_draw_oversized_polygons, HACKS_SECTION_NAME, "DrawOversizedPolygons", false, SettingFlags::NoCopy);
  BOOL_SETTING(mdec_use_old_routines, HACKS_SECTION_NAME, "UseOldMDECRoutines", false, SettingFlags::NoCopy);
  BOOL_SETTING(spu_immediate_key_on_off, HACKS_SECTION_NAME, "SPUImmediateKeyOnOff", false, SettingFlags::NoCopy);
  BOOL_SETTING(export_shared_memory, HACKS_SECTION_NAME, "ExportSharedMemory", false, SettingFlags::NoCopy);

  BOOL_SETTING(pcsx_expansion_region_enable, DEBUG_SECTION_NAME, "PCSXExpansionRegion", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_show_vram, DEBUG_SECTION_NAME, "ShowVRAM", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_dump_cpu_to_vram_copies, DEBUG_SECTION_NAME, "DumpCPUToVRAMCopies", false, SettingFlags::NoCopy);
  BOOL_SETTING(gpu_dump_vram_to_cpu_copies, DEBUG_SECTION_NAME, "DumpVRAMToCPUCopies", false, SettingFlags::NoCopy);

  BOOL_SETTING(enable_gdb_server, DEBUG_SECTION_NAME, "EnableGDBServer", false, SettingFlags::NoCopy);
  INT_SETTING(gdb_server_port, DEBUG_SECTION_NAME, "GDBServerPort", DEFAULT_GDB_SERVER_PORT, SettingFlags::NoCopy);

  ENUM_SETTING(sio_link_mode, SIO_SECTION_NAME, "LinkMode", DEFAULT_SIO_LINK_MODE, &ParseSIOLinkModeName,
               SettingFlags::NoCopy);
  STRING_SETTING(sio_link_address, SIO_SECTION_NAME, "LinkAddress", DEFAULT_SIO_LINK_ADDRESS, SettingFlags::NoCopy);
  INT_SETTING(sio_link_port, SIO_SECTION_NAME, "LinkPort", DEFAULT_SIO_LINK_PORT, 1, 65535, SettingFlags::NoCopy);
  INT_SETTING(sio_link_latency, SIO_SECTION_NAME, "LinkLatency", DEFAULT_SIO_LINK_LATENCY, MIN_SIO_LINK_LATENCY,
              MAX_SIO_LINK_LATENCY);

  BOOL_SETTING(pcdrv_enable, PCDRV_SECTION_NAME, "Enabled", false, SettingFlags::NoCopy);
  BOOL_SETTING(pcdrv_enable_writes, PCDRV_SECTION_NAME, "EnableWrites", false, SettingFlags::NoCopy);
  STRING_SETTING(pcdrv_root, PCDRV_SECTION_NAME, "Root", {}, SettingFlags::NoCopy);
  pcdrv_root = Path::ToNativePath(pcdrv_root);

  debug_window_visibility = ImGuiManager::SerializeDebugWindowVisibility(intf, debug_window_visibility);

  BOOL_SETTING(texture_replacements.enable_texture_replacements, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "EnableTextureReplacements", false);
  BOOL_SETTING(texture_replacements.enable_vram_write_replacements, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "EnableVRAMWriteReplacements", false);
  BOOL_SETTING(texture_replacements.always_track_uploads, TEXTURE_REPLACEMENTS_SECTION_NAME, "AlwaysTrackUploads",
               false);
  BOOL_SETTING(texture_replacements.preload_textures, TEXTURE_REPLACEMENTS_SECTION_NAME, "PreloadTextures", false);
  BOOL_SETTING(texture_replacements.async_texture_loading, TEXTURE_REPLACEMENTS_SECTION_NAME, "AsyncTextureLoading",
               true);
  BOOL_SETTING(texture_replacements.dump_textures, TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpTextures", false);
  BOOL_SETTING(texture_replacements.dump_replaced_textures, TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpReplacedTextures",
               true);
  BOOL_SETTING(texture_replacements.dump_vram_writes, TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpVRAMWrites", false);

  BOOL_SETTING(texture_replacements.config.dump_texture_pages, TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpTexturePages",
               false);
  BOOL_SETTING(texture_replacements.config.dump_full_texture_pages, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "DumpFullTexturePages", false);
  BOOL_SETTING(texture_replacements.config.dump_texture_force_alpha_channel, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "DumpTextureForceAlphaChannel", false);
  BOOL_SETTING(texture_replacements.config.dump_vram_write_force_alpha_channel, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "DumpVRAMWriteForceAlphaChannel", true);
  BOOL_SETTING(texture_replacements.config.dump_c16_textures, TEXTURE_REPLACEMENTS_SECTION_NAME, "DumpC16Textures",
               false);
  BOOL_SETTING(texture_replacements.config.reduce_palette_range, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "ReducePaletteRange", true);
  BOOL_SETTING(texture_replacements.config.convert_copies_to_writes, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "ConvertCopiesToWrites", false);
  BOOL_SETTING(texture_replacements.config.replacement_scale_linear_filter, TEXTURE_REPLACEMENTS_SECTION_NAME,
               "ReplacementScaleLinearFilter", false);

  INT_SETTING(texture_replacements.config.max_hash_cache_entries, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "MaxHashCacheEntries", TextureReplacementSettings::Configuration::DEFAULT_MAX_HASH_CACHE_ENTRIES);
  INT_SETTING(texture_replacements.config.max_hash_cache_vram_usage_mb, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "MaxHashCacheVRAMUsageMB",
              TextureReplacementSettings::Configuration::DEFAULT_MAX_HASH_CACHE_VRAM_USAGE_MB);
  INT_SETTING(texture_replacements.config.max_replacement_cache_vram_usage_mb, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "MaxReplacementCacheVRAMUsage",
              TextureReplacementSettings::Configuration::DEFAULT_MAX_REPLACEMENT_CACHE_VRAM_USAGE_MB);

  INT_SETTING(texture_replacements.config.max_vram_write_splits, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "MaxVRAMWriteSplits", 0);
  INT_SETTING(texture_replacements.config.max_vram_write_coalesce_width, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "MaxVRAMWriteCoalesceWidth", 0);
  INT_SETTING(texture_replacements.config.max_vram_write_coalesce_height, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "MaxVRAMWriteCoalesceHeight", 0);

  INT_SETTING(texture_replacements.config.texture_dump_width_threshold, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "DumpTextureWidthThreshold", 16);
  INT_SETTING(texture_replacements.config.texture_dump_height_threshold, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "DumpTextureHeightThreshold", 16);
  INT_SETTING(texture_replacements.config.vram_write_dump_width_threshold, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "DumpVRAMWriteWidthThreshold", 128);
  INT_SETTING(texture_replacements.config.vram_write_dump_height_threshold, TEXTURE_REPLACEMENTS_SECTION_NAME,
              "DumpVRAMWriteHeightThreshold", 128);

  ENUM_SETTING(pio_device_type, PIO_SECTION_NAME, "DeviceType", DEFAULT_PIO_DEVICE_TYPE, &ParsePIODeviceTypeName);
  STRING_SETTING(pio_flash_image_path, PIO_SECTION_NAME, "FlashImagePath");
  BOOL_SETTING(pio_flash_write_enable, PIO_SECTION_NAME, "FlashImageWriteEnable", false);
  BOOL_SETTING(pio_switch_active, PIO_SECTION_NAME, "SwitchActive", true);
}

void Settings::SerializePGXPSettings(SettingsAccessor& intf)
{
  BOOL_SETTING(gpu_pgxp_culling, GPU_SECTION_NAME, "PGXPCulling", true);
  BOOL_SETTING(gpu_pgxp_texture_correction, GPU_SECTION_NAME, "PGXPTextureCorrection", true);
  BOOL_SETTING(gpu_pgxp_color_correction, GPU_SECTION_NAME, "PGXPColorCorrection", false);
  ENUM_SETTING(gpu_pgxp_vertex_cache_mode, GPU_SECTION_NAME, "PGXPVertexCache", SettingOverrideMode::Automatic,
               &ParseSettingOverrideModeName);
  gpu_pgxp_vertex_cache = (gpu_pgxp_vertex_cache_mode == SettingOverrideMode::Enabled);
  ENUM_SETTING(gpu_pgxp_cpu_mode, GPU_SECTION_NAME, "PGXPCPU", SettingOverrideMode::Automatic,
               &ParseSettingOverrideModeName);
  gpu_pgxp_cpu = (gpu_pgxp_cpu_mode == SettingOverrideMode::Enabled);
  ENUM_SETTING(gpu_pgxp_preserve_proj_fp_mode, GPU_SECTION_NAME, "PGXPPreserveProjFP", SettingOverrideMode::Automatic,
               &ParseSettingOverrideModeName);
  gpu_pgxp_preserve_proj_fp = (gpu_pgxp_preserve_proj_fp_mode == SettingOverrideMode::Enabled);
  FLOAT_SETTING(gpu_pgxp_tolerance, GPU_SECTION_NAME, "PGXPTolerance", -1.0f);
  BOOL_SETTING(gpu_pgxp_depth_buffer, GPU_SECTION_NAME, "PGXPDepthBuffer", false);
  BOOL_SETTING(gpu_pgxp_disable_2d, GPU_SECTION_NAME, "PGXPDisableOn2DPolygons", false);
  BOOL_SETTING(gpu_pgxp_transparent_depth, GPU_SECTION_NAME, "PGXPTransparentDepthTest", false);
  ENUM_SETTING(gpu_pgxp_normalize_depth_mode, GPU_SECTION_NAME, "PGXPNormalizeDepth",
               GPUPGXPDepthNormalizationMode::Automatic, &ParsePGXPDepthNormalizationModeName);
  gpu_pgxp_normalize_depth = (gpu_pgxp_normalize_depth_mode >= GPUPGXPDepthNormalizationMode::DepthBufferOnly);
  float depth_clear_threshold = GetPGXPDepthClearThreshold();
  FLOAT_SETTING(depth_clear_threshold, GPU_SECTION_NAME, "PGXPDepthThreshold", DEFAULT_GPU_PGXP_DEPTH_THRESHOLD);
  SetPGXPDepthClearThreshold(depth_clear_threshold);
  FLOAT_SETTING(gpu_pgxp_depth_bias, GPU_SECTION_NAME, "PGXPDepthBias", DEFAULT_GPU_PGXP_DEPTH_BIAS);
}

#undef STRING_SETTING
#undef ENUM_SETTING
#undef FLOAT_SETTING
#undef INT_SETTING
#undef BOOL_SETTING

bool Settings::TextureReplacementSettings::Configuration::operator==(const Configuration& rhs) const
{
  return (max_hash_cache_entries == rhs.max_hash_cache_entries &&
          max_hash_cache_vram_usage_mb == rhs.max_hash_cache_vram_usage_mb &&
          max_replacement_cache_vram_usage_mb == rhs.max_replacement_cache_vram_usage_mb &&
          max_vram_write_splits == rhs.max_vram_write_splits &&
          max_vram_write_coalesce_width == rhs.max_vram_write_coalesce_width &&
          max_vram_write_coalesce_height == rhs.max_vram_write_coalesce_height &&
          texture_dump_width_threshold == rhs.texture_dump_width_threshold &&
          texture_dump_height_threshold == rhs.texture_dump_height_threshold &&
          vram_write_dump_width_threshold == rhs.vram_write_dump_width_threshold &&
          vram_write_dump_height_threshold == rhs.vram_write_dump_height_threshold &&
          dump_texture_pages == rhs.dump_texture_pages && dump_full_texture_pages == rhs.dump_full_texture_pages &&
          dump_texture_force_alpha_channel == rhs.dump_texture_force_alpha_channel &&
          dump_vram_write_force_alpha_channel == rhs.dump_vram_write_force_alpha_channel &&
          dump_c16_textures == rhs.dump_c16_textures && reduce_palette_range == rhs.reduce_palette_range &&
          convert_copies_to_writes == rhs.convert_copies_to_writes &&
          replacement_scale_linear_filter == rhs.replacement_scale_linear_filter);
}

bool Settings::TextureReplacementSettings::Configuration::operator!=(const Configuration& rhs) const
{
  return !operator==(rhs);
}

bool Settings::TextureReplacementSettings::operator==(const TextureReplacementSettings& rhs) const
{
  return (enable_texture_replacements == rhs.enable_texture_replacements &&
          enable_vram_write_replacements == rhs.enable_vram_write_replacements &&
          always_track_uploads == rhs.always_track_uploads && preload_textures == rhs.preload_textures &&
          async_texture_loading == rhs.async_texture_loading && dump_textures == rhs.dump_textures &&
          dump_replaced_textures == rhs.dump_replaced_textures && dump_vram_writes == rhs.dump_vram_writes &&
          config == rhs.config);
}

bool Settings::TextureReplacementSettings::operator!=(const TextureReplacementSettings& rhs) const
{
  return !operator==(rhs);
}

std::string Settings::TextureReplacementSettings::Configuration::ExportToYAML(bool comment) const
{
  static constexpr const char CONFIG_TEMPLATE[] = R"(# DuckStation Texture Replacement Configuration
# This file allows you to set a per-game configuration for the dumping and
# replacement system, avoiding the need to use the normal per-game settings
# when moving files to a different computer. It also allows for the definition
# of texture aliases, for reducing duplicate files.
#
# All options are commented out by default. If an option is commented, the user's
# current setting will be used instead. If an option is defined in this file, it
# will always take precedence over the user's choice.

# Enables texture page dumping mode.
# Instead of tracking VRAM writes and attempting to identify the "real" size of
# textures, create sub-rectangles from pages based on how they are drawn. In
# most games, this will lead to significant duplication in dumps, and reduce
# replacement reliability. However, some games are incompatible with write
# tracking, and must use page mode.
{}DumpTexturePages: {}

# Dumps full texture pages instead of sub-rectangles.
# 256x256 pages will be dumped/replaced instead.
{}DumpFullTexturePages: {}

# Enables the dumping of direct textures (i.e. C16 format).
# Most games do not use direct textures, and when they do, it is usually for
# post-processing or FMVs. Ignoring C16 textures typically reduces garbage/false
# positive texture dumps, however, some games may require it.
{}DumpC16Textures: {}

# Reduces the size of palettes (i.e. CLUTs) to only those indices that are used.
# This can help reduce duplication and improve replacement reliability in games
# that use 8-bit textures, but do not reserve or use the full 1x256 region in
# video memory for storage of the palette. When replacing textures dumped with
# this option enabled, CPU usage on the GPU thread does increase trivially,
# however, generally it is worthwhile for the reliability improvement. Games
# that require this option include Metal Gear Solid.
{}ReducePaletteRange: {}

# Converts VRAM copies to VRAM writes, when a copy of performed into a previously
# tracked VRAM write. This is required for some games that construct animated
# textures by copying and replacing small portions of the texture with the parts
# that are animated. Generally this option will cause duplication when dumping,
# but it is required in some games, such as Final Fantasy VIII.
{}ConvertCopiesToWrites: {}

# Determines the maximum number of times a VRAM write/upload can be split, before
# it is discarded and no longer tracked. This is required for games that partially
# overwrite texture data, such as Gran Turismo.
{}MaxVRAMWriteSplits: {}

# Determines the maximum size of an incoming VRAM write that will be merged with
# another write to the left/above of the incoming write. Needed for games that
# upload textures one line at a time. These games will log "tracking VRAM write
# of Nx1" repeatedly during loading. If the upload size is 1, then you can set
# the corresponding maximum coalesce dimension to 1 to merge these uploads,
# which should enable these textures to be dumped/replaced.
{}MaxVRAMWriteCoalesceWidth: {}
{}MaxVRAMWriteCoalesceHeight: {}

# Determines the minimum size of a texture that will be dumped. Textures with a
# width/height smaller than this value will be ignored.
{}DumpTextureWidthThreshold: {}
{}DumpTextureHeightThreshold: {}

# Determines the minimum size of a VRAM write that will be dumped, in background
# dumping mode. Uploads smaller than this size will be ignored.
{}DumpVRAMWriteWidthThreshold: {}
{}DumpVRAMWriteHeightThreshold: {}

# Sets the maximum size of the hash cache that manages texture replacements.
# Generally the default is sufficient, but some games may require increasing the
# size. Do not set too high, otherwise mobile drivers will break.
{}MaxHashCacheEntries: {}

# Sets the maximum amount of VRAM in megabytes that the hash cache can utilize.
# Keep in mind your target system requirements, using too much VRAM will result
# in swapping and significantly decreased performance.
{}MaxHashCacheVRAMUsageMB: {}

# Sets the maximum amount of VRAM in megabytes that are reserved for the cache of
# replacement textures. The cache usage for any given texture is approximately the
# same size as the uncompressed source image on disk.
{}MaxReplacementCacheVRAMUsage: {}

# Enables the use of a bilinear filter when scaling replacement textures.
# If more than one replacement texture in a 256x256 texture page has a different
# scaling over the native resolution, or the texture page is not covered, a
# bilinear filter will be used to resize/stretch the replacement texture, and/or
# the original native data.
{}ReplacementScaleLinearFilter: {}

# Use this section to define replacement aliases. One line per replacement
# texture, with the key set to the source ID, and the value set to the filename
# which should be loaded as a replacement. For example, without the newline,
# or keep the multi-line separator.
#Aliases:
  # Alias-Texture-Name: Path-To-Texture
  #  texupload-P4-AAAAAAAAAAAAAAAA-BBBBBBBBBBBBBBBB-64x256-0-192-64x64-P0-14: |
  #    texupload-P4-BBBBBBBBBBBBBBBB-BBBBBBBBBBBBBBBB-64x256-0-64-64x64-P0-13.png
  #  texupload-P4-AAAAAAAAAAAAAAAA-BBBBBBBBBBBBBBBB-64x256-0-192-64x64-P0-14: mytexture.png
)";

  const std::string_view comment_str = comment ? "#" : "";
  return fmt::format(CONFIG_TEMPLATE, comment_str, dump_texture_pages, // DumpTexturePages
                     comment_str, dump_full_texture_pages,             // DumpFullTexturePages
                     comment_str, dump_c16_textures,                   // DumpC16Textures
                     comment_str, reduce_palette_range,                // ReducePaletteRange
                     comment_str, convert_copies_to_writes,            // ConvertCopiesToWrites
                     comment_str, max_vram_write_splits,               // MaxVRAMWriteSplits
                     comment_str, max_vram_write_coalesce_width,       // MaxVRAMWriteCoalesceWidth
                     comment_str, max_vram_write_coalesce_height,      // MaxVRAMWriteCoalesceHeight
                     comment_str, texture_dump_width_threshold,        // DumpTextureWidthThreshold
                     comment_str, texture_dump_height_threshold,       // DumpTextureHeightThreshold
                     comment_str, vram_write_dump_width_threshold,     // DumpVRAMWriteWidthThreshold
                     comment_str, vram_write_dump_height_threshold,    // DumpVRAMWriteHeightThreshold
                     comment_str, max_hash_cache_entries,              // MaxHashCacheEntries
                     comment_str, max_hash_cache_vram_usage_mb,        // MaxHashCacheVRAMUsageMB
                     comment_str, max_replacement_cache_vram_usage_mb, // MaxReplacementCacheVRAMUsage
                     comment_str, replacement_scale_linear_filter);    // ReplacementScaleLinearFilter
}

void Settings::ApplySettingRestrictions()
{
  if (disable_all_enhancements)
  {
    region = ConsoleRegion::Auto;
    cpu_overclock_enable = false;
    cpu_overclock_active = false;
    cpu_ram_size = DEFAULT_CPU_RAM_SIZE;
    cpu_idle_fast_forward = false;
    gpu_vram_size = DEFAULT_GPU_VRAM_SIZE;
    gpu_resolution_scale = 1;
    gpu_multisamples = 1;
    gpu_automatic_resolution_scale = false;
    gpu_per_sample_shading = false;
    gpu_scaled_interlacing = false;
    gpu_force_round_texcoords = false;
    gpu_disable_upscaled_direct_textures = false;
    gpu_filter_framebuffer_uploads = false;
    gpu_texture_filter = GPUTextureFilter::Nearest;
    gpu_sprite_texture_filter = GPUTextureFilter::Nearest;
    gpu_dithering_mode = GPUDitheringMode::Unscaled;
    gpu_line_detect_mode = GPULineDetectMode::Disabled;
    gpu_downsample_mode = GPUDownsampleMode::Disabled;
    gpu_wireframe_mode = GPUWireframeMode::Disabled;
    gpu_force_video_timing = ForceVideoTimingMode::Disabled;
    gpu_disable_textures = false;
    gpu_disable_vertex_lighting = false;
    gpu_draw_oversized_polygons = false;
    gpu_widescreen_rendering = false;
    gpu_widescreen_hack = false;
    gpu_modulation_crop = false;
    gpu_sw_texture_cache = false;
    gpu_texture_cache = false;
    gpu_pgxp_enable = false;
    display_deinterlacing_mode = DisplayDeinterlacingMode::Adaptive;
    display_24bit_deblocking = false;
    display_24bit_chroma_smoothing = false;
    cdrom_read_speedup = 1;
    cdrom_seek_speedup = 1;
    cdrom_mute_cd_audio = false;
    cdrom_cd_audio_volume = 100;
    cdrom_region_check = false;
    cdrom_subq_skew = false;
    cdrom_mechacon_version = DEFAULT_CDROM_MECHACON_VERSION;
    apply_compatibility_settings = true;
    texture_replacements.enable_vram_write_replacements = false;
    mdec_use_old_routines = false;
    spu_immediate_key_on_off = false;
    bios_patch_fast_boot = false;
    bios_reset_spu_on_game_start = false;
    runahead_frames = 0;
    runahead_for_analog_input = false;
    rewind_enable = false;
    pio_device_type = PIODeviceType::None;
    pcdrv_enable = false;
    pcsx_expansion_region_enable = false;
    dma_max_slice_cycles = DEFAULT_DMA_MAX_SLICE_CYCLES;
    dma_halt_cycles = DEFAULT_DMA_HALT_CYCLES;
    gpu_max_run_ahead_cycles = DEFAULT_GPU_MAX_RUN_AHEAD_CYCLES;
  }

  // if challenge mode is enabled, disable things like rewind since they use save states
  if (Achievements::IsHardcoreModeActive())
  {
    emulation_speed = (emulation_speed != 0.0f) ? std::max(emulation_speed, 1.0f) : 0.0f;
    fast_forward_speed = (fast_forward_speed != 0.0f) ? std::max(fast_forward_speed, 1.0f) : 0.0f;
    turbo_speed = (turbo_speed != 0.0f) ? std::max(turbo_speed, 1.0f) : 0.0f;
    region = ConsoleRegion::Auto;
    gpu_force_video_timing = ForceVideoTimingMode::Disabled;
    rewind_enable = false;
    if (cpu_overclock_enable && GetCPUOverclockPercent() < 100)
    {
      cpu_overclock_enable = false;
      UpdateOverclockActive();
    }

    enable_gdb_server = false;

    gpu_show_vram = false;
    gpu_dump_cpu_to_vram_copies = false;
    gpu_dump_vram_to_cpu_copies = false;

    debug_window_visibility = 0;
  }
}

void Settings::FixIncompatibleSettings(const SettingsInterface& si, bool display_osd_messages)
{
  // fast forward boot requires fast boot
  bios_fast_forward_boot = bios_patch_fast_boot && bios_fast_forward_boot;

  if (pcdrv_enable && pcdrv_root.empty() && display_osd_messages)
  {
    Host::AddKeyedOSDMessage(OSDMessageType::Warning, "pcdrv_disabled_no_root",
                             TRANSLATE_STR("OSDMessage", "Disabling PCDrv because no root directory is specified."));
    pcdrv_enable = false;
  }

  if (gpu_pgxp_enable && gpu_renderer == GPURenderer::Software)
  {
    if (display_osd_messages)
    {
      Host::AddKeyedOSDMessage(
        OSDMessageType::Warning, "pgxp_disabled_sw",
        TRANSLATE_STR("OSDMessage", "PGXP is incompatible with the software renderer, disabling PGXP."));
    }
    gpu_pgxp_enable = false;
  }
  else if (!gpu_pgxp_enable)
  {
    gpu_pgxp_culling = false;
    gpu_pgxp_texture_correction = false;
    gpu_pgxp_color_correction = false;
    gpu_pgxp_vertex_cache = false;
    gpu_pgxp_cpu = false;
    gpu_pgxp_preserve_proj_fp = false;
    gpu_pgxp_depth_buffer = false;
    gpu_pgxp_disable_2d = false;
    gpu_pgxp_transparent_depth = false;
    gpu_pgxp_normalize_depth = false;
  }
  else
  {
    if (gpu_pgxp_normalize_depth_mode == GPUPGXPDepthNormalizationMode::DepthBufferOnly && !gpu_pgxp_depth_buffer)
      gpu_pgxp_normalize_depth = false;
  }

  // texture replacements are not available without the TC or with the software renderer
  texture_replacements.enable_texture_replacements &= (gpu_renderer != GPURenderer::Software && gpu_texture_cache);
  texture_replacements.enable_vram_write_replacements &= (gpu_renderer != GPURenderer::Software);

  // GPU thread should be disabled if any debug windows are active, since they will be racing to read CPU thread state.
  if (debug_window_visibility != 0 && gpu_use_thread && gpu_max_queued_frames > 0)
  {
    WARNING_LOG("Setting maximum queued frames to 0 because one or more debug windows are enabled.");
    gpu_max_queued_frames = 0;
  }

#ifndef ENABLE_MMAP_FASTMEM
  if (cpu_fastmem_mode == CPUFastmemMode::MMap)
  {
    WARNING_LOG("mmap fastmem is not available on this platform, using LUT instead.");
    cpu_fastmem_mode = CPUFastmemMode::LUT;
  }
#endif

  // fastmem should be off if we're not using the recompiler, save the allocation
  if (cpu_execution_mode != CPUExecutionMode::Recompiler)
    cpu_fastmem_mode = CPUFastmemMode::Disabled;

  // Runahead and rewind re-run frames, which a link cable peer can't follow. The loopback plug isn't
  // supported either, since memory states don't reschedule the bytes in flight.
  const bool sio_allows_rewind = (sio_link_mode == SIOLinkMode::OnDemand || sio_link_mode == SIOLinkMode::TTY);
  if (!sio_allows_rewind && (IsRunaheadEnabled() || rewind_enable))
  {
    WARNING_LOG("Disabling runahead and rewind while the serial port is in use.");
    runahead_frames = 0;
    rewind_enable = false;
  }

  // Rewind states are always stored in RAM, which requires the software renderer to maintain a copy of VRAM.
  gpu_use_software_renderer_for_memory_states = rewind_enable;
}

bool Settings::AreGPUDeviceSettingsChanged(const Settings& old_settings) const
{
  return (gpu_adapter != old_settings.gpu_adapter || gpu_use_debug_device != old_settings.gpu_use_debug_device ||
          gpu_use_debug_device_gpu_validation != old_settings.gpu_use_debug_device_gpu_validation ||
          gpu_prefer_gles_context != old_settings.gpu_prefer_gles_context ||
          gpu_disable_shader_cache != old_settings.gpu_disable_shader_cache ||
          gpu_disable_dual_source_blend != old_settings.gpu_disable_dual_source_blend ||
          gpu_disable_framebuffer_fetch != old_settings.gpu_disable_framebuffer_fetch ||
          gpu_disable_texture_buffers != old_settings.gpu_disable_texture_buffers ||
          gpu_disable_texture_copy_to_self != old_settings.gpu_disable_texture_copy_to_self ||
          gpu_disable_memory_import != old_settings.gpu_disable_memory_import ||
          gpu_disable_raster_order_views != old_settings.gpu_disable_raster_order_views ||
          gpu_disable_compute_shaders != old_settings.gpu_disable_compute_shaders ||
          gpu_disable_compressed_textures != old_settings.gpu_disable_compressed_textures ||
          display_exclusive_fullscreen_control != old_settings.display_exclusive_fullscreen_control);
}

void Settings::SerializeLogConfig(SettingsAccessor& intf)
{
  intf.Key(LOGGING_SECTION_NAME, "LogLevel", SettingFlags::NoCopy);
  intf.Key(LOGGING_SECTION_NAME, "LogTimestamps", SettingFlags::NoCopy);
  intf.Key(LOGGING_SECTION_NAME, "LogToConsole", SettingFlags::NoCopy);
  intf.Key(LOGGING_SECTION_NAME, "LogToDebug", SettingFlags::NoCopy);
  intf.Key(LOGGING_SECTION_NAME, "LogToWindow", SettingFlags::NoCopy);
  intf.Key(LOGGING_SECTION_NAME, "LogToFile", SettingFlags::NoCopy);
  intf.Key(LOGGING_SECTION_NAME, "LogFileTimestamps", SettingFlags::NoCopy);

  for (const char* channel_name : Log::GetChannelNames())
    intf.Key(LOGGING_SECTION_NAME, channel_name, SettingFlags::NoCopy);
}

void Settings::UpdateLogConfig(const SettingsInterface& si)
{
  const Log::Level log_level =
    ParseLogLevelName(si.GetStringViewValue(LOGGING_SECTION_NAME, "LogLevel")).value_or(Log::DEFAULT_LOG_LEVEL);
  const bool log_timestamps = si.GetBoolValue(LOGGING_SECTION_NAME, "LogTimestamps", true);
  const bool log_to_console =
    si.GetBoolValue(LOGGING_SECTION_NAME, "LogToConsole", Log::IsConsoleOutputEnabledByDefault());
  const bool log_to_debug = si.GetBoolValue(LOGGING_SECTION_NAME, "LogToDebug", false);
  const bool log_to_file = si.GetBoolValue(LOGGING_SECTION_NAME, "LogToFile", false);
  const bool log_file_timestamps = si.GetBoolValue(LOGGING_SECTION_NAME, "LogFileTimestamps", false);

  Log::SetLogLevel(log_level);
  Log::SetConsoleOutputParams(log_to_console, log_timestamps);
  Log::SetDebugOutputParams(log_to_debug);

  if (log_to_file)
  {
    Log::SetFileOutputParams(log_to_file, Path::Combine(EmuFolders::DataRoot, "duckstation.log").c_str(),
                             log_file_timestamps);
  }
  else
  {
    Log::SetFileOutputParams(false, nullptr);
  }

  const auto channel_names = Log::GetChannelNames();
  for (size_t i = 0; i < channel_names.size(); i++)
    Log::SetLogChannelEnabled(static_cast<Log::Channel>(i),
                              si.GetBoolValue(LOGGING_SECTION_NAME, channel_names[i], true));
}

void Settings::SetDefaultControllerConfig(SettingsInterface& si)
{
  // Global Settings
  for (const char* key : {"MultitapMode", "PointerXScale", "PointerYScale", "PointerXInvert", "PointerYInvert"})
    si.DeleteValue(CONTROLLER_PORTS_SECTION_NAME, key);

  // Default pad types and parameters.
  for (u32 i = 0; i < NUM_CONTROLLER_AND_CARD_PORTS; i++)
    si.ClearSection(Controller::GetSettingsSection(i).c_str());

  // Use the automapper to set this up.
  if (GenericInputBindingMapping mapping; InputManager::GetGenericBindingMapping("Keyboard", &mapping, nullptr))
    InputManager::MapController(si, 0, mapping, true);
}

static constexpr const std::array s_log_level_names = {
  "None", "Error", "Warning", "Info", "Verbose", "Dev", "Debug", "Trace",
};
static constexpr const std::array s_log_level_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "None", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Error", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Warning", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Information", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Verbose", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Developer", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Debug", "LogLevel"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Trace", "LogLevel"),
};

std::optional<Log::Level> Settings::ParseLogLevelName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_log_level_names)
  {
    if (str == name)
      return static_cast<Log::Level>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetLogLevelName(Log::Level level)
{
  return s_log_level_names[static_cast<size_t>(level)];
}

const char* Settings::GetLogLevelDisplayName(Log::Level level)
{
  return Host::TranslateToCString("Settings", s_log_level_display_names[static_cast<size_t>(level)], "LogLevel");
}

static constexpr const std::array s_console_region_names = {
  "Auto",
  "NTSC-J",
  "NTSC-U",
  "PAL",
};
static constexpr const std::array s_console_region_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Auto-Detect", "ConsoleRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "NTSC-J (Japan)", "ConsoleRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "NTSC-U/C (US, Canada)", "ConsoleRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "PAL (Europe, Australia)", "ConsoleRegion"),
};

std::optional<ConsoleRegion> Settings::ParseConsoleRegionName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_console_region_names)
  {
    if (str == name)
      return static_cast<ConsoleRegion>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetConsoleRegionName(ConsoleRegion region)
{
  return s_console_region_names[static_cast<size_t>(region)];
}

const char* Settings::GetConsoleRegionDisplayName(ConsoleRegion region)
{
  return Host::TranslateToCString("Settings", s_console_region_display_names[static_cast<size_t>(region)],
                                  "ConsoleRegion");
}

static constexpr const std::array s_disc_region_names = {
  "NTSC-J", "NTSC-U", "PAL", "Other", "Non-PS1",
};
static constexpr const std::array s_disc_region_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "NTSC-J", "DiscRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "NTSC-U/C", "DiscRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "PAL", "DiscRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Other", "DiscRegion"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Non-PS1", "DiscRegion"),
};

std::optional<DiscRegion> Settings::ParseDiscRegionName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_disc_region_names)
  {
    if (str == name)
      return static_cast<DiscRegion>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDiscRegionName(DiscRegion region)
{
  return s_disc_region_names[static_cast<size_t>(region)];
}

const char* Settings::GetDiscRegionDisplayName(DiscRegion region)
{
  return Host::TranslateToCString("Settings", s_disc_region_display_names[static_cast<size_t>(region)], "DiscRegion");
}

static constexpr const std::array s_cpu_ram_size_names = {
  "2MB", "4MB", "4MBForced", "8MB", "8MBForced", "16MB", "16MBForced",
};
static constexpr const std::array s_cpu_ram_size_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "2MB (Standard)", "CPURAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "4MB", "CPURAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "4MB (Forced)", "CPURAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "8MB", "CPURAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "8MB (Forced)", "CPURAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "16MB", "CPURAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "16MB (Forced)", "CPURAMSize"),
};
static constexpr const std::array<u8, static_cast<size_t>(CPURAMSize::Count)> s_cpu_ram_size_megabytes = {
  2, 4, 4, 8, 8, 16, 16,
};
static_assert(s_cpu_ram_size_names.size() == static_cast<size_t>(CPURAMSize::Count));
static_assert(s_cpu_ram_size_display_names.size() == static_cast<size_t>(CPURAMSize::Count));

std::optional<CPURAMSize> Settings::ParseCPURAMSize(std::string_view str)
{
  int index = 0;
  for (const char* name : s_cpu_ram_size_names)
  {
    if (str == name)
      return static_cast<CPURAMSize>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetCPURAMSizeName(CPURAMSize size)
{
  return s_cpu_ram_size_names[static_cast<u8>(size)];
}

const char* Settings::GetCPURAMSizeDisplayName(CPURAMSize size)
{
  return Host::TranslateToCString("Settings", s_cpu_ram_size_display_names[static_cast<size_t>(size)], "CPURAMSize");
}

u32 Settings::GetCPURAMSizeBytes(CPURAMSize size)
{
  return static_cast<u32>(s_cpu_ram_size_megabytes[static_cast<u8>(size)]) * 1048576u;
}

std::optional<CPURAMSize> Settings::GetCPURAMSizeForBytes(u32 bytes)
{
  if (bytes == 2 * 1048576)
    return CPURAMSize::Default;
  else if (bytes == 4 * 1048576)
    return CPURAMSize::Expanded4MB;
  else if (bytes == 8 * 1048576)
    return CPURAMSize::Expanded8MB;
  else if (bytes == 16 * 1048576)
    return CPURAMSize::Expanded16MB;
  else
    return std::nullopt;
}

bool Settings::IsCPURAMSizeForced(CPURAMSize size)
{
  return (size == CPURAMSize::Expanded4MBForced || size == CPURAMSize::Expanded8MBForced ||
          size == CPURAMSize::Expanded16MBForced);
}

CPURAMSize Settings::GetForcedCPURAMSize(CPURAMSize size)
{
  // 2MB is always fully mapped, so it has no forced variant.
  if (size == CPURAMSize::Expanded4MB || size == CPURAMSize::Expanded8MB || size == CPURAMSize::Expanded16MB)
    return static_cast<CPURAMSize>(static_cast<u8>(size) + 1);
  else
    return size;
}

static constexpr const std::array s_gpu_vram_size_names = {
  "1MB",
  "2MB",
  "2MBForced",
};
static constexpr const std::array s_gpu_vram_size_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "1MB (Standard)", "GPUVRAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "2MB", "GPUVRAMSize"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "2MB (Forced)", "GPUVRAMSize"),
};
static_assert(s_gpu_vram_size_names.size() == static_cast<size_t>(GPUVRAMSize::Count));
static_assert(s_gpu_vram_size_display_names.size() == static_cast<size_t>(GPUVRAMSize::Count));

std::optional<GPUVRAMSize> Settings::ParseGPUVRAMSize(std::string_view str)
{
  int index = 0;
  for (const char* name : s_gpu_vram_size_names)
  {
    if (str == name)
      return static_cast<GPUVRAMSize>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetGPUVRAMSizeName(GPUVRAMSize size)
{
  return s_gpu_vram_size_names[static_cast<u8>(size)];
}

const char* Settings::GetGPUVRAMSizeDisplayName(GPUVRAMSize size)
{
  return Host::TranslateToCString("Settings", s_gpu_vram_size_display_names[static_cast<size_t>(size)], "GPUVRAMSize");
}

static constexpr const std::array s_cpu_execution_mode_names = {
  "Interpreter",
  "CachedInterpreter",
  "Recompiler",
};
static constexpr const std::array s_cpu_execution_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Interpreter (Slowest)", "CPUExecutionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Cached Interpreter (Faster)", "CPUExecutionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Recompiler (Fastest)", "CPUExecutionMode"),
};

std::optional<CPUExecutionMode> Settings::ParseCPUExecutionMode(std::string_view str)
{
  u8 index = 0;
  for (const char* name : s_cpu_execution_mode_names)
  {
    if (str == name)
      return static_cast<CPUExecutionMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetCPUExecutionModeName(CPUExecutionMode mode)
{
  return s_cpu_execution_mode_names[static_cast<u8>(mode)];
}

const char* Settings::GetCPUExecutionModeDisplayName(CPUExecutionMode mode)
{
  return Host::TranslateToCString("Settings", s_cpu_execution_mode_display_names[static_cast<size_t>(mode)],
                                  "CPUExecutionMode");
}

static constexpr const std::array s_cpu_fastmem_mode_names = {
  "Disabled",
  "MMap",
  "LUT",
};
static constexpr const std::array s_cpu_fastmem_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled (Slowest)", "CPUFastmemMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "MMap (Fastest)", "CPUFastmemMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "LUT (Faster)", "CPUFastmemMode"),
};

std::optional<CPUFastmemMode> Settings::ParseCPUFastmemMode(std::string_view str)
{
  u8 index = 0;
  for (const char* name : s_cpu_fastmem_mode_names)
  {
    if (str == name)
      return static_cast<CPUFastmemMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetCPUFastmemModeName(CPUFastmemMode mode)
{
  return s_cpu_fastmem_mode_names[static_cast<u8>(mode)];
}

const char* Settings::GetCPUFastmemModeDisplayName(CPUFastmemMode mode)
{
  return Host::TranslateToCString("Settings", s_cpu_fastmem_mode_display_names[static_cast<size_t>(mode)],
                                  "CPUFastmemMode");
}

static constexpr const std::array s_gpu_renderer_names = {
  "Automatic",
#ifdef _WIN32
  "D3D11",     "D3D12",
#endif
#ifdef __APPLE__
  "Metal",
#endif
#ifdef ENABLE_VULKAN
  "Vulkan",
#endif
#ifdef ENABLE_OPENGL
  "OpenGL",
#endif
  "Software",  "Null",
};
static constexpr const std::array s_gpu_renderer_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Automatic", "GPURenderer"),
#ifdef _WIN32
  TRANSLATE_DISAMBIG_NOOP("Settings", "Direct3D 11", "GPURenderer"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Direct3D 12", "GPURenderer"),
#endif
#ifdef __APPLE__
  TRANSLATE_DISAMBIG_NOOP("Settings", "Metal", "GPURenderer"),
#endif
#ifdef ENABLE_VULKAN
  TRANSLATE_DISAMBIG_NOOP("Settings", "Vulkan", "GPURenderer"),
#endif
#ifdef ENABLE_OPENGL
  TRANSLATE_DISAMBIG_NOOP("Settings", "OpenGL", "GPURenderer"),
#endif
  TRANSLATE_DISAMBIG_NOOP("Settings", "Software", "GPURenderer"),
  "Null",
};

std::optional<GPURenderer> Settings::ParseRendererName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_gpu_renderer_names)
  {
    if (str == name)
      return static_cast<GPURenderer>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetRendererName(GPURenderer renderer)
{
  return s_gpu_renderer_names[static_cast<size_t>(renderer)];
}

const char* Settings::GetRendererDisplayName(GPURenderer renderer)
{
  return Host::TranslateToCString("Settings", s_gpu_renderer_display_names[static_cast<size_t>(renderer)],
                                  "GPURenderer");
}

RenderAPI Settings::GetRenderAPIForRenderer(GPURenderer renderer)
{
  switch (renderer)
  {
#ifdef _WIN32
    case GPURenderer::HardwareD3D11:
      return RenderAPI::D3D11;
    case GPURenderer::HardwareD3D12:
      return RenderAPI::D3D12;
#endif
#ifdef __APPLE__
    case GPURenderer::HardwareMetal:
      return RenderAPI::Metal;
#endif
#ifdef ENABLE_VULKAN
    case GPURenderer::HardwareVulkan:
      return RenderAPI::Vulkan;
#endif
#ifdef ENABLE_OPENGL
    case GPURenderer::HardwareOpenGL:
      return RenderAPI::OpenGL;
#endif
    case GPURenderer::Software:
    case GPURenderer::Automatic:
    default:
      return GPUDevice::GetPreferredAPI(Host::GetRenderWindowInfoType());
  }
}

GPURenderer Settings::GetRendererForRenderAPI(RenderAPI api)
{
  switch (api)
  {
#ifdef _WIN32
    case RenderAPI::D3D11:
      return GPURenderer::HardwareD3D11;

    case RenderAPI::D3D12:
      return GPURenderer::HardwareD3D12;
#endif

#ifdef __APPLE__
    case RenderAPI::Metal:
      return GPURenderer::HardwareMetal;
#endif

#ifdef ENABLE_VULKAN
    case RenderAPI::Vulkan:
      return GPURenderer::HardwareVulkan;
#endif

#ifdef ENABLE_OPENGL
    case RenderAPI::OpenGL:
    case RenderAPI::OpenGLES:
      return GPURenderer::HardwareOpenGL;
#endif

    default:
      return GPURenderer::Automatic;
  }
}

static constexpr const std::array s_texture_filter_names = {
  "Nearest",
  "Bilinear",
  "BilinearBinAlpha",
  "JINC2",
  "JINC2BinAlpha",
  "MonotonicCubic",
  "MonotonicCubicBinAlpha",
  "AdaptiveDiagonal",
  "AdaptiveDiagonalBinAlpha",
  "DCCI",
  "DCCIBinAlpha",
  "xBR",
  "xBRBinAlpha",
  "SharpBilinear",
  "Scale2x",
  "Scale3x",
  "MMPX",
  "MMPXEnhanced",
  "MMPXAdvanced",
};
static constexpr const std::array s_texture_filter_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Nearest-Neighbor", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bilinear", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bilinear (No Edge Blending)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "JINC2 (Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "JINC2 (Slow, No Edge Blending)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Monotonic Cubic (Very Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Monotonic Cubic (Very Slow, No Edge Blending)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Adaptive Diagonal (Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Adaptive Diagonal (Slow, No Edge Blending)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "DCCI (Extremely Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "DCCI (Extremely Slow, No Edge Blending)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "xBR (Very Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "xBR (Very Slow, No Edge Blending)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Sharp Bilinear", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Scale2x (EPX)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Scale3x (Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "MMPX (Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "MMPX Enhanced (Slow)", "GPUTextureFilter"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "MMPX Advanced (Very Slow)", "GPUTextureFilter"),
};
static_assert(s_texture_filter_names.size() == static_cast<size_t>(GPUTextureFilter::Count));
static_assert(s_texture_filter_display_names.size() == static_cast<size_t>(GPUTextureFilter::Count));

std::optional<GPUTextureFilter> Settings::ParseTextureFilterName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_texture_filter_names)
  {
    if (str == name)
      return static_cast<GPUTextureFilter>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetTextureFilterName(GPUTextureFilter filter)
{
  return s_texture_filter_names[static_cast<size_t>(filter)];
}

const char* Settings::GetTextureFilterDisplayName(GPUTextureFilter filter)
{
  return Host::TranslateToCString("Settings", s_texture_filter_display_names[static_cast<size_t>(filter)],
                                  "GPUTextureFilter");
}

static constexpr const std::array s_gpu_dithering_mode_names = {
  "Unscaled", "UnscaledShaderBlend", "Scaled", "ScaledShaderBlend", "TrueColor", "TrueColorFull",
};
static constexpr const std::array s_gpu_dithering_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Unscaled", "GPUDitheringMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Unscaled (Shader Blending)", "GPUDitheringMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Scaled", "GPUDitheringMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Scaled (Shader Blending)", "GPUDitheringMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "True Color", "GPUDitheringMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "True Color (Full)", "GPUDitheringMode"),
};
static_assert(s_gpu_dithering_mode_names.size() == static_cast<size_t>(GPUDitheringMode::MaxCount));
static_assert(s_gpu_dithering_mode_display_names.size() == static_cast<size_t>(GPUDitheringMode::MaxCount));

std::optional<GPUDitheringMode> Settings::ParseGPUDitheringModeName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_gpu_dithering_mode_names)
  {
    if (str == name)
      return static_cast<GPUDitheringMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetGPUDitheringModeName(GPUDitheringMode mode)
{
  return s_gpu_dithering_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetGPUDitheringModeDisplayName(GPUDitheringMode mode)
{
  return Host::TranslateToCString("Settings", s_gpu_dithering_mode_display_names[static_cast<size_t>(mode)],
                                  "GPUDitheringMode");
}

static constexpr const std::array s_pgxp_depth_normalization_names = {
  "Automatic",
  "Disabled",
  "DepthBufferOnly",
  "Always",
};
static constexpr const std::array s_pgxp_depth_normalization_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Automatic", "GPUPGXPDepthNormalization"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "GPUPGXPDepthNormalization"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Depth Buffer Only", "GPUPGXPDepthNormalization"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Depth Buffer and Texture Correction", "GPUPGXPDepthNormalization"),
};

std::optional<GPUPGXPDepthNormalizationMode> Settings::ParsePGXPDepthNormalizationModeName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_pgxp_depth_normalization_names)
  {
    if (str == name)
      return static_cast<GPUPGXPDepthNormalizationMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetPGXPDepthNormalizationModeName(GPUPGXPDepthNormalizationMode mode)
{
  return s_pgxp_depth_normalization_names[static_cast<size_t>(mode)];
}

const char* Settings::GetPGXPDepthNormalizationModeDisplayName(GPUPGXPDepthNormalizationMode mode)
{
  return Host::TranslateToCString("Settings", s_pgxp_depth_normalization_display_names[static_cast<size_t>(mode)],
                                  "GPUPGXPDepthNormalization");
}

static constexpr const std::array s_line_detect_mode_names = {
  "Disabled",
  "Quads",
  "BasicTriangles",
  "AggressiveTriangles",
};
static constexpr const std::array s_line_detect_mode_detect_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "GPULineDetectMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Quads", "GPULineDetectMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Triangles (Basic)", "GPULineDetectMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Triangles (Aggressive)", "GPULineDetectMode"),
};

std::optional<GPULineDetectMode> Settings::ParseLineDetectModeName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_line_detect_mode_names)
  {
    if (str == name)
      return static_cast<GPULineDetectMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetLineDetectModeName(GPULineDetectMode mode)
{
  return s_line_detect_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetLineDetectModeDisplayName(GPULineDetectMode mode)
{
  return Host::TranslateToCString("Settings", s_line_detect_mode_detect_names[static_cast<size_t>(mode)],
                                  "GPULineDetectMode");
}

static constexpr const std::array s_downsample_mode_names = {"Disabled", "Box", "Adaptive"};
static constexpr const std::array s_downsample_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "GPUDownsampleMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Box (Downsample 3D/Smooth All)", "GPUDownsampleMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Adaptive (Preserve 3D/Smooth 2D)", "GPUDownsampleMode")};

std::optional<GPUDownsampleMode> Settings::ParseDownsampleModeName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_downsample_mode_names)
  {
    if (str == name)
      return static_cast<GPUDownsampleMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDownsampleModeName(GPUDownsampleMode mode)
{
  return s_downsample_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetDownsampleModeDisplayName(GPUDownsampleMode mode)
{
  return Host::TranslateToCString("Settings", s_downsample_mode_display_names[static_cast<size_t>(mode)],
                                  "GPUDownsampleMode");
}

static constexpr const std::array s_wireframe_mode_names = {"Disabled", "OverlayWireframe", "OnlyWireframe"};
static constexpr const std::array s_wireframe_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "GPUWireframeMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Overlay Wireframe", "GPUWireframeMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Only Wireframe", "GPUWireframeMode")};

std::optional<GPUWireframeMode> Settings::ParseGPUWireframeMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_wireframe_mode_names)
  {
    if (str == name)
      return static_cast<GPUWireframeMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetGPUWireframeModeName(GPUWireframeMode mode)
{
  return s_wireframe_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetGPUWireframeModeDisplayName(GPUWireframeMode mode)
{
  return Host::TranslateToCString("Settings", s_wireframe_mode_display_names[static_cast<size_t>(mode)],
                                  "GPUWireframeMode");
}

static constexpr const std::array s_gpu_dump_compression_mode_names = {"Disabled", "ZstLow",    "ZstDefault", "ZstHigh",
                                                                       "XZLow",    "XZDefault", "XZHigh"};
static constexpr const std::array s_gpu_dump_compression_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "GPUDumpCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Zstandard (Low)", "GPUDumpCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Zstandard (Default)", "GPUDumpCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Zstandard (High)", "GPUDumpCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "XZ (Low)", "GPUDumpCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "XZ (Default)", "GPUDumpCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "XZ (High)", "GPUDumpCompressionMode"),
};
static_assert(s_gpu_dump_compression_mode_names.size() == static_cast<size_t>(GPUDumpCompressionMode::MaxCount));
static_assert(s_gpu_dump_compression_mode_display_names.size() ==
              static_cast<size_t>(GPUDumpCompressionMode::MaxCount));

std::optional<GPUDumpCompressionMode> Settings::ParseGPUDumpCompressionMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_gpu_dump_compression_mode_names)
  {
    if (str == name)
      return static_cast<GPUDumpCompressionMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetGPUDumpCompressionModeName(GPUDumpCompressionMode mode)
{
  return s_gpu_dump_compression_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetGPUDumpCompressionModeDisplayName(GPUDumpCompressionMode mode)
{
  return Host::TranslateToCString("Settings", s_gpu_dump_compression_mode_display_names[static_cast<size_t>(mode)],
                                  "GPUDumpCompressionMode");
}

static constexpr const std::array s_display_deinterlacing_mode_names = {
  "Disabled", "Weave", "Blend", "Adaptive", "Progressive",
};
static constexpr const std::array s_display_deinterlacing_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled (Flickering)", "DisplayDeinterlacingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Weave (Combing)", "DisplayDeinterlacingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Blend (Blur)", "DisplayDeinterlacingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Adaptive (FastMAD)", "DisplayDeinterlacingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Progressive (Optimal)", "DisplayDeinterlacingMode"),
};

std::optional<DisplayDeinterlacingMode> Settings::ParseDisplayDeinterlacingMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_deinterlacing_mode_names)
  {
    if (str == name)
      return static_cast<DisplayDeinterlacingMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayDeinterlacingModeName(DisplayDeinterlacingMode mode)
{
  return s_display_deinterlacing_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetDisplayDeinterlacingModeDisplayName(DisplayDeinterlacingMode mode)
{
  return Host::TranslateToCString("Settings", s_display_deinterlacing_mode_display_names[static_cast<size_t>(mode)],
                                  "DisplayDeinterlacingMode");
}

static constexpr const std::array s_display_crop_mode_names = {
  "None", "Overscan", "OverscanUncorrected", "Borders", "BordersUncorrected",
};
static constexpr const std::array s_display_crop_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "None", "DisplayCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Only Overscan Area", "DisplayCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Only Overscan Area (Aspect Uncorrected)", "DisplayCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "All Borders", "DisplayCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "All Borders (Aspect Uncorrected)", "DisplayCropMode"),
};

std::optional<DisplayCropMode> Settings::ParseDisplayCropMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_crop_mode_names)
  {
    if (str == name)
      return static_cast<DisplayCropMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayCropModeName(DisplayCropMode crop_mode)
{
  return s_display_crop_mode_names[static_cast<size_t>(crop_mode)];
}

const char* Settings::GetDisplayCropModeDisplayName(DisplayCropMode crop_mode)
{
  return Host::TranslateToCString("Settings", s_display_crop_mode_display_names[static_cast<size_t>(crop_mode)],
                                  "DisplayCropMode");
}

static constexpr const std::array s_display_fine_crop_mode_names = {
  "None",
  "VideoResolution",
  "InternalResolution",
  "WindowResolution",
};
static constexpr const std::array s_display_fine_crop_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "None", "DisplayFineCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Video Resolution", "DisplayFineCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Internal Resolution", "DisplayFineCropMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Window Resolution", "DisplayFineCropMode"),
};
static_assert(s_display_fine_crop_mode_names.size() == static_cast<size_t>(DisplayFineCropMode::MaxCount));
static_assert(s_display_fine_crop_mode_display_names.size() == static_cast<size_t>(DisplayFineCropMode::MaxCount));

std::optional<DisplayFineCropMode> Settings::ParseDisplayFineCropMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_fine_crop_mode_names)
  {
    if (str == name)
      return static_cast<DisplayFineCropMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayFineCropModeName(DisplayFineCropMode mode)
{
  return s_display_fine_crop_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetDisplayFineCropModeDisplayName(DisplayFineCropMode mode)
{
  return Host::TranslateToCString("Settings", s_display_fine_crop_mode_display_names[static_cast<size_t>(mode)],
                                  "DisplayFineCropMode");
}

static constexpr const std::string_view s_auto_aspect_ratio_name =
  TRANSLATE_DISAMBIG_NOOP("Settings", "Auto (Game Native)", "DisplayAspectRatio");
static constexpr const std::string_view s_stretch_aspect_ratio_name =
  TRANSLATE_DISAMBIG_NOOP("Settings", "Stretch To Fill", "DisplayAspectRatio");
static constexpr const std::string_view s_par_1_1_aspect_ratio_name =
  TRANSLATE_DISAMBIG_NOOP("Settings", "PAR 1:1", "DisplayAspectRatio");

std::optional<DisplayAspectRatio> Settings::ParseDisplayAspectRatio(std::string_view str)
{
  std::optional<DisplayAspectRatio> ret;

  // Special cases.
  if (str == s_auto_aspect_ratio_name)
  {
    ret.emplace(DisplayAspectRatio::Auto());
  }
  else if (str == s_stretch_aspect_ratio_name)
  {
    ret.emplace(DisplayAspectRatio::Stretch());
  }
  else if (str == s_par_1_1_aspect_ratio_name)
  {
    ret.emplace(DisplayAspectRatio::PAR1_1());
  }
  else
  {
    const std::string_view::size_type pos = str.find(':');
    if (pos != std::string_view::npos)
    {
      const std::optional<s16> num = StringUtil::FromCharsExact<s16>(StringUtil::StripWhitespace(str.substr(0, pos)));
      const std::optional<s16> denom =
        StringUtil::FromCharsExact<s16>(StringUtil::StripWhitespace(str.substr(pos + 1)));
      if (num.has_value() && denom.has_value() && num.value() > 0 && denom.value() > 0)
        ret.emplace(num.value(), denom.value());
    }
  }

  return ret;
}

TinyString Settings::GetDisplayAspectRatioName(DisplayAspectRatio ar)
{
  TinyString ret;

  // Special cases.
  if (ar == DisplayAspectRatio::Auto())
    ret = s_auto_aspect_ratio_name;
  else if (ar == DisplayAspectRatio::Stretch())
    ret = s_stretch_aspect_ratio_name;
  else if (ar == DisplayAspectRatio::PAR1_1())
    ret = s_par_1_1_aspect_ratio_name;
  else
    ret.format("{}:{}", ar.numerator, ar.denominator);

  return ret;
}

TinyString Settings::GetDisplayAspectRatioDisplayName(DisplayAspectRatio ar)
{
  TinyString ret;

  // Special cases.
  if (ar == DisplayAspectRatio::Auto())
    ret = Host::TranslateToStringView("Settings", s_auto_aspect_ratio_name, "DisplayAspectRatio");
  else if (ar == DisplayAspectRatio::Stretch())
    ret = Host::TranslateToStringView("Settings", s_stretch_aspect_ratio_name, "DisplayAspectRatio");
  else if (ar == DisplayAspectRatio::PAR1_1())
    ret = Host::TranslateToStringView("Settings", s_par_1_1_aspect_ratio_name, "DisplayAspectRatio");
  else
    ret.format("{}:{}", ar.numerator, ar.denominator);

  return ret;
}

std::span<const DisplayAspectRatio> Settings::GetPredefinedDisplayAspectRatios()
{
  static constexpr const std::array s_predefined_aspect_ratios = {
    DisplayAspectRatio::Auto(), DisplayAspectRatio::Stretch(), DisplayAspectRatio{4, 3},
    DisplayAspectRatio{16, 9},  DisplayAspectRatio{19, 9},     DisplayAspectRatio{20, 9},
    DisplayAspectRatio{21, 9},  DisplayAspectRatio{16, 10},    DisplayAspectRatio::PAR1_1(),
  };
  return s_predefined_aspect_ratios;
}

static constexpr const std::array s_display_alignment_names = {"LeftOrTop", "Center", "RightOrBottom"};
static constexpr const std::array s_display_alignment_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Left / Top", "DisplayAlignment"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Center", "DisplayAlignment"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Right / Bottom", "DisplayAlignment"),
};

std::optional<DisplayAlignment> Settings::ParseDisplayAlignment(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_alignment_names)
  {
    if (str == name)
      return static_cast<DisplayAlignment>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayAlignmentName(DisplayAlignment alignment)
{
  return s_display_alignment_names[static_cast<size_t>(alignment)];
}

const char* Settings::GetDisplayAlignmentDisplayName(DisplayAlignment alignment)
{
  return Host::TranslateToCString("Settings", s_display_alignment_display_names[static_cast<size_t>(alignment)],
                                  "DisplayAlignment");
}

static constexpr const std::array s_display_rotation_names = {"Normal", "Rotate90", "Rotate180", "Rotate270"};
static constexpr const std::array s_display_rotation_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "No Rotation", "DisplayRotation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Rotate 90° (Clockwise)", "DisplayRotation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Rotate 180° (Vertical Flip)", "DisplayRotation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Rotate 270° (Clockwise)", "DisplayRotation"),
};

std::optional<DisplayRotation> Settings::ParseDisplayRotation(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_rotation_names)
  {
    if (str == name)
      return static_cast<DisplayRotation>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayRotationName(DisplayRotation rotation)
{
  return s_display_rotation_names[static_cast<size_t>(rotation)];
}

const char* Settings::GetDisplayRotationDisplayName(DisplayRotation rotation)
{
  return Host::TranslateToCString("Settings", s_display_rotation_display_names[static_cast<size_t>(rotation)],
                                  "DisplayRotation");
}

static constexpr const std::array s_display_force_video_timing_names = {
  "Disabled", "NTSC", "PAL", "NTSC120", "PAL100",
};

static constexpr const std::array s_display_force_video_timing_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Auto-Detect", "ForceVideoTiming"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "NTSC (60 Hz)", "ForceVideoTiming"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "PAL (50 Hz)", "ForceVideoTiming"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "NTSC (120 Hz)", "ForceVideoTiming"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "PAL (100 Hz)", "ForceVideoTiming"),
};

std::optional<ForceVideoTimingMode> Settings::ParseForceVideoTimingName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_force_video_timing_names)
  {
    if (str == name)
      return static_cast<ForceVideoTimingMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetForceVideoTimingName(ForceVideoTimingMode mode)
{
  return s_display_force_video_timing_names[static_cast<size_t>(mode)];
}

const char* Settings::GetForceVideoTimingDisplayName(ForceVideoTimingMode mode)
{
  return Host::TranslateToCString("Settings", s_display_force_video_timing_display_names[static_cast<size_t>(mode)],
                                  "ForceVideoTiming");
}

static constexpr const std::array s_display_scaling_names = {
  "Nearest",       "NearestInteger",  "BilinearSmooth", "BilinearHybrid",
  "BilinearSharp", "BilinearInteger", "Lanczos",        "EdgeDirected",
};
static constexpr const std::array s_display_scaling_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Nearest-Neighbor", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Nearest-Neighbor (Integer)", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bilinear (Smooth)", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bilinear (Hybrid)", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bilinear (Sharp)", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bilinear (Integer)", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Lanczos (Sharp)", "DisplayScalingMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Edge-Directed", "DisplayScalingMode"),
};

std::optional<DisplayScalingMode> Settings::ParseDisplayScaling(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_scaling_names)
  {
    if (str == name)
      return static_cast<DisplayScalingMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayScalingName(DisplayScalingMode mode)
{
  return s_display_scaling_names[static_cast<size_t>(mode)];
}

const char* Settings::GetDisplayScalingDisplayName(DisplayScalingMode mode)
{
  return Host::TranslateToCString("Settings", s_display_scaling_display_names[static_cast<size_t>(mode)],
                                  "DisplayScalingMode");
}

static constexpr const std::array s_setting_override_mode_names = {
  "Automatic",
  "Enabled",
  "Disabled",
};
static constexpr const std::array s_setting_override_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Automatic", "SettingOverrideMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Enabled", "SettingOverrideMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "SettingOverrideMode"),
};

std::optional<SettingOverrideMode> Settings::ParseSettingOverrideModeName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_setting_override_mode_names)
  {
    if (str == name)
      return static_cast<SettingOverrideMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetSettingOverrideModeName(SettingOverrideMode mode)
{
  return s_setting_override_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetSettingOverrideModeDisplayName(SettingOverrideMode mode)
{
  return Host::TranslateToCString("Settings", s_setting_override_mode_display_names[static_cast<size_t>(mode)],
                                  "SettingOverrideMode");
}

static constexpr const std::array s_display_screenshot_mode_names = {
  "ScreenResolution",
  "InternalResolution",
  "UncorrectedInternalResolution",
};
static constexpr const std::array s_display_screenshot_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Screen Resolution", "DisplayScreenshotMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Internal Resolution", "DisplayScreenshotMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Internal Resolution (Aspect Uncorrected)", "DisplayScreenshotMode"),
};

std::optional<DisplayScreenshotMode> Settings::ParseDisplayScreenshotMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_screenshot_mode_names)
  {
    if (str == name)
      return static_cast<DisplayScreenshotMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayScreenshotModeName(DisplayScreenshotMode mode)
{
  return s_display_screenshot_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetDisplayScreenshotModeDisplayName(DisplayScreenshotMode mode)
{
  return Host::TranslateToCString("Settings", s_display_screenshot_mode_display_names[static_cast<size_t>(mode)],
                                  "DisplayScreenshotMode");
}

static constexpr const std::array s_display_screenshot_format_names = {
  "PNG",
  "JPEG",
  "WebP",
};
static constexpr const std::array s_display_screenshot_format_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "PNG", "DisplayScreenshotFormat"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "JPEG", "DisplayScreenshotFormat"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "WebP", "DisplayScreenshotFormat"),
};
static constexpr const std::array s_display_screenshot_format_extensions = {
  "png",
  "jpg",
  "webp",
};

std::optional<DisplayScreenshotFormat> Settings::ParseDisplayScreenshotFormat(std::string_view str)
{
  int index = 0;
  for (const char* name : s_display_screenshot_format_names)
  {
    if (str == name)
      return static_cast<DisplayScreenshotFormat>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetDisplayScreenshotFormatName(DisplayScreenshotFormat format)
{
  return s_display_screenshot_format_names[static_cast<size_t>(format)];
}

const char* Settings::GetDisplayScreenshotFormatDisplayName(DisplayScreenshotFormat mode)
{
  return Host::TranslateToCString("Settings", s_display_screenshot_format_display_names[static_cast<size_t>(mode)],
                                  "DisplayScreenshotFormat");
}

const char* Settings::GetDisplayScreenshotFormatExtension(DisplayScreenshotFormat format)
{
  return s_display_screenshot_format_extensions[static_cast<size_t>(format)];
}

std::optional<DisplayScreenshotFormat> Settings::GetDisplayScreenshotFormatFromFileName(const std::string_view filename)
{
  const std::string_view extension = Path::GetExtension(filename);
  int index = 0;
  for (const char* name : s_display_screenshot_format_extensions)
  {
    if (StringUtil::EqualNoCase(extension, name))
      return static_cast<DisplayScreenshotFormat>(index);

    index++;
  }

  return std::nullopt;
}

static constexpr const std::array s_capture_file_name_format_names = {
  "Timestamp",
  "TitleAndTimestamp",
  "TimestampInFolder",
  "TitleAndTimestampInFolder",
};
static_assert(s_capture_file_name_format_names.size() == static_cast<size_t>(CaptureFileNameFormat::Count));
static constexpr const std::array s_capture_file_name_format_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Timestamp", "CaptureFileNameFormat"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Game and Timestamp", "CaptureFileNameFormat"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Timestamp in Game Folder", "CaptureFileNameFormat"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Game and Timestamp in Game Folder", "CaptureFileNameFormat"),
};
static_assert(s_capture_file_name_format_names.size() == static_cast<size_t>(CaptureFileNameFormat::Count));

std::optional<CaptureFileNameFormat> Settings::ParseCaptureFileNameFormat(std::string_view str)
{
  int index = 0;
  for (const char* name : s_capture_file_name_format_names)
  {
    if (str == name)
      return static_cast<CaptureFileNameFormat>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetCaptureFileNameFormatName(CaptureFileNameFormat format)
{
  return s_capture_file_name_format_names[static_cast<size_t>(format)];
}

const char* Settings::GetCaptureFileNameFormatDisplayName(CaptureFileNameFormat format)
{
  return Host::TranslateToCString("Settings", s_capture_file_name_format_display_names[static_cast<size_t>(format)],
                                  "CaptureFileNameFormat");
}

static constexpr const std::array s_display_osd_message_type_names = {
  "Error", "Warning", "Info", "Quick", "Persistent",
};
static_assert(s_display_osd_message_type_names.size() == static_cast<size_t>(OSDMessageType::MaxCount));

const char* Settings::GetDisplayOSDMessageTypeName(OSDMessageType type)
{
  return s_display_osd_message_type_names[static_cast<size_t>(type)];
}

static constexpr const std::array s_notification_location_names = {
  "TopLeft", "TopCenter", "TopRight", "BottomLeft", "BottomCenter", "BottomRight",
};
static_assert(s_notification_location_names.size() == static_cast<size_t>(NotificationLocation::MaxCount));
static constexpr const std::array s_notification_location_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Top Left", "NotificationLocation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Top Center", "NotificationLocation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Top Right", "NotificationLocation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bottom Left", "NotificationLocation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bottom Center", "NotificationLocation"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Bottom Right", "NotificationLocation"),
};
static_assert(s_notification_location_display_names.size() == static_cast<size_t>(NotificationLocation::MaxCount));

std::optional<NotificationLocation> Settings::ParseNotificationLocation(std::string_view str)
{
  int index = 0;
  for (const char* name : s_notification_location_names)
  {
    if (str == name)
      return static_cast<NotificationLocation>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetNotificationLocationName(NotificationLocation location)
{
  return s_notification_location_names[static_cast<size_t>(location)];
}

const char* Settings::GetNotificationLocationDisplayName(NotificationLocation location)
{
  return Host::TranslateToCString("Settings", s_notification_location_display_names[static_cast<size_t>(location)],
                                  "NotificationLocation");
}

static constexpr const std::array s_achievement_challenge_indicator_mode_names = {
  "Disabled",
  "PersistentIcon",
  "TemporaryIcon",
  "Notification",
};
static_assert(s_achievement_challenge_indicator_mode_names.size() ==
              static_cast<size_t>(AchievementChallengeIndicatorMode::MaxCount));
static constexpr const std::array s_achievement_challenge_indicator_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "AchievementChallengeIndicatorMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Show Persistent Icons", "AchievementChallengeIndicatorMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Show Temporary Icons", "AchievementChallengeIndicatorMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Show Notifications", "AchievementChallengeIndicatorMode"),
};
static_assert(s_achievement_challenge_indicator_mode_display_names.size() ==
              static_cast<size_t>(AchievementChallengeIndicatorMode::MaxCount));

std::optional<AchievementChallengeIndicatorMode> Settings::ParseAchievementChallengeIndicatorMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_achievement_challenge_indicator_mode_names)
  {
    if (str == name)
      return static_cast<AchievementChallengeIndicatorMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetAchievementChallengeIndicatorModeName(AchievementChallengeIndicatorMode mode)
{
  return s_achievement_challenge_indicator_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetAchievementChallengeIndicatorModeDisplayName(AchievementChallengeIndicatorMode mode)
{
  return Host::TranslateToCString("Settings",
                                  s_achievement_challenge_indicator_mode_display_names[static_cast<size_t>(mode)],
                                  "AchievementChallengeIndicatorMode");
}

static constexpr const std::array s_achievement_progress_indicator_mode_names = {
  "Disabled",
  "Icon",
  "IconAndTitle",
};
static_assert(s_achievement_progress_indicator_mode_names.size() ==
              static_cast<size_t>(AchievementProgressIndicatorMode::MaxCount));
static constexpr const std::array s_achievement_progress_indicator_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "AchievementProgressIndicatorMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Show Icon", "AchievementProgressIndicatorMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Show Icon and Title", "AchievementProgressIndicatorMode"),
};
static_assert(s_achievement_progress_indicator_mode_display_names.size() ==
              static_cast<size_t>(AchievementProgressIndicatorMode::MaxCount));

std::optional<AchievementProgressIndicatorMode> Settings::ParseAchievementProgressIndicatorMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_achievement_progress_indicator_mode_names)
  {
    if (str == name)
      return static_cast<AchievementProgressIndicatorMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetAchievementProgressIndicatorModeName(AchievementProgressIndicatorMode mode)
{
  return s_achievement_progress_indicator_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetAchievementProgressIndicatorModeDisplayName(AchievementProgressIndicatorMode mode)
{
  return Host::TranslateToCString("Settings",
                                  s_achievement_progress_indicator_mode_display_names[static_cast<size_t>(mode)],
                                  "AchievementProgressIndicatorMode");
}

static constexpr const std::array s_memory_card_type_names = {
  "None", "Shared", "PerGame", "PerGameTitle", "PerGameFileTitle", "NonPersistent",
};
static constexpr const std::array s_memory_card_type_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "No Memory Card", "MemoryCardType"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Shared Between All Games", "MemoryCardType"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Separate Card Per Game (Serial)", "MemoryCardType"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Separate Card Per Game (Title)", "MemoryCardType"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Separate Card Per Game (File Title)", "MemoryCardType"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Non-Persistent Card (Do Not Save)", "MemoryCardType"),
};

std::optional<MemoryCardType> Settings::ParseMemoryCardTypeName(std::string_view str)
{
  int index = 0;
  for (const char* name : s_memory_card_type_names)
  {
    if (str == name)
      return static_cast<MemoryCardType>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetMemoryCardTypeName(MemoryCardType type)
{
  return s_memory_card_type_names[static_cast<size_t>(type)];
}

const char* Settings::GetMemoryCardTypeDisplayName(MemoryCardType type)
{
  return Host::TranslateToCString("Settings", s_memory_card_type_display_names[static_cast<size_t>(type)],
                                  "MemoryCardType");
}

const char* Settings::GetDefaultSharedMemoryCardName(u32 slot)
{
  static constexpr std::array<const char*, NUM_CONTROLLER_AND_CARD_PORTS> default_names = {{
    "shared_card_1.mcd",
    "shared_card_2.mcd",
    "shared_card_3.mcd",
    "shared_card_4.mcd",
    "shared_card_5.mcd",
    "shared_card_6.mcd",
    "shared_card_7.mcd",
    "shared_card_8.mcd",
  }};
  return default_names[std::min(slot, NUM_CONTROLLER_AND_CARD_PORTS - 1)];
}

std::string Settings::GetSharedMemoryCardPath(u32 slot) const
{
  std::string ret;

  if (memory_card_paths[slot].empty())
    ret = Path::Combine(EmuFolders::MemoryCards, GetDefaultSharedMemoryCardName(slot));
  else if (!Path::IsAbsolute(memory_card_paths[slot]))
    ret = Path::Combine(EmuFolders::MemoryCards, memory_card_paths[slot]);
  else
    ret = memory_card_paths[slot];

  return ret;
}

std::string Settings::GetGameMemoryCardPath(std::string_view serial, u32 slot)
{
  return Path::Combine(EmuFolders::MemoryCards, fmt::format("{}_{}.mcd", serial, slot + 1));
}

static constexpr const std::array s_multitap_enable_mode_names = {
  "Disabled",
  "Port1Only",
  "Port2Only",
  "BothPorts",
};
static constexpr const std::array s_multitap_enable_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Disabled", "MultitapMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Enable on Port 1 Only", "MultitapMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Enable on Port 2 Only", "MultitapMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Enable on Ports 1 and 2", "MultitapMode"),
};

std::optional<MultitapMode> Settings::ParseMultitapModeName(std::string_view str)
{
  u32 index = 0;
  for (const char* name : s_multitap_enable_mode_names)
  {
    if (str == name)
      return static_cast<MultitapMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetMultitapModeName(MultitapMode mode)
{
  return s_multitap_enable_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetMultitapModeDisplayName(MultitapMode mode)
{
  return Host::TranslateToCString("Settings", s_multitap_enable_mode_display_names[static_cast<size_t>(mode)],
                                  "MultitapMode");
}

static constexpr const std::array s_mechacon_version_names = {"VC0A", "VC0B", "VC1A", "VC1B", "VD1",  "VC2", "VC1",
                                                              "VC2J", "VC2A", "VC2B", "VC3A", "VC3B", "VC3C"};
static constexpr const std::array s_mechacon_version_display_names = {
  "94/09/19 (VC0A)", "94/11/18 (VC0B)", "95/05/16 (VC1A)", "95/07/24 (VC1B)", "95/07/24 (VD1)",
  "96/08/15 (VC2)",  "96/08/18 (VC1)",  "96/09/12 (VC2J)", "97/01/10 (VC2A)", "97/08/14 (VC2B)",
  "98/06/10 (VC3A)", "99/02/01 (VC3B)", "01/03/06 (VC3C)"};

std::optional<CDROMMechaconVersion> Settings::ParseCDROMMechVersionName(std::string_view str)
{
  u32 index = 0;
  for (const char* name : s_mechacon_version_names)
  {
    if (str == name)
      return static_cast<CDROMMechaconVersion>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetCDROMMechVersionName(CDROMMechaconVersion mode)
{
  return s_mechacon_version_names[static_cast<u32>(mode)];
}

const char* Settings::GetCDROMMechVersionDisplayName(CDROMMechaconVersion mode)
{
  return s_mechacon_version_display_names[static_cast<size_t>(mode)];
}

static constexpr const std::array<u8, 7> s_cdrom_speedup_values = {1, 2, 3, 4, 5, 6, 0};
static constexpr const std::array s_cdrom_read_speedup_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Maximum (Safer)", "CDROMReadSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "None (Double Speed)", "CDROMReadSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "2x (Quad Speed)", "CDROMReadSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "3x (6x Speed)", "CDROMReadSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "4x (8x Speed)", "CDROMReadSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "5x (10x Speed)", "CDROMReadSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "6x (12x Speed)", "CDROMReadSpeedup"),
};
static constexpr const std::array s_cdrom_seek_speedup_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Maximum (Safer)", "CDROMSeekSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "None (Normal Speed)", "CDROMSeekSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "2x", "CDROMSeekSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "3x", "CDROMSeekSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "4x", "CDROMSeekSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "5x", "CDROMSeekSpeedup"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "6x", "CDROMSeekSpeedup"),
};

std::span<const u8> Settings::GetCDROMSpeedupValues()
{
  return s_cdrom_speedup_values;
}

const char* Settings::GetCDROMReadSpeedupDisplayName(u8 speedup)
{
  return (speedup < s_cdrom_read_speedup_display_names.size()) ?
           Host::TranslateToCString("Settings", s_cdrom_read_speedup_display_names[speedup], "CDROMReadSpeedup") :
           "";
}

const char* Settings::GetCDROMSeekSpeedupDisplayName(u8 speedup)
{
  return (speedup < s_cdrom_seek_speedup_display_names.size()) ?
           Host::TranslateToCString("Settings", s_cdrom_seek_speedup_display_names[speedup], "CDROMSeekSpeedup") :
           "";
}

static constexpr const std::array s_save_state_compression_mode_names = {
  "Uncompressed", "DeflateLow", "DeflateDefault", "DeflateHigh", "ZstLow",
  "ZstDefault",   "ZstHigh",    "XZLow",          "XZDefault",   "XZHigh",
};
static constexpr const std::array s_save_state_compression_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Uncompressed", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Deflate (Low)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Deflate (Default)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Deflate (High)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Zstandard (Low)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Zstandard (Default)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Zstandard (High)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "XZ (Low)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "XZ (Default)", "SaveStateCompressionMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "XZ (High)", "SaveStateCompressionMode"),
};
static_assert(s_save_state_compression_mode_names.size() == static_cast<size_t>(SaveStateCompressionMode::Count));
static_assert(s_save_state_compression_mode_display_names.size() ==
              static_cast<size_t>(SaveStateCompressionMode::Count));

std::optional<SaveStateCompressionMode> Settings::ParseSaveStateCompressionModeName(std::string_view str)
{
  u32 index = 0;
  for (const char* name : s_save_state_compression_mode_names)
  {
    if (str == name)
      return static_cast<SaveStateCompressionMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetSaveStateCompressionModeName(SaveStateCompressionMode mode)
{
  return s_save_state_compression_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetSaveStateCompressionModeDisplayName(SaveStateCompressionMode mode)
{
  return Host::TranslateToCString("Settings", s_save_state_compression_mode_display_names[static_cast<size_t>(mode)],
                                  "SaveStateCompressionMode");
}

static constexpr const std::array s_pio_device_type_names = {
  "None",
  "XplorerCart",
};
static constexpr const std::array s_pio_device_type_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "None", "PIODeviceType"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Xplorer/Xploder Cartridge", "PIODeviceType"),
};
static_assert(s_pio_device_type_names.size() == static_cast<size_t>(PIODeviceType::MaxCount));
static_assert(s_pio_device_type_display_names.size() == static_cast<size_t>(PIODeviceType::MaxCount));

std::optional<PIODeviceType> Settings::ParsePIODeviceTypeName(std::string_view str)
{
  u32 index = 0;
  for (const char* name : s_pio_device_type_names)
  {
    if (str == name)
      return static_cast<PIODeviceType>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetPIODeviceTypeModeName(PIODeviceType type)
{
  return s_pio_device_type_names[static_cast<size_t>(type)];
}

const char* Settings::GetPIODeviceTypeModeDisplayName(PIODeviceType type)
{
  return Host::TranslateToCString("Settings", s_pio_device_type_display_names[static_cast<size_t>(type)],
                                  "PIODeviceType");
}

static constexpr const std::array s_audio_stretch_mode_names = {
  "None",
  "Resample",
  "TimeStretch",
};
static constexpr const std::array s_audio_stretch_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Off", "AudioStretchMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Resampling", "AudioStretchMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Time Stretch", "AudioStretchMode"),
};
static constexpr const std::array s_audio_stretch_mode_long_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "Off (Noisy)", "AudioStretchMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Resampling (Pitch Shift)", "AudioStretchMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Time Stretch (Tempo Change, Best Sound)", "AudioStretchMode"),
};
static_assert(s_audio_stretch_mode_names.size() == static_cast<size_t>(AudioStretchMode::Count));
static_assert(s_audio_stretch_mode_display_names.size() == static_cast<size_t>(AudioStretchMode::Count));
static_assert(s_audio_stretch_mode_long_display_names.size() == static_cast<size_t>(AudioStretchMode::Count));

std::optional<AudioStretchMode> Settings::ParseAudioStretchMode(std::string_view str)
{
  int index = 0;
  for (const char* name : s_audio_stretch_mode_names)
  {
    if (str == name)
      return static_cast<AudioStretchMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetAudioStretchModeName(AudioStretchMode mode)
{
  return s_audio_stretch_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetAudioStretchModeDisplayName(AudioStretchMode mode)
{
  return Host::TranslateToCString("Settings", s_audio_stretch_mode_display_names[static_cast<size_t>(mode)],
                                  "AudioStretchMode");
}

const char* Settings::GetAudioStretchModeLongDisplayName(AudioStretchMode mode)
{
  return Host::TranslateToCString("Settings", s_audio_stretch_mode_long_display_names[static_cast<size_t>(mode)],
                                  "AudioStretchMode");
}

static constexpr const std::array s_sio_link_mode_names = {
  "OnDemand", "Loopback", "TTY", "Server", "Client", "RawServer",
};
static constexpr const std::array s_sio_link_mode_display_names = {
  TRANSLATE_DISAMBIG_NOOP("Settings", "On Demand", "SIOLinkMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Loopback Plug", "SIOLinkMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "TTY Console", "SIOLinkMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Link Cable (Server)", "SIOLinkMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Link Cable (Client)", "SIOLinkMode"),
  TRANSLATE_DISAMBIG_NOOP("Settings", "Raw TCP Server", "SIOLinkMode"),
};
static_assert(s_sio_link_mode_names.size() == static_cast<size_t>(SIOLinkMode::MaxCount));
static_assert(s_sio_link_mode_display_names.size() == static_cast<size_t>(SIOLinkMode::MaxCount));

std::optional<SIOLinkMode> Settings::ParseSIOLinkModeName(std::string_view str)
{
  u32 index = 0;
  for (const char* name : s_sio_link_mode_names)
  {
    if (str == name)
      return static_cast<SIOLinkMode>(index);

    index++;
  }

  return std::nullopt;
}

const char* Settings::GetSIOLinkModeName(SIOLinkMode mode)
{
  return s_sio_link_mode_names[static_cast<size_t>(mode)];
}

const char* Settings::GetSIOLinkModeDisplayName(SIOLinkMode mode)
{
  return Host::TranslateToCString("Settings", s_sio_link_mode_display_names[static_cast<size_t>(mode)], "SIOLinkMode");
}

namespace EmuFolders {

static void EnsureFolderExists(const std::string& path);
static std::string LoadPathFromSettings(const SettingsInterface& si, const std::string& root, const char* section,
                                        const char* name, const char* def);

std::string AppRoot;
std::string DataRoot;
std::string Bios;
std::string Cache;
std::string Cheats;
std::string Covers;
std::string GameIcons;
std::string GameSettings;
std::string InputProfiles;
std::string MemoryCards;
std::string Overlays;
std::string Patches;
std::string Resources;
std::string SaveStates;
std::string Screenshots;
std::string Shaders;
std::string Subchannels;
std::string Textures;
std::string UserResources;
std::string Videos;

const char* const CONFIG_SECTION_NAME = "Folders";

} // namespace EmuFolders

std::string EmuFolders::GetDefaultPath(const std::string* ref_folder)
{
  // clang-format off
  std::string_view subdir;
  if (ref_folder == &Bios) subdir = "bios";
  else if (ref_folder == &Cache) subdir = "cache";
  else if (ref_folder == &Cheats) subdir = "cheats";
  else if (ref_folder == &Covers) subdir = "covers";
  else if (ref_folder == &GameIcons) subdir = "gameicons";
  else if (ref_folder == &GameSettings) subdir = "gamesettings";
  else if (ref_folder == &InputProfiles) subdir = "inputprofiles";
  else if (ref_folder == &MemoryCards) subdir = "memcards";
  else if (ref_folder == &Overlays) subdir = "resources" FS_OSPATH_SEPARATOR_STR "overlays";
  else if (ref_folder == &Patches) subdir = "patches";
  else if (ref_folder == &SaveStates) subdir = "savestates";
  else if (ref_folder == &Screenshots) subdir = "screenshots";
  else if (ref_folder == &Shaders) subdir = "shaders";
  else if (ref_folder == &Subchannels) subdir = "subchannels";
  else if (ref_folder == &Textures) subdir = "textures";
  else if (ref_folder == &UserResources) subdir = "resources";
  else if (ref_folder == &Videos) subdir = "videos";
  // clang-format on

  return Path::Combine(DataRoot, subdir);
}

void EmuFolders::SetDefaults()
{
  Bios = Path::Combine(DataRoot, "bios");
  Cache = Path::Combine(DataRoot, "cache");
  Cheats = Path::Combine(DataRoot, "cheats");
  Covers = Path::Combine(DataRoot, "covers");
  GameIcons = Path::Combine(DataRoot, "gameicons");
  GameSettings = Path::Combine(DataRoot, "gamesettings");
  InputProfiles = Path::Combine(DataRoot, "inputprofiles");
  MemoryCards = Path::Combine(DataRoot, "memcards");
  Overlays = Path::Combine(DataRoot, "resources" FS_OSPATH_SEPARATOR_STR "overlays");
  Patches = Path::Combine(DataRoot, "patches");
  SaveStates = Path::Combine(DataRoot, "savestates");
  Screenshots = Path::Combine(DataRoot, "screenshots");
  Shaders = Path::Combine(DataRoot, "shaders");
  Subchannels = Path::Combine(DataRoot, "subchannels");
  Textures = Path::Combine(DataRoot, "textures");
  UserResources = Path::Combine(DataRoot, "resources");
  Videos = Path::Combine(DataRoot, "videos");
}

std::string EmuFolders::LoadPathFromSettings(const SettingsInterface& si, const std::string& root, const char* section,
                                             const char* name, const char* def)
{
  std::string value = si.GetStringValue(section, name, def);
  if (value.empty())
    value = def;
  if (!Path::IsAbsolute(value))
    value = Path::Combine(root, value);
  value = Path::RealPath(value);
  return value;
}

void EmuFolders::LoadConfig(const SettingsInterface& si)
{
  Bios = LoadPathFromSettings(si, DataRoot, Settings::BIOS_SECTION_NAME, "SearchDirectory", "bios");
  Cache = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Cache", "cache");
  Cheats = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Cheats", "cheats");
  Covers = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Covers", "covers");
  GameIcons = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "GameIcons", "gameicons");
  GameSettings = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "GameSettings", "gamesettings");
  InputProfiles = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "InputProfiles", "inputprofiles");
  MemoryCards = LoadPathFromSettings(si, DataRoot, Settings::MEMORY_CARDS_SECTION_NAME, "Directory", "memcards");
  Overlays =
    LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Overlays", "resources" FS_OSPATH_SEPARATOR_STR "overlays");
  Patches = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Patches", "patches");
  SaveStates = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "SaveStates", "savestates");
  Screenshots = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Screenshots", "screenshots");
  Shaders = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Shaders", "shaders");
  Subchannels = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Subchannels", "subchannels");
  Textures = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Textures", "textures");
  UserResources = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "UserResources", "resources");
  Videos = LoadPathFromSettings(si, DataRoot, CONFIG_SECTION_NAME, "Videos", "videos");

  DEV_LOG("BIOS Directory: {}", Bios);
  DEV_LOG("Cache Directory: {}", Cache);
  DEV_LOG("Cheats Directory: {}", Cheats);
  DEV_LOG("Covers Directory: {}", Covers);
  DEV_LOG("Game Icons Directory: {}", GameIcons);
  DEV_LOG("Game Settings Directory: {}", GameSettings);
  DEV_LOG("Input Profile Directory: {}", InputProfiles);
  DEV_LOG("MemoryCards Directory: {}", MemoryCards);
  DEV_LOG("Overlays Directory: {}", Overlays);
  DEV_LOG("Patches Directory: {}", Patches);
  DEV_LOG("Resources Directory: {}", Resources);
  DEV_LOG("SaveStates Directory: {}", SaveStates);
  DEV_LOG("Screenshots Directory: {}", Screenshots);
  DEV_LOG("Shaders Directory: {}", Shaders);
  DEV_LOG("Subchannels Directory: {}", Subchannels);
  DEV_LOG("Textures Directory: {}", Textures);
  DEV_LOG("User Resources Directory: {}", UserResources);
  DEV_LOG("Videos Directory: {}", Videos);
}

void EmuFolders::Save(SettingsInterface& si)
{
  // convert back to relative
  si.SetStringValue(Settings::BIOS_SECTION_NAME, "SearchDirectory", Path::MakeRelative(Bios, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Cache", Path::MakeRelative(Cache, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Cheats", Path::MakeRelative(Cheats, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Covers", Path::MakeRelative(Covers, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "GameIcons", Path::MakeRelative(GameIcons, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "GameSettings", Path::MakeRelative(GameSettings, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "InputProfiles", Path::MakeRelative(InputProfiles, DataRoot).c_str());
  si.SetStringValue(Settings::MEMORY_CARDS_SECTION_NAME, "Directory",
                    Path::MakeRelative(MemoryCards, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Overlays", Path::MakeRelative(Overlays, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Patches", Path::MakeRelative(Patches, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "SaveStates", Path::MakeRelative(SaveStates, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Screenshots", Path::MakeRelative(Screenshots, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Shaders", Path::MakeRelative(Shaders, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Subchannels", Path::MakeRelative(Subchannels, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Textures", Path::MakeRelative(Textures, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "UserResources", Path::MakeRelative(UserResources, DataRoot).c_str());
  si.SetStringValue(CONFIG_SECTION_NAME, "Videos", Path::MakeRelative(Videos, DataRoot).c_str());
}

void EmuFolders::EnsureFolderExists(const std::string& path)
{
  Error error;
  if (!FileSystem::EnsureDirectoryExists(path.c_str(), false, &error))
    ERROR_LOG("Failed to create directory {}: {}", path, error.GetDescription());
}

void EmuFolders::EnsureFoldersExist()
{
  EnsureFolderExists(Bios);
  EnsureFolderExists(Cache);
  EnsureFolderExists(Cheats);
  EnsureFolderExists(Covers);
  EnsureFolderExists(GameIcons);
  EnsureFolderExists(GameSettings);
  EnsureFolderExists(InputProfiles);
  EnsureFolderExists(MemoryCards);
  EnsureFolderExists(Patches);
  EnsureFolderExists(SaveStates);
  EnsureFolderExists(Screenshots);
  EnsureFolderExists(Shaders);
  EnsureFolderExists(Path::Combine(Shaders, "reshade"));
  EnsureFolderExists(Path::Combine(Shaders, "reshade" FS_OSPATH_SEPARATOR_STR "Shaders"));
  EnsureFolderExists(Path::Combine(Shaders, "reshade" FS_OSPATH_SEPARATOR_STR "Textures"));
  EnsureFolderExists(Path::Combine(Shaders, "slang"));
  EnsureFolderExists(Subchannels);
  EnsureFolderExists(Textures);
  EnsureFolderExists(UserResources);
  EnsureFolderExists(Overlays); // Must come after UserResources because it is under it.
  EnsureFolderExists(Videos);
}

std::string EmuFolders::GetOverridableResourcePath(std::string_view name)
{
  std::string upath = Path::Combine(UserResources, name);
  if (FileSystem::FileExists(upath.c_str()))
  {
    if (UserResources != Resources)
      WARNING_LOG("Using user-provided resource file {}", name);
  }
  else
  {
    upath = Path::Combine(Resources, name);
  }

  return upath;
}

bool EmuFolders::IsRunningInPortableMode()
{
  return (AppRoot == DataRoot);
}
