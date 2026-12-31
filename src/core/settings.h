// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include "util/audio_matrix_decoder.h"

#include "common/small_string.h"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

class SettingsInterface;

namespace Log {
enum class Level : u32;
}

enum class RenderAPI : u8;
enum class WindowInfoType : u8;
enum class MediaCaptureBackend : u8;
enum class OSDMessageType : u8;

/// Optional per-setting flags for SettingsAccessor.
enum class SettingFlags : u8
{
  None = 0,
  NoCopy = (1 << 0),          ///< Not copied from global settings to game settings.
  ControllerLayer = (1 << 1), ///< Loaded from the controller settings layer.
  UserPreference = (1 << 2),  ///< Kept when restoring defaults with user preferences ignored.
  PostProcessing = (1 << 3),  ///< Only copied to game settings when post-processing settings are copied.
  MediaCapture = (1 << 4),    ///< Only copied to game settings when media capture settings are copied.
};
IMPLEMENT_ENUM_CLASS_BITWISE_OPERATORS(SettingFlags);

/// Visits each setting in Settings::Serialize(). Each method returns the new value of the setting, which only differs
/// from the passed-in value when loading.
class SettingsAccessor
{
public:
  virtual ~SettingsAccessor();

  bool Bool(bool value, const char* section, const char* key, bool default_value,
            SettingFlags flags = SettingFlags::None);
  float Float(float value, const char* section, const char* key, float default_value,
              SettingFlags flags = SettingFlags::None);
  float Float(float value, const char* section, const char* key, float default_value, float min_value, float max_value,
              SettingFlags flags = SettingFlags::None);
  template<typename T>
  T Int(T value, const char* section, const char* key, std::type_identity_t<T> default_value,
        SettingFlags flags = SettingFlags::None);
  template<typename T>
  T Int(T value, const char* section, const char* key, std::type_identity_t<T> default_value,
        std::type_identity_t<T> min_value, std::type_identity_t<T> max_value, SettingFlags flags = SettingFlags::None);
  template<typename T, typename ParseFunction>
  T Enum(T value, const char* section, const char* key, std::type_identity_t<T> default_value,
         ParseFunction parse_function, SettingFlags flags = SettingFlags::None);
  void String(std::string& value, const char* section, const char* key, std::string_view default_value = {},
              SettingFlags flags = SettingFlags::None);

  /// Visits a key which is not stored in Settings. Does nothing when loading.
  void Key(const char* section, const char* key, SettingFlags flags = SettingFlags::None);

  /// Visits every key in a section. Does nothing when loading.
  void Section(const char* section, SettingFlags flags = SettingFlags::None);

protected:
  /// Returns the layer to load the value from, or nullptr if the value should be left unchanged.
  virtual const SettingsInterface* Access(const char* section, const char* key, SettingFlags flags) = 0;
  virtual void AccessSection(const char* section, SettingFlags flags) = 0;
};

/// Removes visited settings, so that they revert to their defaults. Settings with any of skip_flags are left alone.
class SettingsClearer final : public SettingsAccessor
{
public:
  SettingsClearer(SettingsInterface& si, SettingFlags skip_flags);

protected:
  const SettingsInterface* Access(const char* section, const char* key, SettingFlags flags) override;
  void AccessSection(const char* section, SettingFlags flags) override;

private:
  SettingsInterface& m_si;
  SettingFlags m_skip_flags;
};

/// Copies visited settings which are present in src to dst, and removes those which are not.
/// Settings with any of skip_flags are left alone.
class SettingsCopier final : public SettingsAccessor
{
public:
  SettingsCopier(SettingsInterface& dst, const SettingsInterface& src, SettingFlags skip_flags);

protected:
  const SettingsInterface* Access(const char* section, const char* key, SettingFlags flags) override;
  void AccessSection(const char* section, SettingFlags flags) override;

private:
  SettingsInterface& m_dst;
  const SettingsInterface& m_src;
  SettingFlags m_skip_flags;
};

struct GPUSettings
{
  GPUSettings();

  GPURenderer gpu_renderer = DEFAULT_GPU_RENDERER;
  u8 gpu_resolution_scale = 1;
  u8 gpu_multisamples = 1;
  u8 gpu_downsample_scale = 1;

  GPUTextureFilter gpu_texture_filter : 5 = DEFAULT_GPU_TEXTURE_FILTER;
  GPUDitheringMode gpu_dithering_mode : 3 = DEFAULT_GPU_DITHERING_MODE;
  GPUTextureFilter gpu_sprite_texture_filter : 5 = DEFAULT_GPU_TEXTURE_FILTER;
  GPULineDetectMode gpu_line_detect_mode : 3 = DEFAULT_GPU_LINE_DETECT_MODE;
  GPUDownsampleMode gpu_downsample_mode : 2 = DEFAULT_GPU_DOWNSAMPLE_MODE;
  GPUWireframeMode gpu_wireframe_mode : 2 = DEFAULT_GPU_WIREFRAME_MODE;
  SettingOverrideMode display_exclusive_fullscreen_control : 2 = SettingOverrideMode::Automatic;

  DisplayDeinterlacingMode display_deinterlacing_mode = DEFAULT_DISPLAY_DEINTERLACING_MODE;
  DisplayFineCropMode display_fine_crop_mode = DEFAULT_DISPLAY_FINE_CROP_MODE;
  DisplayAlignment display_alignment = DEFAULT_DISPLAY_ALIGNMENT;
  DisplayRotation display_rotation = DEFAULT_DISPLAY_ROTATION;
  DisplayScalingMode display_scaling = DEFAULT_DISPLAY_SCALING;
  DisplayScalingMode display_scaling_24bit = DEFAULT_DISPLAY_SCALING;
  DisplayScreenshotMode display_screenshot_mode = DEFAULT_DISPLAY_SCREENSHOT_MODE;
  u8 gpu_max_queued_frames = DEFAULT_GPU_MAX_QUEUED_FRAMES;
  u16 gpu_filter_framebuffer_uploads_minimum_width = 1;
  u16 gpu_filter_framebuffer_uploads_minimum_height = 1;

