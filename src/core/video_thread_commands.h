// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "gpu_types.h"
#include "settings.h"

#include "common/align.h"
#include "common/move_only_function.h"

#include <string>
#include <vector>

class Error;

enum class GPUVSyncMode : u8;
class MediaCapture;
class StateWrapper;

class GPUBackend;

namespace System {
struct MemorySaveState;
}

enum class VideoThreadCommandType : u32
{
  Wraparound,
  AsyncCall,
  AsyncBufferCall,
  Reconfigure,
  UpdateSettings,
  UpdateGameInfo,
  Shutdown,
  EnableThread,
  ClearVRAM,
  ClearDisplay,
  UpdateDisplay,
  SubmitFrame,
  BufferSwapped,
  LoadState,
  LoadMemoryState,
  SaveMemoryState,
  ReadVRAM,
  FillVRAM,
  UpdateVRAM,
  CopyVRAM,
  SetDrawingArea,
  UpdateCLUT,
  ClearCache,
  DrawPolygon,
  DrawPrecisePolygon,
  DrawRectangle,
  DrawLine,
  DrawPreciseLine,
};

struct VideoThreadCommand
{
  static constexpr u32 SIZE_BITS = 26;

  u32 size : SIZE_BITS;
  VideoThreadCommandType type : (32 - SIZE_BITS); // Must have the same underlying type as size to be packed on MSVC.

  static constexpr u32 AlignCommandSize(u32 size)
  {
    // Ensure size is a multiple of 16 (minimum data size) so we don't end up with an unaligned command.
    constexpr u32 COMMAND_QUEUE_ALLOCATION_ALIGNMENT = 16;
    return Common::AlignUpPow2(size, COMMAND_QUEUE_ALLOCATION_ALIGNMENT);
  }
};
static_assert(sizeof(VideoThreadCommand) == sizeof(u32));

struct VideoThreadReconfigureCommand : public VideoThreadCommand
{
  enum class Result : u8
  {
    Success,
    Failed,
    FailedWithDeviceLoss,
  };

  Error* error_ptr;
  Result* out_result;
  GPURenderer* out_created_renderer;
  std::optional<GPURenderer> renderer;
  GPUVSyncMode vsync_mode;
  PresentSkipMode present_skip_mode;
  bool fullscreen;
  bool start_fullscreen_ui;
  bool force_recreate_device;
  bool upload_vram;
  std::optional<bool> enable_2mb_vram; ///< Keeps the size of the current backend if not set.
  GPUSettings settings;
};

struct VideoThreadUpdateSettingsCommand : public VideoThreadCommand
{
  VideoThreadUpdateSettingsCommand(const GPUSettings& settings_) : settings(settings_) {}

  GPUSettings settings;
};

struct VideoThreadUpdateGameInfoCommand : public VideoThreadCommand
{
  VideoThreadUpdateGameInfoCommand() = default;
  VideoThreadUpdateGameInfoCommand(const std::string& game_title_, const std::string& game_serial_,
                                   const std::string& game_path_, const GameHash& game_hash_)
    : game_title(game_title_), game_serial(game_serial_), game_path(game_path_), game_hash(game_hash_)
  {
  }

  std::string game_title;
  std::string game_serial;
  std::string game_path;
  GameHash game_hash;
};

struct VideoThreadAsyncCallCommand : public VideoThreadCommand
{
  VideoThreadAsyncCallCommand() = default;
  VideoThreadAsyncCallCommand(MoveOnlyFunction<void()> func_) : func(std::move(func_)) {}

  MoveOnlyFunction<void()> func;
};

struct VideoThreadAsyncBufferCallCommand : public VideoThreadCommand
{
  VideoThreadAsyncBufferCallCommand(void (*func_)(void*)) : func(func_) {}

  void (*func)(void*);
};
static_assert(std::is_trivially_destructible_v<VideoThreadAsyncBufferCallCommand>);

struct VideoThreadEnableThreadCommand : public VideoThreadCommand
{
  bool thread_enabled;
};

struct GPUBackendLoadStateCommand : public VideoThreadCommand
{
  u16 clut_data[GPU_CLUT_SIZE];
  GPUTextureCacheLines sw_texture_cache;
  u32 texture_cache_state_version;
  u32 texture_cache_state_size;
  u16 vram_data[0]; // physical VRAM size, followed by texture_cache_state_size bytes of texture cache state
};

struct GPUBackendDoMemoryStateCommand : public VideoThreadCommand
{
  System::MemorySaveState* memory_save_state;
};

struct GPUBackendFramePresentationParameters
{
  u32 frame_number;
  u32 internal_frame_number;

  u64 present_time;
  u64 present_period;
  MediaCapture* media_capture;

  // Rewind slot to capture a screenshot of this frame for, or INVALID_REWIND_SLOT.
  u32 rewind_screenshot_slot;

  union
  {
    u8 bits;

    BitField<u16, bool, 0, 1> present_frame;
    BitField<u16, bool, 1, 1> update_performance_counters;
  };
};

struct GPUBackendUpdateDisplayCommand : public VideoThreadCommand
{
  u16 display_width;
  u16 display_height;
  u16 display_origin_left;
  u16 display_origin_top;
  u16 display_vram_left;
  u16 display_vram_top;
  u16 display_vram_width;
  u16 display_vram_height;
  float display_pixel_aspect_ratio;

