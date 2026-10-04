// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "util/gpu_device.h"

#include "common/align.h"

#include "video_thread_commands.h"

#include <memory>

class Error;
class SmallStringBase;

class GPUFramebuffer;
class GPUPipeline;

struct GPUSettings;
class StateWrapper;

namespace System {
struct MemorySaveState;
}

// DESIGN NOTE: Only static methods should be called on the CPU thread.
// You specifically don't have a global pointer available for this reason.

class GPUBackend
{
public:
  using ScreenshotSavedCallback = void (*)(void* callback_data, bool success, const std::string& path,
                                           const Error& error);

  static VideoThreadCommand* NewClearVRAMCommand();
  static VideoThreadCommand* NewClearDisplayCommand();
  static GPUBackendUpdateDisplayCommand* NewUpdateDisplayCommand();
  static GPUBackendSubmitFrameCommand* NewSubmitFrameCommand();
  static VideoThreadCommand* NewClearCacheCommand();
  static VideoThreadCommand* NewBufferSwappedCommand();
  static GPUBackendReadVRAMCommand* NewReadVRAMCommand();
  static GPUBackendFillVRAMCommand* NewFillVRAMCommand();
  static GPUBackendUpdateVRAMCommand* NewUpdateVRAMCommand(u32 num_words);
  static GPUBackendCopyVRAMCommand* NewCopyVRAMCommand();
  static GPUBackendSetDrawingAreaCommand* NewSetDrawingAreaCommand();
  static GPUBackendUpdateCLUTCommand* NewUpdateCLUTCommand();
  static GPUBackendDrawPolygonCommand* NewDrawPolygonCommand(u32 num_vertices);
  static GPUBackendDrawPrecisePolygonCommand* NewDrawPrecisePolygonCommand(u32 num_vertices);
  static GPUBackendDrawRectangleCommand* NewDrawRectangleCommand();
  static GPUBackendDrawLineCommand* NewDrawLineCommand(u32 num_vertices);
  static GPUBackendDrawPreciseLineCommand* NewDrawPreciseLineCommand(u32 num_vertices);
  static void PushCommand(VideoThreadCommand* cmd);
  static void PushCommandAndWakeThread(VideoThreadCommand* cmd);
  static void PushCommandAndSync(VideoThreadCommand* cmd, bool spin);

  static bool IsUsingHardwareBackend();

  static Common::unique_aligned_ptr<GPUBackend> CreateHardwareBackend(bool enable_2mb_vram);
  static Common::unique_aligned_ptr<GPUBackend> CreateSoftwareBackend(bool enable_2mb_vram);
  static Common::unique_aligned_ptr<GPUBackend> CreateNullBackend(bool enable_2mb_vram);

  static bool RenderScreenshotToBuffer(u32 width, u32 height, bool postfx, bool apply_aspect_ratio, Image* out_image,
                                       Error* error);
  static void RenderScreenshotToFile(std::string path, DisplayScreenshotMode mode, u8 quality, bool show_osd_message,
                                     ScreenshotSavedCallback callback, void* callback_data);

  static bool BeginQueueFrame();
  static void WaitForOneQueuedFrame();
  static u32 GetQueuedFrameCount();

  static bool AllocateRunaheadSaveStates(std::span<System::MemorySaveState> states, bool recycle_old_textures,
                                         Error* error);

public:
  explicit GPUBackend(bool enable_2mb_vram);
  virtual ~GPUBackend();

  /// Returns the physical VRAM height, 1024 lines with 2MB VRAM. Fixed for the lifetime of the backend.
  ALWAYS_INLINE u32 GetVRAMHeight() const { return m_vram_height; }
  ALWAYS_INLINE bool Is2MBVRAMEnabled() const { return (m_vram_height == VRAM_2MB_HEIGHT); }
  ALWAYS_INLINE u32 GetVRAMSizeInBytes() const { return VRAM_WIDTH * m_vram_height * sizeof(u16); }

  virtual bool Initialize(bool upload_vram, Error* error);

  virtual bool UpdateSettings(const GPUSettings& old_settings, Error* error);
  virtual void UpdatePostProcessingSettings(bool force_reload);

  /// Returns the current resolution scale.
  virtual u32 GetResolutionScale() const = 0;

  // Graphics API state reset/restore - call when drawing the UI etc.
  // TODO: replace with "invalidate cached state"
  virtual void RestoreDeviceContext() = 0;