  bool gpu_use_thread : 1 = true;
  bool gpu_use_software_renderer_for_readbacks : 1 = false;
  bool gpu_use_software_renderer_for_memory_states : 1 = false; // TODO: REMOVE ME
  bool gpu_use_debug_device : 1 = false;
  bool gpu_use_debug_device_gpu_validation : 1 = false;
  bool gpu_prefer_gles_context : 1 = DEFAULT_GPU_PREFER_GLES_CONTEXT;
  bool gpu_disable_shader_cache : 1 = false;
  bool gpu_disable_dual_source_blend : 1 = false;
  bool gpu_disable_framebuffer_fetch : 1 = false;
  bool gpu_disable_texture_buffers : 1 = false;
  bool gpu_disable_texture_copy_to_self : 1 = false;
  bool gpu_disable_memory_import : 1 = false;
  bool gpu_disable_raster_order_views : 1 = false;
  bool gpu_disable_compute_shaders : 1 = false;
  bool gpu_disable_compressed_textures : 1 = false;
  bool gpu_automatic_resolution_scale : 1 = false;
  bool gpu_per_sample_shading : 1 = false;
  bool gpu_scaled_interlacing : 1 = true;
  bool gpu_force_round_texcoords : 1 = false;
  bool gpu_disable_upscaled_direct_textures : 1 = false;
  bool gpu_filter_framebuffer_uploads : 1 = false;
  bool gpu_modulation_crop : 1 = false;
  bool gpu_sw_texture_cache : 1 = false;
  bool gpu_texture_cache : 1 = false;
  bool gpu_show_vram : 1 = false;

  bool gpu_pgxp_enable : 1 = false;
  bool gpu_pgxp_texture_correction : 1 = true;
  bool gpu_pgxp_color_correction : 1 = false;
  bool gpu_pgxp_depth_buffer : 1 = false;
  bool gpu_pgxp_transparent_depth : 1 = false;

  bool display_24bit_deblocking : 1 = false;
  bool display_24bit_chroma_smoothing : 1 = false;
  bool display_show_messages : 1 = true;
  bool display_animate_messages : 1 = true;
  bool display_blur_message_backgrounds : 1 = true;
  bool display_show_fps : 1 = false;
  bool display_show_speed : 1 = false;
  bool display_show_gpu_stats : 1 = false;
  bool display_show_resolution : 1 = false;
  bool display_show_latency_stats : 1 = false;
  bool display_show_sio_stats : 1 = false;
  bool display_show_cpu_usage : 1 = false;
  bool display_show_gpu_usage : 1 = false;
  bool display_show_frame_times : 1 = false;
  bool display_show_frame_number : 1 = false;
  bool display_show_status_indicators : 1 = true;
  bool display_show_inputs : 1 = false;
  bool display_show_enhancements : 1 = false;
  bool display_auto_resize_window : 1 = false;

  bool achievements_rich_presence_monitor : 1 = false;

  u8 debug_window_visibility = 0;

  NotificationLocation display_osd_message_location = DEFAULT_OSD_MESSAGE_LOCATION;

  // achievements
  NotificationLocation achievements_notification_location = DEFAULT_ACHIEVEMENT_NOTIFICATION_LOCATION;
  NotificationLocation achievements_indicator_location = DEFAULT_ACHIEVEMENT_INDICATOR_LOCATION;
  AchievementChallengeIndicatorMode achievements_challenge_indicator_mode =
    DEFAULT_ACHIEVEMENT_CHALLENGE_INDICATOR_MODE;
  AchievementProgressIndicatorMode achievements_progress_indicator_mode = DEFAULT_ACHIEVEMENT_PROGRESS_INDICATOR_MODE;
  s16 achievements_notification_scale = ACHIEVEMENT_NOTIFICATION_SCALE_AUTO;
  s16 achievements_indicator_scale = ACHIEVEMENT_NOTIFICATION_SCALE_AUTO;

  std::array<s16, 4> display_fine_crop_amount = {};

  float display_osd_scale = DEFAULT_OSD_SCALE;
  float display_osd_margin = 0.0f;

  std::array<float, 4> display_osd_message_duration = DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS;

  float gpu_pgxp_depth_clear_threshold = 0.0f;
  float gpu_pgxp_depth_bias = DEFAULT_GPU_PGXP_DEPTH_BIAS;

  // texture replacements
  struct TextureReplacementSettings
  {
    struct Configuration
    {
      static constexpr u32 DEFAULT_MAX_HASH_CACHE_ENTRIES = 1200;
      static constexpr u32 DEFAULT_MAX_HASH_CACHE_VRAM_USAGE_MB = 2048;
      static constexpr u32 DEFAULT_MAX_REPLACEMENT_CACHE_VRAM_USAGE_MB = 512;

      constexpr Configuration() = default;

      u32 max_hash_cache_entries = DEFAULT_MAX_HASH_CACHE_ENTRIES;
      u32 max_hash_cache_vram_usage_mb = DEFAULT_MAX_HASH_CACHE_VRAM_USAGE_MB;
      u32 max_replacement_cache_vram_usage_mb = DEFAULT_MAX_REPLACEMENT_CACHE_VRAM_USAGE_MB;

      u16 max_vram_write_splits = 0;
      u16 max_vram_write_coalesce_width = 0;
      u16 max_vram_write_coalesce_height = 0;
      u16 texture_dump_width_threshold = 16;
      u16 texture_dump_height_threshold = 16;

      u16 vram_write_dump_width_threshold = 128;
      u16 vram_write_dump_height_threshold = 128;

      bool dump_texture_pages : 1 = false;
      bool dump_full_texture_pages : 1 = false;
      bool dump_texture_force_alpha_channel : 1 = false;
      bool dump_vram_write_force_alpha_channel : 1 = true;
      bool dump_c16_textures : 1 = false;
      bool reduce_palette_range : 1 = true;
      bool convert_copies_to_writes : 1 = false;
      bool replacement_scale_linear_filter : 1 = false;

      bool operator==(const Configuration& rhs) const;
      bool operator!=(const Configuration& rhs) const;

      std::string ExportToYAML(bool comment) const;
    };

    bool enable_texture_replacements : 1 = false;
    bool enable_vram_write_replacements : 1 = false;
    bool always_track_uploads : 1 = false;
    bool preload_textures : 1 = false;
    bool async_texture_loading : 1 = true;

    bool dump_textures : 1 = false;
    bool dump_replaced_textures : 1 = true;
    bool dump_vram_writes : 1 = false;

    Configuration config;

    bool operator==(const TextureReplacementSettings& rhs) const;
    bool operator!=(const TextureReplacementSettings& rhs) const;
  } texture_replacements;

  float GetPGXPDepthClearThreshold() const;
  void SetPGXPDepthClearThreshold(float value);

  ALWAYS_INLINE bool IsUsingSoftwareRenderer() const { return (gpu_renderer == GPURenderer::Software); }
  ALWAYS_INLINE bool IsUsingTrueColor() const { return (gpu_dithering_mode >= GPUDitheringMode::TrueColor); }
  ALWAYS_INLINE bool IsUsingDithering() const { return (gpu_dithering_mode < GPUDitheringMode::TrueColor); }
  ALWAYS_INLINE bool IsUsingShaderBlending() const
  {
    return (gpu_dithering_mode == GPUDitheringMode::UnscaledShaderBlend ||
            gpu_dithering_mode == GPUDitheringMode::ScaledShaderBlend);
  }
  ALWAYS_INLINE bool IsUsingScaledDithering() const
  {
    return (gpu_dithering_mode == GPUDitheringMode::Scaled ||
            gpu_dithering_mode == GPUDitheringMode::ScaledShaderBlend);
  }
  ALWAYS_INLINE bool IsUsingIntegerDisplayScaling(bool is_24bit) const
  {
    const DisplayScalingMode mode = is_24bit ? display_scaling_24bit : display_scaling;
    return (mode == DisplayScalingMode::NearestInteger || mode == DisplayScalingMode::BilinearInteger);
  }