  u16 X; // TODO: Can we get rid of this?

  // Rows of the display area to scan out. Rows before the start were sent by partial updates earlier in the frame.
  u16 scanout_start_row;
  u16 scanout_end_row;

  u8 gpu_busy_pct;

  // FMV position relative to the display area, and its quantization steps. Luma step is zero if there is no FMV.
  u8 fmv_luma_step;
  u8 fmv_chroma_step;
  s16 fmv_left;
  s16 fmv_top;
  s16 fmv_right;
  s16 fmv_bottom;

  bool interlaced_display_enabled : 1;
  bool interlaced_display_field : 1;
  bool interlaced_display_interleaved : 1;
  bool interleaved_480i_mode : 1;
  bool display_24bit : 1;
  bool display_disabled : 1;
  bool submit_frame : 1;
  bool partial_scanout : 1; // Display start address changed mid-frame, more rows will follow.

  GPUBackendFramePresentationParameters frame;
};

// Only used for runahead.
struct GPUBackendSubmitFrameCommand : public VideoThreadCommand
{
  GPUBackendFramePresentationParameters frame;
};

struct GPUBackendReadVRAMCommand : public VideoThreadCommand
{
  u16 x;
  u16 y;
  u16 width;
  u16 height;
};

struct GPUBackendFillVRAMCommand : public VideoThreadCommand
{
  u16 x;
  u16 y;
  u16 width;
  u16 height;
  u32 color;
  bool interlaced_rendering;
  u8 active_line_lsb;
};

struct GPUBackendUpdateVRAMCommand : public VideoThreadCommand
{
  u16 x;
  u16 y;
  u16 width;
  u16 height;
  bool set_mask_while_drawing;
  bool check_mask_before_draw;
  u16 data[0];
};

struct GPUBackendCopyVRAMCommand : public VideoThreadCommand
{
  u16 src_x;
  u16 src_y;
  u16 dst_x;
  u16 dst_y;
  u16 width;
  u16 height;
  bool set_mask_while_drawing;
  bool check_mask_before_draw;
};

struct GPUBackendSetDrawingAreaCommand : public VideoThreadCommand
{
  GPUDrawingArea new_area;
  u16 vram_height; ///< Addressable VRAM height, Y coordinates of draws and VRAM transfers wrap at this line.
};

struct GPUBackendUpdateCLUTCommand : public VideoThreadCommand
{
  GPUTexturePaletteReg reg;
  bool clut_is_8bit;
};

struct GPUBackendClearCacheCommand : public VideoThreadCommand
{
  bool software_only; ///< Only clears the software renderer's texture cache.
};

struct GPUBackendDrawCommand : public VideoThreadCommand
{
  bool interlaced_rendering : 1;

  /// Returns 0 if the currently-displayed field is on an even line in VRAM, otherwise 1.
  bool active_line_lsb : 1;

  bool set_mask_while_drawing : 1;
  bool check_mask_before_draw : 1;

  bool texture_enable : 1;
  bool raw_texture_enable : 1;
  bool transparency_enable : 1;
  bool shading_enable : 1;
  bool quad_polygon : 1;
  bool dither_enable : 1;

  bool valid_w : 1; // only used for precise polygons

  // During transfer/render operations, if ((dst_pixel & mask_and) == 0) { pixel = src_pixel | mask_or }
  ALWAYS_INLINE u16 GetMaskAND() const { return check_mask_before_draw ? 0x8000 : 0x0000; }
  ALWAYS_INLINE u16 GetMaskOR() const { return set_mask_while_drawing ? 0x8000 : 0x0000; }

  u16 num_vertices;
  GPUDrawModeReg draw_mode;
  GPUTexturePaletteReg palette;
  GPUTextureWindow window;
};

struct GPUBackendDrawPolygonCommand : public GPUBackendDrawCommand
{
  struct Vertex
  {
    s32 x, y;
    union
    {
      struct
      {
        u8 r, g, b, a;
      };
      u32 color;
    };
    union
    {
      struct
      {
        u8 u, v;
      };
      u16 texcoord;
    };
  };

  Vertex vertices[0];
};

struct GPUBackendDrawPrecisePolygonCommand : public GPUBackendDrawCommand
{
  struct Vertex
  {
    float x, y, w;
    s32 native_x, native_y;
    u32 color;
    u16 texcoord;
  };

  Vertex vertices[0];
};

struct GPUBackendDrawRectangleCommand : public GPUBackendDrawCommand
{
  u16 width, height;
  u16 texcoord;
  s32 x, y;
  u32 color;
};

struct GPUBackendDrawLineCommand : public GPUBackendDrawCommand
{
  struct Vertex
  {
    s32 x, y;
    union
    {
      struct
      {
        u8 r, g, b, a;
      };
      u32 color;
    };

    ALWAYS_INLINE void Set(s32 x_, s32 y_, u32 color_)
    {
      x = x_;
      y = y_;
      color = color_;
    }
  };

  Vertex vertices[0];
};

struct GPUBackendDrawPreciseLineCommand : public GPUBackendDrawCommand
{
  struct Vertex
  {
    float x, y, w;
    s32 native_x, native_y;
    u32 color;
  };

  Vertex vertices[0];
};