  /// Ensures all pending draws are flushed to the host GPU.
  virtual void FlushRender() = 0;

  /// Main command handler for GPU thread.
  void HandleCommand(const VideoThreadCommand* cmd);

  void GetStatsString(SmallStringBase& str) const;
  void GetMemoryStatsString(SmallStringBase& str) const;
  void GetFrameNumberString(SmallStringBase& str) const;

  void ResetStatistics();
  void UpdateStatistics(u32 frame_count);

  /// Screen-aligned vertex type for various draw types.
  struct ScreenVertex
  {
    float x;
    float y;
    float u;
    float v;

    ALWAYS_INLINE void Set(const GSVector2& xy, const GSVector2& uv)
    {
      GSVector4::store<false>(this, GSVector4::xyxy(xy, uv));
    }
  };

  static void SetScreenQuadInputLayout(GPUPipeline::GraphicsConfig& config);
  static GSVector4 GetScreenQuadClipSpaceCoordinates(const GSVector4i bounds, const GSVector2i rt_size);

  static void DrawScreenQuad(const GSVector4i bounds, const GSVector2i rt_size, const GSVector4 uv_bounds,
                             const void* uniform_data = nullptr, u32 uniform_data_size = 0);
  static void DrawScreenQuadWithBarrier(const GSVector4i bounds, const GSVector2i rt_size, const GSVector4 uv_bounds,
                                        const void* uniform_data = nullptr, u32 uniform_data_size = 0);

protected:
  enum : u32
  {
    DEINTERLACE_BUFFER_COUNT = 4,
  };

  struct Counters
  {
    u32 num_reads;
    u32 num_writes;
    u32 num_copies;
    u32 num_vertices;
    u32 num_primitives;
    u32 num_depth_buffer_clears;
  };

  struct Stats : Counters
  {
    size_t host_buffer_streamed;
    u32 host_num_draws;
    u32 host_num_barriers;
    u32 host_num_render_passes;
    u32 host_num_copies;
    u32 host_num_downloads;
    u32 host_num_uploads;

    u32 frame_number;
    u32 internal_frame_number;

    u8 gpu_busy_pct;
  };

  virtual void ReadVRAM(u32 x, u32 y, u32 width, u32 height) = 0;
  virtual void FillVRAM(u32 x, u32 y, u32 width, u32 height, u32 color, bool interlaced_rendering,
                        u8 interlaced_display_field) = 0;
  virtual void UpdateVRAM(u32 x, u32 y, u32 width, u32 height, const void* data, bool set_mask, bool check_mask) = 0;
  virtual void CopyVRAM(u32 src_x, u32 src_y, u32 dst_x, u32 dst_y, u32 width, u32 height, bool set_mask,
                        bool check_mask) = 0;

  virtual void DrawPolygon(const GPUBackendDrawPolygonCommand* cmd) = 0;
  virtual void DrawPrecisePolygon(const GPUBackendDrawPrecisePolygonCommand* cmd) = 0;
  virtual void DrawSprite(const GPUBackendDrawRectangleCommand* cmd) = 0;
  virtual void DrawLine(const GPUBackendDrawLineCommand* cmd) = 0;
  virtual void DrawPreciseLine(const GPUBackendDrawPreciseLineCommand* cmd) = 0;

  virtual void DrawingAreaChanged() = 0;
  virtual void ClearCache() = 0;
  virtual void OnBufferSwapped() = 0;
  virtual void ClearVRAM() = 0;

  virtual void UpdateDisplay(const GPUBackendUpdateDisplayCommand* cmd) = 0;

  virtual void LoadState(const GPUBackendLoadStateCommand* cmd) = 0;

  virtual bool AllocateMemorySaveState(System::MemorySaveState& mss, Error* error) = 0;
  virtual void DoMemoryState(StateWrapper& sw, System::MemorySaveState& mss) = 0;

  void HandleUpdateDisplayCommand(const GPUBackendUpdateDisplayCommand* cmd);
  void HandleSubmitFrameCommand(const GPUBackendFramePresentationParameters* cmd);

  GSVector4i m_clamped_drawing_area = {};
  const u32 m_vram_height; ///< Physical VRAM height, 1024 lines with 2MB VRAM.

  static Counters s_counters;
  static Stats s_stats;

private:
  static void ReleaseQueuedFrame();
};

namespace Host {

/// Called at the end of the frame, before presentation.
void FrameDoneOnVideoThread(GPUBackend* gpu_backend, u32 frame_number);

} // namespace Host