  ALWAYS_INLINE bool UsingPGXPDepthBuffer() const { return gpu_pgxp_enable && gpu_pgxp_depth_buffer; }

  static constexpr GPURenderer DEFAULT_GPU_RENDERER = GPURenderer::Automatic;
  static constexpr GPUTextureFilter DEFAULT_GPU_TEXTURE_FILTER = GPUTextureFilter::Nearest;
  static constexpr GPUDitheringMode DEFAULT_GPU_DITHERING_MODE = GPUDitheringMode::TrueColor;
  static constexpr GPULineDetectMode DEFAULT_GPU_LINE_DETECT_MODE = GPULineDetectMode::Disabled;
  static constexpr GPUDownsampleMode DEFAULT_GPU_DOWNSAMPLE_MODE = GPUDownsampleMode::Disabled;
  static constexpr GPUWireframeMode DEFAULT_GPU_WIREFRAME_MODE = GPUWireframeMode::Disabled;
  static constexpr GPUDumpCompressionMode DEFAULT_GPU_DUMP_COMPRESSION_MODE = GPUDumpCompressionMode::ZstDefault;
  static constexpr float DEFAULT_GPU_PGXP_DEPTH_THRESHOLD = 4096.0f;
  static constexpr float DEFAULT_GPU_PGXP_DEPTH_BIAS = 1.0f; // millionths of depth per polygon
  static constexpr float GPU_PGXP_DEPTH_THRESHOLD_SCALE = 65536.0f;

  static constexpr DisplayDeinterlacingMode DEFAULT_DISPLAY_DEINTERLACING_MODE = DisplayDeinterlacingMode::Progressive;
  static constexpr DisplayCropMode DEFAULT_DISPLAY_CROP_MODE = DisplayCropMode::Overscan;
  static constexpr DisplayAspectRatio DEFAULT_DISPLAY_ASPECT_RATIO = DisplayAspectRatio::Auto();
  static constexpr DisplayFineCropMode DEFAULT_DISPLAY_FINE_CROP_MODE = DisplayFineCropMode::None;
  static constexpr DisplayAlignment DEFAULT_DISPLAY_ALIGNMENT = DisplayAlignment::Center;
  static constexpr DisplayRotation DEFAULT_DISPLAY_ROTATION = DisplayRotation::Normal;
  static constexpr DisplayScalingMode DEFAULT_DISPLAY_SCALING = DisplayScalingMode::BilinearSmooth;
  static constexpr DisplayScreenshotMode DEFAULT_DISPLAY_SCREENSHOT_MODE = DisplayScreenshotMode::ScreenResolution;
  static constexpr float DEFAULT_DISPLAY_PRE_FRAME_SLEEP_BUFFER = 2.0f;
  static constexpr float DEFAULT_OSD_SCALE = 100.0f;
  static constexpr NotificationLocation DEFAULT_OSD_MESSAGE_LOCATION = NotificationLocation::TopLeft;

  static const std::array<float, 4> DEFAULT_DISPLAY_OSD_MESSAGE_DURATIONS;

  static constexpr AchievementChallengeIndicatorMode DEFAULT_ACHIEVEMENT_CHALLENGE_INDICATOR_MODE =
    AchievementChallengeIndicatorMode::Notification;
  static constexpr AchievementProgressIndicatorMode DEFAULT_ACHIEVEMENT_PROGRESS_INDICATOR_MODE =
    AchievementProgressIndicatorMode::IconAndTitle;
  static constexpr NotificationLocation DEFAULT_ACHIEVEMENT_NOTIFICATION_LOCATION = NotificationLocation::TopLeft;
  static constexpr NotificationLocation DEFAULT_ACHIEVEMENT_INDICATOR_LOCATION = NotificationLocation::BottomRight;
  static constexpr s16 ACHIEVEMENT_NOTIFICATION_SCALE_OSD_SCALE = -1;
  static constexpr s16 ACHIEVEMENT_NOTIFICATION_SCALE_AUTO = 0;

  static constexpr u8 DEFAULT_GPU_MAX_QUEUED_FRAMES = 2;
  static constexpr bool DEFAULT_GPU_PREFER_GLES_CONTEXT = false;
  static constexpr bool DEFAULT_OPTIMAL_FRAME_PACING = true;
};

struct Settings : public GPUSettings
{
  Settings();

  u32 cpu_overclock_numerator = 1;
  u32 cpu_overclock_denominator = 1;

  TickCount dma_max_slice_cycles = DEFAULT_DMA_MAX_SLICE_CYCLES;
  TickCount dma_halt_cycles = DEFAULT_DMA_HALT_CYCLES;
  TickCount gpu_max_run_ahead_cycles = DEFAULT_GPU_MAX_RUN_AHEAD_CYCLES;

  ConsoleRegion region = DEFAULT_CONSOLE_REGION;
  ForceVideoTimingMode gpu_force_video_timing = DEFAULT_FORCE_VIDEO_TIMING_MODE;

  CPUExecutionMode cpu_execution_mode = DEFAULT_CPU_EXECUTION_MODE;
  CPUFastmemMode cpu_fastmem_mode = DEFAULT_CPU_FASTMEM_MODE;
  CPURAMSize cpu_ram_size = DEFAULT_CPU_RAM_SIZE;
  GPUVRAMSize gpu_vram_size = DEFAULT_GPU_VRAM_SIZE;
  bool cpu_overclock_enable : 1 = false;
  bool cpu_overclock_active : 1 = false;
  bool cpu_recompiler_memory_exceptions : 1 = false;
  bool cpu_recompiler_block_linking : 1 = true;
  bool cpu_recompiler_icache : 1 = false;
  bool cpu_idle_fast_forward : 1 = true;
  bool cpu_idle_timeout_scale : 1 = true;

  bool gpu_disable_textures : 1 = false;
  bool gpu_disable_vertex_lighting : 1 = false;
  bool gpu_widescreen_rendering : 1 = false;
  bool gpu_widescreen_hack : 1 = false;
  bool gpu_pgxp_culling : 1 = true;
  bool gpu_pgxp_vertex_cache : 1 = false;
  bool gpu_pgxp_cpu : 1 = false;
  bool gpu_pgxp_disable_2d : 1 = false;
  bool gpu_dump_cpu_to_vram_copies : 1 = false;
  bool gpu_dump_vram_to_cpu_copies : 1 = false;
  bool gpu_mid_frame_scanout : 1 = false;
  bool gpu_draw_oversized_polygons : 1 = false;

  bool display_optimal_frame_pacing : 1 = DEFAULT_OPTIMAL_FRAME_PACING;
  bool display_pre_frame_sleep : 1 = false;
  bool display_skip_presenting_duplicate_frames : 1 = false;
  bool display_vsync : 1 = false;
  bool display_force_4_3_for_24bit : 1 = false;

  bool mdec_use_old_routines : 1 = false;
  bool mdec_disable_cdrom_speedup : 1 = false;

  bool spu_immediate_key_on_off : 1 = false;

  bool pcdrv_enable : 1 = false;
  bool pcdrv_enable_writes : 1 = false;
  bool pcsx_expansion_region_enable : 1 = false;

  bool pio_switch_active : 1 = true;
  bool pio_flash_write_enable : 1 = false;

  bool memory_card_use_playlist_title : 1 = true;
  bool memory_card_fast_forward_access : 1 = false;
  bool fast_forward_loading : 1 = false;

  bool cdrom_region_check : 1 = false;
  bool cdrom_subq_skew : 1 = false;
  bool cdrom_load_image_to_ram : 1 = false;
  bool cdrom_load_image_patches : 1 = false;
  bool cdrom_mute_cd_audio : 1 = false;
  bool cdrom_auto_disc_change : 1 = false;

  bool bios_tty_logging : 1 = false;
  bool bios_patch_fast_boot : 1 = DEFAULT_FAST_BOOT_VALUE;
  bool bios_fast_forward_boot : 1 = false;
  bool bios_reset_spu_on_game_start : 1 = false;

  bool rewind_enable : 1 = false;
  bool runahead_for_analog_input : 1 = false;

  bool apply_compatibility_settings : 1 = true;
  bool apply_game_settings : 1 = true;
  bool auto_enable_patches : 1 = true;
  bool apply_patches_without_restart : 1 = false;
  bool load_devices_from_save_states : 1 = false;

  bool audio_output_muted : 1 = false;
  bool audio_output_latency_minimal : 1 = DEFAULT_AUDIO_OUTPUT_LATENCY_MINIMAL;
  bool audio_stretch_use_quickseek : 1 = DEFAULT_AUDIO_STRETCH_USE_QUICKSEEK;
  bool audio_stretch_use_aa_filter : 1 = DEFAULT_AUDIO_STRETCH_USE_AA_FILTER;
  bool audio_surround_lfe : 1 = DEFAULT_AUDIO_SURROUND_LFE;
  bool audio_surround_rear_ambience : 1 = DEFAULT_AUDIO_SURROUND_REAR_AMBIENCE;
  bool audio_surround_multiband : 1 = DEFAULT_AUDIO_SURROUND_MULTIBAND;

  bool sync_to_host_refresh_rate : 1 = false;
  bool inhibit_screensaver : 1 = true;
  bool pause_on_focus_loss : 1 = false;
  bool mute_on_focus_loss : 1 = false;
  bool reduce_idle_frame_rate : 1 = true;
  bool pause_on_controller_disconnection : 1 = false;
  bool disable_background_input : 1 = false;
  bool save_state_on_exit : 1 = true;
  bool create_save_state_backups : 1 = DEFAULT_SAVE_STATE_BACKUPS;
  bool confirm_power_off : 1 = true;
  bool disable_all_enhancements : 1 = false;
  bool enable_discord_presence : 1 = false;
  bool export_shared_memory : 1 = false;
  bool gpu_dump_fast_replay_mode : 1 = false;
  bool gpu_pgxp_preserve_proj_fp : 1 = false;
  bool gpu_pgxp_normalize_depth : 1 = false;

  // achievements
  bool achievements_enabled : 1 = false;
  bool achievements_hardcore_mode : 1 = false;
  bool achievements_encore_mode : 1 = false;
  bool achievements_spectator_mode : 1 = false;
  bool achievements_track_unpromoted : 1 = false;
  bool achievements_use_raintegration : 1 = false;
  bool achievements_notifications : 1 = true;
  bool achievements_leaderboard_notifications : 1 = true;
  bool achievements_leaderboard_trackers : 1 = true;
  bool achievements_sound_effects : 1 = true;
  bool achievements_prefetch_badges : 1 = DEFAULT_ACHIEVEMENT_BADGE_PREFETCH;

  u8 cdrom_read_speedup = 1;
  u8 cdrom_seek_speedup = 1;
  u8 cdrom_cd_audio_volume = 100;
  u32 cdrom_max_seek_speedup_cycles = DEFAULT_CDROM_MAX_SEEK_SPEEDUP_CYCLES;
  u32 cdrom_max_read_speedup_cycles = DEFAULT_CDROM_MAX_READ_SPEEDUP_CYCLES;
  CDROMMechaconVersion cdrom_mechacon_version = DEFAULT_CDROM_MECHACON_VERSION;

  u8 runahead_frames = 0;
  u16 rewind_buffer_size_mb = DEFAULT_REWIND_BUFFER_SIZE_MB;

  DisplayScreenshotFormat display_screenshot_format = DEFAULT_DISPLAY_SCREENSHOT_FORMAT;
  u8 display_screenshot_quality = DEFAULT_DISPLAY_SCREENSHOT_QUALITY;
  CaptureFileNameFormat display_screenshot_filename_format = DEFAULT_DISPLAY_SCREENSHOT_FILENAME_FORMAT;

  SaveStateCompressionMode save_state_compression = DEFAULT_SAVE_STATE_COMPRESSION_MODE;

  u8 audio_output_volume = 100;
  u8 audio_fast_forward_volume = 100;

  u8 achievements_notification_duration = DEFAULT_ACHIEVEMENT_NOTIFICATION_TIME;
  u8 achievements_leaderboard_duration = DEFAULT_LEADERBOARD_NOTIFICATION_TIME;

  SettingOverrideMode gpu_pgxp_vertex_cache_mode = SettingOverrideMode::Automatic;
  SettingOverrideMode gpu_pgxp_cpu_mode = SettingOverrideMode::Automatic;
  SettingOverrideMode gpu_pgxp_preserve_proj_fp_mode = SettingOverrideMode::Automatic;
  GPUPGXPDepthNormalizationMode gpu_pgxp_normalize_depth_mode = GPUPGXPDepthNormalizationMode::Automatic;
  float gpu_pgxp_tolerance = -1.0f;

  DisplayAspectRatio display_aspect_ratio = DEFAULT_DISPLAY_ASPECT_RATIO;
  s16 display_active_start_offset = 0;
  s16 display_active_end_offset = 0;
  s8 display_line_start_offset = 0;
  s8 display_line_end_offset = 0;
  DisplayCropMode display_crop_mode = DEFAULT_DISPLAY_CROP_MODE;
  SettingOverrideMode display_mailbox_presentation = SettingOverrideMode::Automatic;

  float emulation_speed = 1.0f;
  float fast_forward_speed = 0.0f;
  float turbo_speed = 0.0f;

  float rewind_save_frequency = DEFAULT_REWIND_SAVE_FREQUENCY;

  float display_pre_frame_sleep_buffer = DEFAULT_DISPLAY_PRE_FRAME_SLEEP_BUFFER;

  std::array<ControllerType, NUM_CONTROLLER_AND_CARD_PORTS> controller_types{};
  std::array<MemoryCardType, NUM_CONTROLLER_AND_CARD_PORTS> memory_card_types{};
  std::array<std::string, NUM_CONTROLLER_AND_CARD_PORTS> memory_card_paths{};

  MultitapMode multitap_mode = DEFAULT_MULTITAP_MODE;

  PIODeviceType pio_device_type = DEFAULT_PIO_DEVICE_TYPE;

  u8 cdrom_readahead_sectors = DEFAULT_CDROM_READAHEAD_SECTORS;
  u8 cdrom_physical_readahead_sectors = DEFAULT_CDROM_PHYSICAL_READAHEAD_SECTORS;

  SIOLinkMode sio_link_mode = DEFAULT_SIO_LINK_MODE;
  u16 sio_link_port = DEFAULT_SIO_LINK_PORT;
  u16 sio_link_latency = DEFAULT_SIO_LINK_LATENCY;

  AudioBackend audio_backend = AudioStream::DEFAULT_BACKEND;
  u8 audio_sound_effect_volume = 100;
  AudioStretchMode audio_stretch_mode = DEFAULT_AUDIO_STRETCH_MODE;
  AudioSurroundMode audio_surround_mode = DEFAULT_AUDIO_SURROUND_MODE;
  u16 audio_buffer_ms = DEFAULT_AUDIO_BUFFER_MS;
  u16 audio_output_latency_ms = DEFAULT_AUDIO_OUTPUT_LATENCY_MS;
  u16 audio_stretch_sequence_length_ms = DEFAULT_AUDIO_STRETCH_SEQUENCE_LENGTH;
  u16 audio_stretch_seekwindow_ms = DEFAULT_AUDIO_STRETCH_SEEKWINDOW;
  u16 audio_stretch_overlap_ms = DEFAULT_AUDIO_STRETCH_OVERLAP;

  std::string gpu_adapter;
  std::string audio_driver;
  std::string audio_output_device;

  std::string pio_flash_image_path;

  std::string sio_link_address;

  std::string pcdrv_root;

  u16 gdb_server_port = DEFAULT_GDB_SERVER_PORT;
  bool enable_gdb_server = false;

  ALWAYS_INLINE bool IsRunaheadEnabled() const { return (runahead_frames > 0); }

  ALWAYS_INLINE bool UsingPGXPCPUMode() const { return (gpu_pgxp_enable && gpu_pgxp_cpu); }

  /// Returns the default type for the specified port.
  ALWAYS_INLINE static ControllerType GetDefaultControllerType(u32 pad)
  {
    return (pad == 0) ? DEFAULT_CONTROLLER_1_TYPE : DEFAULT_CONTROLLER_2_TYPE;
  }

  bool HasAnyPerGameMemoryCards() const;

  /// Returns the default path to a memory card.
  static const char* GetDefaultSharedMemoryCardName(u32 slot);
  std::string GetSharedMemoryCardPath(u32 slot) const;

  /// Returns the default path to a memory card for a specific game.
  static std::string GetGameMemoryCardPath(std::string_view serial, u32 slot);

  static void CPUOverclockPercentToFraction(u32 percent, u32* numerator, u32* denominator);
  static u32 CPUOverclockFractionToPercent(u32 numerator, u32 denominator);

  void SetCPUOverclockPercent(u32 percent);
  u32 GetCPUOverclockPercent() const;
  void UpdateOverclockActive();

  void Load(const SettingsInterface& si, const SettingsInterface& controller_si);
  void LoadPGXPSettings(const SettingsInterface& si);
  void Serialize(SettingsAccessor& intf);
  void SerializePGXPSettings(SettingsAccessor& intf);

  void ApplySettingRestrictions();
  void FixIncompatibleSettings(const SettingsInterface& si, bool display_osd_messages);

  bool AreGPUDeviceSettingsChanged(const Settings& old_settings) const;

  static std::span<const char* const> GetSectionSaveOrder();

  /// Initializes configuration.
  static void SerializeLogConfig(SettingsAccessor& intf);
  static void UpdateLogConfig(const SettingsInterface& si);

  static void SetDefaultControllerConfig(SettingsInterface& si);
  static void SetDefaultHotkeyConfig(SettingsInterface& si);

  static std::optional<Log::Level> ParseLogLevelName(std::string_view str);
  static const char* GetLogLevelName(Log::Level level);
  static const char* GetLogLevelDisplayName(Log::Level level);

  static std::optional<ConsoleRegion> ParseConsoleRegionName(std::string_view str);
  static const char* GetConsoleRegionName(ConsoleRegion region);
  static const char* GetConsoleRegionDisplayName(ConsoleRegion region);

  static std::optional<DiscRegion> ParseDiscRegionName(std::string_view str);
  static const char* GetDiscRegionName(DiscRegion region);
  static const char* GetDiscRegionDisplayName(DiscRegion region);

  static std::optional<CPUExecutionMode> ParseCPUExecutionMode(std::string_view str);
  static const char* GetCPUExecutionModeName(CPUExecutionMode mode);
  static const char* GetCPUExecutionModeDisplayName(CPUExecutionMode mode);

  static std::optional<CPUFastmemMode> ParseCPUFastmemMode(std::string_view str);
  static const char* GetCPUFastmemModeName(CPUFastmemMode mode);
  static const char* GetCPUFastmemModeDisplayName(CPUFastmemMode mode);

  static std::optional<CPURAMSize> ParseCPURAMSize(std::string_view str);
  static const char* GetCPURAMSizeName(CPURAMSize size);
  static const char* GetCPURAMSizeDisplayName(CPURAMSize size);
  static u32 GetCPURAMSizeBytes(CPURAMSize size);
  static std::optional<CPURAMSize> GetCPURAMSizeForBytes(u32 bytes);
  static bool IsCPURAMSizeForced(CPURAMSize size);
  static CPURAMSize GetForcedCPURAMSize(CPURAMSize size);

  static std::optional<GPUVRAMSize> ParseGPUVRAMSize(std::string_view str);
  static const char* GetGPUVRAMSizeName(GPUVRAMSize size);
  static const char* GetGPUVRAMSizeDisplayName(GPUVRAMSize size);

  static std::optional<GPURenderer> ParseRendererName(std::string_view str);
  static const char* GetRendererName(GPURenderer renderer);
  static const char* GetRendererDisplayName(GPURenderer renderer);
  static RenderAPI GetRenderAPIForRenderer(GPURenderer renderer);
  static GPURenderer GetRendererForRenderAPI(RenderAPI api);

  static std::optional<GPUTextureFilter> ParseTextureFilterName(std::string_view str);
  static const char* GetTextureFilterName(GPUTextureFilter filter);
  static const char* GetTextureFilterDisplayName(GPUTextureFilter filter);

  static std::optional<GPUDitheringMode> ParseGPUDitheringModeName(std::string_view str);
  static const char* GetGPUDitheringModeName(GPUDitheringMode mode);
  static const char* GetGPUDitheringModeDisplayName(GPUDitheringMode mode);

  static std::optional<GPULineDetectMode> ParseLineDetectModeName(std::string_view str);
  static const char* GetLineDetectModeName(GPULineDetectMode filter);
  static const char* GetLineDetectModeDisplayName(GPULineDetectMode filter);

  static std::optional<GPUPGXPDepthNormalizationMode> ParsePGXPDepthNormalizationModeName(std::string_view str);
  static const char* GetPGXPDepthNormalizationModeName(GPUPGXPDepthNormalizationMode mode);
  static const char* GetPGXPDepthNormalizationModeDisplayName(GPUPGXPDepthNormalizationMode mode);

  static std::optional<GPUDownsampleMode> ParseDownsampleModeName(std::string_view str);
  static const char* GetDownsampleModeName(GPUDownsampleMode mode);
  static const char* GetDownsampleModeDisplayName(GPUDownsampleMode mode);

  static std::optional<GPUWireframeMode> ParseGPUWireframeMode(std::string_view str);
  static const char* GetGPUWireframeModeName(GPUWireframeMode mode);
  static const char* GetGPUWireframeModeDisplayName(GPUWireframeMode mode);

  static std::optional<GPUDumpCompressionMode> ParseGPUDumpCompressionMode(std::string_view str);
  static const char* GetGPUDumpCompressionModeName(GPUDumpCompressionMode mode);
  static const char* GetGPUDumpCompressionModeDisplayName(GPUDumpCompressionMode mode);

  static std::optional<DisplayDeinterlacingMode> ParseDisplayDeinterlacingMode(std::string_view str);
  static const char* GetDisplayDeinterlacingModeName(DisplayDeinterlacingMode mode);
  static const char* GetDisplayDeinterlacingModeDisplayName(DisplayDeinterlacingMode mode);

  static std::optional<DisplayCropMode> ParseDisplayCropMode(std::string_view str);
  static const char* GetDisplayCropModeName(DisplayCropMode crop_mode);
  static const char* GetDisplayCropModeDisplayName(DisplayCropMode crop_mode);

  static std::optional<DisplayFineCropMode> ParseDisplayFineCropMode(std::string_view str);
  static const char* GetDisplayFineCropModeName(DisplayFineCropMode mode);
  static const char* GetDisplayFineCropModeDisplayName(DisplayFineCropMode mode);

  static std::optional<DisplayAspectRatio> ParseDisplayAspectRatio(std::string_view str);
  static TinyString GetDisplayAspectRatioName(DisplayAspectRatio ar);
  static TinyString GetDisplayAspectRatioDisplayName(DisplayAspectRatio ar);
  static std::span<const DisplayAspectRatio> GetPredefinedDisplayAspectRatios();

  static std::optional<DisplayAlignment> ParseDisplayAlignment(std::string_view str);
  static const char* GetDisplayAlignmentName(DisplayAlignment alignment);
  static const char* GetDisplayAlignmentDisplayName(DisplayAlignment alignment);

  static std::optional<DisplayRotation> ParseDisplayRotation(std::string_view str);
  static const char* GetDisplayRotationName(DisplayRotation alignment);
  static const char* GetDisplayRotationDisplayName(DisplayRotation alignment);

  static std::optional<DisplayScalingMode> ParseDisplayScaling(std::string_view str);
  static const char* GetDisplayScalingName(DisplayScalingMode mode);
  static const char* GetDisplayScalingDisplayName(DisplayScalingMode mode);

  static std::optional<ForceVideoTimingMode> ParseForceVideoTimingName(std::string_view str);
  static const char* GetForceVideoTimingName(ForceVideoTimingMode mode);
  static const char* GetForceVideoTimingDisplayName(ForceVideoTimingMode mode);

  static std::optional<SettingOverrideMode> ParseSettingOverrideModeName(std::string_view str);
  static const char* GetSettingOverrideModeName(SettingOverrideMode mode);
  static const char* GetSettingOverrideModeDisplayName(SettingOverrideMode mode);

  static std::optional<DisplayScreenshotMode> ParseDisplayScreenshotMode(std::string_view str);
  static const char* GetDisplayScreenshotModeName(DisplayScreenshotMode mode);
  static const char* GetDisplayScreenshotModeDisplayName(DisplayScreenshotMode mode);

  static std::optional<NotificationLocation> ParseNotificationLocation(std::string_view str);
  static const char* GetNotificationLocationName(NotificationLocation location);
  static const char* GetNotificationLocationDisplayName(NotificationLocation location);

  static std::optional<AchievementChallengeIndicatorMode> ParseAchievementChallengeIndicatorMode(std::string_view str);
  static const char* GetAchievementChallengeIndicatorModeName(AchievementChallengeIndicatorMode mode);
  static const char* GetAchievementChallengeIndicatorModeDisplayName(AchievementChallengeIndicatorMode mode);

  static std::optional<AchievementProgressIndicatorMode> ParseAchievementProgressIndicatorMode(std::string_view str);
  static const char* GetAchievementProgressIndicatorModeName(AchievementProgressIndicatorMode mode);
  static const char* GetAchievementProgressIndicatorModeDisplayName(AchievementProgressIndicatorMode mode);

  static std::optional<DisplayScreenshotFormat> ParseDisplayScreenshotFormat(std::string_view str);
  static const char* GetDisplayScreenshotFormatName(DisplayScreenshotFormat mode);
  static const char* GetDisplayScreenshotFormatDisplayName(DisplayScreenshotFormat mode);
  static const char* GetDisplayScreenshotFormatExtension(DisplayScreenshotFormat mode);
  static std::optional<DisplayScreenshotFormat> GetDisplayScreenshotFormatFromFileName(const std::string_view filename);

  static std::optional<CaptureFileNameFormat> ParseCaptureFileNameFormat(std::string_view str);
  static const char* GetCaptureFileNameFormatName(CaptureFileNameFormat format);
  static const char* GetCaptureFileNameFormatDisplayName(CaptureFileNameFormat format);

  static const char* GetDisplayOSDMessageTypeName(OSDMessageType type);

  static std::optional<MemoryCardType> ParseMemoryCardTypeName(std::string_view str);
  static const char* GetMemoryCardTypeName(MemoryCardType type);
  static const char* GetMemoryCardTypeDisplayName(MemoryCardType type);

  static std::optional<MultitapMode> ParseMultitapModeName(std::string_view str);
  static const char* GetMultitapModeName(MultitapMode mode);
  static const char* GetMultitapModeDisplayName(MultitapMode mode);

  static std::optional<CDROMMechaconVersion> ParseCDROMMechVersionName(std::string_view str);
  static const char* GetCDROMMechVersionName(CDROMMechaconVersion mode);
  static const char* GetCDROMMechVersionDisplayName(CDROMMechaconVersion mode);

  /// CD-ROM read/seek speedup factors, 0 is maximum speed.
  static std::span<const u8> GetCDROMSpeedupValues();
  static const char* GetCDROMReadSpeedupDisplayName(u8 speedup);
  static const char* GetCDROMSeekSpeedupDisplayName(u8 speedup);

  static std::optional<SaveStateCompressionMode> ParseSaveStateCompressionModeName(std::string_view str);
  static const char* GetSaveStateCompressionModeName(SaveStateCompressionMode mode);
  static const char* GetSaveStateCompressionModeDisplayName(SaveStateCompressionMode mode);

  static std::optional<PIODeviceType> ParsePIODeviceTypeName(std::string_view str);
  static const char* GetPIODeviceTypeModeName(PIODeviceType type);
  static const char* GetPIODeviceTypeModeDisplayName(PIODeviceType type);

  static std::optional<AudioStretchMode> ParseAudioStretchMode(std::string_view str);
  static const char* GetAudioStretchModeName(AudioStretchMode mode);
  static const char* GetAudioStretchModeDisplayName(AudioStretchMode mode);
  static const char* GetAudioStretchModeLongDisplayName(AudioStretchMode mode);

  static std::optional<SIOLinkMode> ParseSIOLinkModeName(std::string_view str);
  static const char* GetSIOLinkModeName(SIOLinkMode mode);
  static const char* GetSIOLinkModeDisplayName(SIOLinkMode mode);

  static constexpr ConsoleRegion DEFAULT_CONSOLE_REGION = ConsoleRegion::Auto;
  static constexpr ForceVideoTimingMode DEFAULT_FORCE_VIDEO_TIMING_MODE = ForceVideoTimingMode::Disabled;

  // Prefer recompiler when supported.
#ifdef ENABLE_RECOMPILER
  static constexpr CPUExecutionMode DEFAULT_CPU_EXECUTION_MODE = CPUExecutionMode::Recompiler;
#else
  static constexpr CPUExecutionMode DEFAULT_CPU_EXECUTION_MODE = CPUExecutionMode::CachedInterpreter;
#endif

  // LUT still ends up faster on Apple Silicon for now, because of 16K pages.
#ifdef DYNAMIC_HOST_PAGE_SIZE
  static const CPUFastmemMode DEFAULT_CPU_FASTMEM_MODE;
#elif defined(ENABLE_MMAP_FASTMEM) && (!defined(__APPLE__) || !defined(__aarch64__))
  static constexpr CPUFastmemMode DEFAULT_CPU_FASTMEM_MODE = CPUFastmemMode::MMap;
#else
  static constexpr CPUFastmemMode DEFAULT_CPU_FASTMEM_MODE = CPUFastmemMode::LUT;
#endif
  static constexpr CPURAMSize DEFAULT_CPU_RAM_SIZE = CPURAMSize::Default;
  static constexpr GPUVRAMSize DEFAULT_GPU_VRAM_SIZE = GPUVRAMSize::Default;

  // Above ~6340%, one second of CPU ticks overflows a TickCount, breaking every rate derived from it. Long delays are
  // saturated by System::ScaleAndClampTicksToOverclock(), but that can't fix rates, so the overclock is capped below.
  static constexpr u32 MIN_CPU_OVERCLOCK_PERCENT = 10;
  static constexpr u32 MAX_CPU_OVERCLOCK_PERCENT = 5000;

  static constexpr TickCount DEFAULT_DMA_MAX_SLICE_CYCLES = 200;
  static constexpr TickCount DEFAULT_DMA_HALT_CYCLES = 100;
  static constexpr TickCount DEFAULT_GPU_MAX_RUN_AHEAD_CYCLES =
    512; // Next power of 2 above the longest polygon setup, so setups need no event.

  static constexpr float DEFAULT_REWIND_SAVE_FREQUENCY = 10.0f;
  static constexpr u16 DEFAULT_REWIND_BUFFER_SIZE_MB = 512;
  static constexpr u8 MAX_RUNAHEAD_FRAMES = 30;

  static constexpr u8 DEFAULT_CDROM_READAHEAD_SECTORS = 8;
  static constexpr u8 DEFAULT_CDROM_PHYSICAL_READAHEAD_SECTORS = 32;
  static constexpr u32 DEFAULT_CDROM_HOST_READ_SPEED = 4;
  static constexpr u32 DEFAULT_CDROM_MAX_SEEK_SPEEDUP_CYCLES = 30000;
  static constexpr u32 DEFAULT_CDROM_MAX_READ_SPEEDUP_CYCLES = 30000;
  static constexpr u32 MAX_CDROM_MAX_SEEK_SPEEDUP_CYCLES = 1000000;
  static constexpr u32 MAX_CDROM_MAX_READ_SPEEDUP_CYCLES = 1000000;
  static constexpr CDROMMechaconVersion DEFAULT_CDROM_MECHACON_VERSION = CDROMMechaconVersion::VC1A;

  static constexpr DisplayScreenshotFormat DEFAULT_DISPLAY_SCREENSHOT_FORMAT = DisplayScreenshotFormat::PNG;
  static constexpr u8 DEFAULT_DISPLAY_SCREENSHOT_QUALITY = 85;
  static constexpr CaptureFileNameFormat DEFAULT_DISPLAY_SCREENSHOT_FILENAME_FORMAT =
    CaptureFileNameFormat::TitleAndTimestamp;

  static constexpr ControllerType DEFAULT_CONTROLLER_1_TYPE = ControllerType::AnalogController;
  static constexpr ControllerType DEFAULT_CONTROLLER_2_TYPE = ControllerType::None;
  static constexpr MemoryCardType DEFAULT_MEMORY_CARD_1_TYPE = MemoryCardType::PerGameTitle;
  static constexpr MemoryCardType DEFAULT_MEMORY_CARD_2_TYPE = MemoryCardType::None;
  static constexpr MultitapMode DEFAULT_MULTITAP_MODE = MultitapMode::Disabled;
  static constexpr PIODeviceType DEFAULT_PIO_DEVICE_TYPE = PIODeviceType::None;

  static constexpr AudioStretchMode DEFAULT_AUDIO_STRETCH_MODE = AudioStretchMode::TimeStretch;
  static constexpr u16 DEFAULT_AUDIO_BUFFER_MS = 50;
  static constexpr u16 DEFAULT_AUDIO_OUTPUT_LATENCY_MS = 20;
  static constexpr bool DEFAULT_AUDIO_OUTPUT_LATENCY_MINIMAL = false;
  static constexpr u16 DEFAULT_AUDIO_STRETCH_SEQUENCE_LENGTH = 30;
  static constexpr u16 DEFAULT_AUDIO_STRETCH_SEEKWINDOW = 20;
  static constexpr u16 DEFAULT_AUDIO_STRETCH_OVERLAP = 10;
  static constexpr bool DEFAULT_AUDIO_STRETCH_USE_QUICKSEEK = false;
  static constexpr bool DEFAULT_AUDIO_STRETCH_USE_AA_FILTER = false;
  static constexpr AudioSurroundMode DEFAULT_AUDIO_SURROUND_MODE = AudioSurroundMode::Disabled;
  static constexpr bool DEFAULT_AUDIO_SURROUND_LFE = false;
  static constexpr bool DEFAULT_AUDIO_SURROUND_REAR_AMBIENCE = false;
  static constexpr bool DEFAULT_AUDIO_SURROUND_MULTIBAND = false;

  static constexpr SIOLinkMode DEFAULT_SIO_LINK_MODE = SIOLinkMode::OnDemand;
  static constexpr const char* DEFAULT_SIO_LINK_ADDRESS = "127.0.0.1";
  static constexpr u16 DEFAULT_SIO_LINK_PORT = 2600;

  // Link cable latency in microseconds. Each instance can only run this far ahead of the other.
  static constexpr u16 DEFAULT_SIO_LINK_LATENCY = 120;
  static constexpr u16 MIN_SIO_LINK_LATENCY = 10;
  static constexpr u16 MAX_SIO_LINK_LATENCY = 10000;

  static constexpr u8 DEFAULT_ACHIEVEMENT_NOTIFICATION_TIME = 5;
  static constexpr u8 DEFAULT_LEADERBOARD_NOTIFICATION_TIME = 10;

  static constexpr SaveStateCompressionMode DEFAULT_SAVE_STATE_COMPRESSION_MODE = SaveStateCompressionMode::ZstDefault;

  static const MediaCaptureBackend DEFAULT_MEDIA_CAPTURE_BACKEND;
  static constexpr const char* DEFAULT_MEDIA_CAPTURE_VIDEO_CONTAINER = "mp4";
  static constexpr const char* DEFAULT_MEDIA_CAPTURE_AUDIO_CONTAINER = "mp4";
  static constexpr u32 DEFAULT_MEDIA_CAPTURE_VIDEO_WIDTH = 640;
  static constexpr u32 DEFAULT_MEDIA_CAPTURE_VIDEO_HEIGHT = 480;
  static constexpr u32 DEFAULT_MEDIA_CAPTURE_VIDEO_BITRATE = 6000;
  static constexpr u32 DEFAULT_MEDIA_CAPTURE_AUDIO_BITRATE = 128;
  static constexpr CaptureFileNameFormat DEFAULT_MEDIA_CAPTURE_FILENAME_FORMAT =
    CaptureFileNameFormat::TitleAndTimestamp;

  static constexpr bool DEFAULT_SAVE_STATE_BACKUPS = true;
  static constexpr bool DEFAULT_FAST_BOOT_VALUE = false;
  static constexpr u16 DEFAULT_GDB_SERVER_PORT = 2345;
  static constexpr bool DEFAULT_ACHIEVEMENT_BADGE_PREFETCH = true;

  static const char* const INTERFACE_SECTION_NAME;
  static const char* const UI_SECTION_NAME;
  static const char* const GPU_SECTION_NAME;
  static const char* const DISPLAY_SECTION_NAME;
  static const char* const CONSOLE_SECTION_NAME;
  static const char* const CPU_SECTION_NAME;
  static const char* const CDROM_SECTION_NAME;
  static const char* const AUDIO_SECTION_NAME;
  static const char* const BIOS_SECTION_NAME;
  static const char* const MEMORY_CARDS_SECTION_NAME;
  static const char* const ACHIEVEMENTS_SECTION_NAME;
  static const char* const HACKS_SECTION_NAME;
  static const char* const DEBUG_SECTION_NAME;
  static const char* const SIO_SECTION_NAME;
  static const char* const PCDRV_SECTION_NAME;
  static const char* const PIO_SECTION_NAME;
  static const char* const TEXTURE_REPLACEMENTS_SECTION_NAME;
  static const char* const LOGGING_SECTION_NAME;
  static const char* const CONTROLLER_PORTS_SECTION_NAME;
  static const char* const HOTKEYS_SECTION_NAME;
  static const char* const BORDER_OVERLAY_SECTION_NAME;
  static const char* const DEBUG_WINDOWS_SECTION_NAME;
};

ALIGN_TO_CACHE_LINE extern Settings g_settings;        // CPU thread copy.
ALIGN_TO_CACHE_LINE extern GPUSettings g_gpu_settings; // GPU thread copy.

namespace EmuFolders {

extern std::string AppRoot;
extern std::string DataRoot;
extern std::string Bios;
extern std::string Cache;
extern std::string Cheats;
extern std::string Covers;
extern std::string GameIcons;
extern std::string GameSettings;
extern std::string InputProfiles;
extern std::string MemoryCards;
extern std::string Overlays;
extern std::string Patches;
extern std::string Resources;
extern std::string SaveStates;
extern std::string Screenshots;
extern std::string Shaders;
extern std::string Subchannels;
extern std::string Textures;
extern std::string UserResources;
extern std::string Videos;

extern const char* const CONFIG_SECTION_NAME;

// Assumes that AppRoot and DataRoot have been initialized.
void SetDefaults();
void EnsureFoldersExist();
void LoadConfig(const SettingsInterface& si);
void Save(SettingsInterface& si);

// Returns the default path for the given settings key.
std::string GetDefaultPath(const std::string* ref_folder);

/// Returns the path to a resource file, allowing the user to override it.
std::string GetOverridableResourcePath(std::string_view name);

/// Returns true if the application is running in portable mode.
bool IsRunningInPortableMode();

} // namespace EmuFolders
