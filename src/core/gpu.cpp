// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "gpu.h"
#include "bus.h"
#include "cheats.h"
#include "core.h"
#include "cpu_pgxp.h"
#include "dma.h"
#include "gpu_backend.h"
#include "gpu_dump.h"
#include "gpu_helpers.h"
#include "gpu_hw_texture_cache.h"
#include "gpu_sw_rasterizer.h"
#include "host.h"
#include "imgui_overlays.h"
#include "interrupt_controller.h"
#include "mdec.h"
#include "performance_counters.h"
#include "settings.h"
#include "system.h"
#include "system_private.h"
#include "timers.h"
#include "timing_event.h"
#include "video_shadergen.h"
#include "video_thread.h"
#include "video_thread_commands.h"

#include "util/gpu_device.h"
#include "util/image.h"
#include "util/imgui_manager.h"
#include "util/media_capture.h"
#include "util/postprocessing.h"
#include "util/shadergen.h"
#include "util/state_wrapper.h"
#include "util/translation.h"

#include "common/align.h"
#include "common/assert.h"
#include "common/bitfield.h"
#include "common/error.h"
#include "common/fifo_queue.h"
#include "common/file_system.h"
#include "common/gsvector_formatter.h"
#include "common/log.h"
#include "common/path.h"
#include "common/small_string.h"
#include "common/string_util.h"

#include "IconsEmoji.h"
#include "IconsFontAwesome.h"
#include "fmt/format.h"
#include "imgui.h"

#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <numbers>
#include <thread>
#include <vector>

LOG_CHANNEL(GPU);

namespace GPU {

namespace {
enum class BlitterState : u8
{
  Idle,
  ReadingVRAM,
  WritingVRAM,
  DrawingPolyLine
};

enum : u32
{
  MAX_FIFO_SIZE = 256,
  FIFO_SIZE = 16,            ///< Hardware GP0 FIFO size, in words.
  FIFO_MODE_FULL_WORDS = 11, ///< GPUSTAT bit 25 reads full with this many words queued, in GP1(04h)=1 mode.
  DOT_TIMER_INDEX = 0,
  HBLANK_TIMER_INDEX = 1,
  DRAWING_AREA_COORD_MASK = 1023,
};

enum : u16
{
  // Line lengths are in half GPU ticks, NTSC lines are 3412.5 ticks.
  NTSC_HALF_TICKS_PER_LINE = 6825,
  NTSC_TOTAL_LINES = 263,
  PAL_HALF_TICKS_PER_LINE = 6810,
  PAL_TOTAL_LINES = 314,

  // The line counter is 10 bits, a line past the end of the field runs on until it wraps.
  LINE_COUNTER_WRAP = 1024,
};

// Positions within a GPU tick are in units of the CPU to GPU clock divider. Half and quarter ticks are exact.
static constexpr u64 CRTC_SUBTICKS_PER_TICK = 451584;

enum : u16
{
  NTSC_HORIZONTAL_ACTIVE_START = 488,
  NTSC_HORIZONTAL_ACTIVE_END = 3288,
  NTSC_VERTICAL_ACTIVE_START = 16,
  NTSC_VERTICAL_ACTIVE_END = 256,
  NTSC_OVERSCAN_HORIZONTAL_ACTIVE_START = 608,
  NTSC_OVERSCAN_HORIZONTAL_ACTIVE_END = 3168,
  NTSC_OVERSCAN_VERTICAL_ACTIVE_START = 24,
  NTSC_OVERSCAN_VERTICAL_ACTIVE_END = 248,
  PAL_HORIZONTAL_ACTIVE_START = 488,
  PAL_HORIZONTAL_ACTIVE_END = 3300,
  PAL_VERTICAL_ACTIVE_START = 20,
  PAL_VERTICAL_ACTIVE_END = 308,
  PAL_OVERSCAN_HORIZONTAL_ACTIVE_START = 628,
  PAL_OVERSCAN_HORIZONTAL_ACTIVE_END = 3188,
  PAL_OVERSCAN_VERTICAL_ACTIVE_START = 30,
  PAL_OVERSCAN_VERTICAL_ACTIVE_END = 298,
};

static constexpr size_t MAX_BLIT_BUFFER_SIZE = ((VRAM_WIDTH * VRAM_1MB_HEIGHT) / 2); // blit buffer is in words

// Sanity check for unterminated polylines, sized to share the save state reservation with the blit buffer.
static constexpr size_t MAX_POLYLINE_BUFFER_SIZE = VRAM_1MB_SIZE / sizeof(u64);

} // namespace

/// Returns true if no data is being sent from VRAM to the DAC or that no portion of VRAM would be visible on screen.
static bool IsDisplayDisabled();

/// Returns true if interlaced rendering is enabled and force progressive scan is disabled.
static bool IsInterlacedRenderingEnabled();

/// Returns the number of pending GPU subticks.
static u64 GetPendingCRTCSubTicks();
static TickCount GetPendingCommandTicks();
static TickCount GetTicksUntilLine(u32 line);

/// Returns true if a raster scanline or command execution is pending.
static bool IsCommandCompletionPending();

static float ComputeHorizontalFrequency();
static float ComputeVerticalFrequency();
static u64 GetCRTCLineSubTicks();
static u64 GetCRTCFieldSubTicks();
static u64 GetCRTCBeamSubTicks();

// Ticks for hblank/vblank.
static void CRTCTickEvent(void*, TickCount ticks);
static void CommandTickEvent(void*, TickCount ticks);
static void FrameDoneEvent(void*, TickCount ticks);

static u64 GetCRTCSubTicksPerSystemTick();
static TickCount CRTCSubTicksToSystemTicks(u64 subticks);
static std::pair<TickCount, TickCount> SystemTicksToCRTCTicks(TickCount sysclk_ticks, TickCount fractional_ticks);

static bool DumpVRAMToFile(std::string path, u32 width, u32 height, u32 stride, const void* buffer, bool remove_alpha,
                           Error* error = nullptr);

static void SoftReset();
static void ResetCRTCTiming(bool was_in_hblank);
static void ClearDisplay();
static void FillUpdateDisplayCommand(GPUBackendUpdateDisplayCommand* cmd);
static void UpdatePartialDisplay();

// Sets dots per scanline
static void UpdateCRTCConfig();
static void UpdateCRTCConfig(u16 old_vram_width, u16 old_vram_height, u16 old_vertical_total);
static void UpdateCRTCDisplayParameters(u16 old_vram_width, u16 old_vram_height);
static void UpdateCRTCHBlankFlag();
static bool SetCRTCVBlank(bool vblank);

// Update ticks for this execution slice
static void UpdateCommandTickEvent();
static u8 UpdateOrGetGPUBusyPct();

// Updates dynamic bits in GPUSTAT (ready to send VRAM/ready to receive DMA)
static void UpdateDMARequest();
static void UpdateGPUIdle();

/// Updates drawing area that's suitable for clamping.
static void SetClampedDrawingArea();

/// Changes the physical VRAM size by recreating the backend. The caller must reset the GPU or load state afterwards.
static void Set2MBVRAM(bool enabled);

/// Sets/decodes GP0(E1h) (set draw mode).
static void SetDrawMode(u16 bits);

/// Decodes a polygon/rectangle texture palette value, masking the upper VRAM bit if it is not addressable.
static GPUTexturePaletteReg DecodeTexturePalette(u16 bits);

/// Sets/decodes texture window bits.
static void SetTextureWindow(u32 value);

static u32 ReadGPUREAD();
static void FinishVRAMWrite(bool write_partial_row = true);

/// Returns the number of vertices in the buffered poly-line.
static u32 GetPolyLineVertexCount();

static void AddCommandTicks(TickCount ticks);

static u32 FifoPop();
static u32 FifoPeek();
static u32 FifoPeek(u32 i);

static void WriteGP1(u32 value);
static void EndCommand();
static void ExecuteCommands();
static void TryExecuteCommands();
static void HandleFIFOOverflow();
static void HandleGetGPUInfoCommand(u32 value);
static void UpdateCLUTIfNeeded(GPUTextureMode texmode, GPUTexturePaletteReg clut);
static void InvalidateCLUT();
static void ClearTextureCache();

static void ReadVRAM(u16 x, u16 y, u16 width, u16 height);
static void UpdateVRAM(u16 x, u16 y, u16 width, u16 height, const void* data, bool set_mask, bool check_mask);

static void PrepareForDraw();
static void FinishPolyline();
template<GPUPrimitive primitive>
static void FillDrawCommand(GPUBackendDrawCommand* RESTRICT cmd, GPURenderCommand rc);

static bool IsPolygonTooLarge(const GSVector4i& rect);
static void AddDrawTriangleTicks(GSVector2i v1, GSVector2i v2, GSVector2i v3, bool shaded, bool textured,
                                 bool semitransparent);
static TickCount GetQuadTextureCacheTicks(GSVector2i v0, GSVector2i v1, GSVector2i v2, GSVector2i v3, u16 t0, u16 t1,
                                          u16 t2, u16 t3, bool semitransparent);
static void AddDrawRectangleTicks(const GSVector4i rect, bool textured, bool semitransparent);
static void AddDrawLineTicks(const GSVector4i rect, bool shaded, bool semitransparent);

using GP0CommandHandler = void (*)();
struct GP0Command
{
  GP0CommandHandler handler;
  u8 num_words;  ///< Words needed before the handler runs.
  u8 held_words; ///< FIFO slots the command keeps while it holds the DMA request, for GP1(04h)=1 mode.
};
using GP0CommandTable = std::array<GP0Command, 256>;

// Rendering commands, called once num_words are queued
static void HandleUnknownGP0Command();
static void HandleNOPCommand();
static void HandleClearCacheCommand();
static void HandleInterruptRequestCommand();
static void HandleSetDrawModeCommand();
static void HandleSetTextureWindowCommand();
static void HandleSetDrawingAreaTopLeftCommand();
static void HandleSetDrawingAreaBottomRightCommand();
static void HandleSetDrawingOffsetCommand();
static void HandleSetMaskBitCommand();
static void HandleRenderPolygonCommand();
static void HandleRenderRectangleCommand();
static void HandleRenderLineCommand();
static void HandleRenderPolyLineCommand();
static void HandleFillRectangleCommand();
static void HandleCopyRectangleCPUToVRAMCommand();
static void HandleCopyRectangleVRAMToCPUCommand();
static void HandleCopyRectangleVRAMToVRAMCommand();

namespace {

struct CRTCState
{
  struct Regs
  {
    static constexpr u32 DISPLAY_ADDRESS_START_MASK = 0b111'11111111'11111110;
    static constexpr u32 DISPLAY_ADDRESS_START_MASK_2MB = 0b1111'11111111'11111110;
    static constexpr u32 HORIZONTAL_DISPLAY_RANGE_MASK = 0b11111111'11111111'11111111;
    static constexpr u32 VERTICAL_DISPLAY_RANGE_MASK = 0b1111'11111111'11111111;

    union
    {
      u32 display_address_start;
      BitField<u32, u16, 0, 10> X;
      BitField<u32, u16, 10, 10> Y;
    };
    union
    {
      u32 horizontal_display_range;
      BitField<u32, u16, 0, 12> X1;
      BitField<u32, u16, 12, 12> X2;
    };

    union
    {
      u32 vertical_display_range;
      BitField<u32, u16, 0, 10> Y1;
      BitField<u32, u16, 10, 10> Y2;
    };
  } regs;

  u16 dot_clock_divider;

  // Size of the simulated screen in pixels. Depending on crop mode, this may include overscan area.
  u16 display_width;
  u16 display_height;

  // Top-left corner in screen coordinates where the outputted portion of VRAM is first visible.
  u16 display_origin_left;
  u16 display_origin_top;

  // Rectangle in VRAM coordinates describing the area of VRAM that is visible on screen.
  u16 display_vram_left;
  u16 display_vram_top;
  u16 display_vram_width;
  u16 display_vram_height;

  // Visible range of the screen, in GPU ticks/lines. Clamped to lie within the active video region.
  u16 horizontal_visible_start;
  u16 horizontal_visible_end;
  u16 vertical_visible_start;
  u16 vertical_visible_end;

  // Horizontal display/active/total are in CPU ticks and scale with overclocking.
  TickCount horizontal_display_start;
  TickCount horizontal_display_end;
  u16 vertical_display_start;
  u16 vertical_display_end;

  TickCount horizontal_active_start;
  TickCount horizontal_active_end;

  TickCount horizontal_total;
  TickCount horizontal_total_fraction; // in subticks, for NTSC's half tick
  u16 vertical_total;

  u16 current_scanline;
  TickCount fractional_ticks;
  TickCount current_tick_in_scanline;

  bool in_hblank;
  bool in_vblank;

  /// 0 if the currently-displayed field is on odd lines (1,3,5,...) or 1 if even (2,4,6,...)
  u8 interlaced_field;
  u8 interlaced_display_field;

  /// Interlace was turned on after the field's end was decided, so the line counter runs on until it wraps.
  bool frame_end_missed;

  /// 0 if the currently-displayed field is on an even line in VRAM, otherwise 1.
  u8 active_line_lsb;

  /// Display rows already sent to the backend this frame, because the display start address changed mid-frame.
  u16 scanout_start_row;
};

struct Locals
{
  TimingEvent crtc_tick_event{"GPU CRTC Tick", 1, 1, &GPU::CRTCTickEvent, nullptr};
  TimingEvent command_tick_event{"GPU Command Tick", 1, 1, &GPU::CommandTickEvent, nullptr};
  TimingEvent frame_done_event{"Frame Done", 1, 1, &GPU::FrameDoneEvent, nullptr};

  bool force_progressive_scan : 1 = false;
  bool console_is_pal : 1 = false;
  bool double_crtc_clock : 1 = false;
  bool vblank_end_cheats_enabled : 1 = false;
  bool draw_oversized_polygons : 1 = false;

  // Memory save states copy from here up to gpu_dump as a block, so it has to be plain data.
  GPUSTATReg GPUSTAT = {};

  bool enable_2mb_vram = false;
  bool upper_vram_active = false;
  bool drawing_area_changed = false;
  bool texture_enable_mask = false;
  bool force_raw_texture = false;

  bool texture_x_flip = false;
  bool texture_y_flip = false;

  GPUDrawModeReg draw_mode_reg = {};
  u32 texture_window_reg = 0;
  GPUTextureWindow texture_window = {};

  GPUDrawingArea drawing_area = {};
  GPUDrawingOffset drawing_offset = {};

  GSVector4i clamped_drawing_area = {};

  CRTCState crtc_state = {};

  u32 command_total_words = 0;
  TickCount pending_command_ticks = 0;
  TickCount dreq_hold_ticks = 0; ///< Ticks until a polygon releases the DMA request, i.e. setup/first triangle.
  u32 active_ticks_since_last_update = 0;

  /// True if currently executing/syncing.
  bool executing_commands = false;
  BlitterState blitter_state = BlitterState::Idle;

  struct VRAMTransfer
  {
    u16 x;
    u16 y;
    u16 width;
    u16 height;
    u16 col;
    u16 row;
  } vram_transfer = {};

  // One byte free, store the GPU usage here.
  u8 last_gpu_busy_pct = 0;

  // These are the bits from the palette register, but zero extended to 32-bit, so we can have an "invalid" value.
  // Colors 0-15 and 16-255 are tracked separately.
  u32 current_clut_reg_bits = {};
  u32 current_clut_upper_reg_bits = {};

  /// GPUREAD value for non-VRAM-reads.
  u32 GPUREAD_latch = 0;

  std::unique_ptr<GPUDump::Recorder> gpu_dump;

  TickCount max_run_ahead = 128;
  u32 blit_remaining_words;
  GPURenderCommand render_command{};
  std::vector<u32> blit_buffer;
  std::vector<u64> polyline_buffer;

  u32 cpu_to_vram_dump_id = 0;
  u32 vram_to_cpu_dump_id = 0;

  InlineFIFOQueue<u64, MAX_FIFO_SIZE> fifo;

  // FMV frames in VRAM, most recent first. Two entries covers double buffering.
  struct FMVUpload
  {
    GSVector4i rect;
    u8 luma_step;
    u8 chroma_step;
  };
  std::array<FMVUpload, 2> fmv_uploads = {};
};
} // namespace

ALIGN_TO_CACHE_LINE static Locals s_locals;

/// Returns true if the upper 1MB of VRAM is present and enabled through GP1(09h).
ALWAYS_INLINE static bool IsUpperVRAMAddressable()
{
  return (s_locals.upper_vram_active && s_locals.enable_2mb_vram);
}

/// Returns the number of VRAM lines that commands can currently address. Coordinates wrap at this height.
ALWAYS_INLINE static u32 GetAddressableVRAMHeight()
{
  return IsUpperVRAMAddressable() ? VRAM_2MB_HEIGHT : VRAM_1MB_HEIGHT;
}

/// Returns the mask for wrapping Y coordinates at the addressable height.
ALWAYS_INLINE static u32 GetAddressableVRAMHeightMask()
{
  return IsUpperVRAMAddressable() ? VRAM_2MB_HEIGHT_MASK : VRAM_1MB_HEIGHT_MASK;
}

} // namespace GPU

static constexpr GPU::GP0CommandTable s_GP0_command_table = []() constexpr {
  GPU::GP0CommandTable table = {};
  for (u32 i = 0; i < static_cast<u32>(table.size()); i++)
    table[i] = {&GPU::HandleUnknownGP0Command, 1, 0};
  table[0x00] = {&GPU::HandleNOPCommand, 1, 0};
  table[0x01] = {&GPU::HandleClearCacheCommand, 1, 0};
  table[0x02] = {&GPU::HandleFillRectangleCommand, 3, 0};
  table[0x03] = {&GPU::HandleNOPCommand, 1, 0};
  for (u32 i = 0x04; i <= 0x1E; i++)
    table[i] = {&GPU::HandleNOPCommand, 1, 0};
  table[0x1F] = {&GPU::HandleInterruptRequestCommand, 1, 0};
  for (u32 i = 0x20; i <= 0x7F; i++)
  {
    // same bits as GPURenderCommand, which can't be used in a constant expression
    const u32 textured = BoolToUInt32((i & 0x04) != 0);
    const bool quad_or_polyline = ((i & 0x08) != 0);
    const u32 shaded = BoolToUInt32((i & 0x10) != 0);
    switch (static_cast<GPUPrimitive>((i >> 5) & 0x03))
    {
      case GPUPrimitive::Polygon:
      {
        // shaded vertices use the colour from the first word for the first vertex
        const u8 num_words = static_cast<u8>((1 + textured + shaded) * (quad_or_polyline ? 4 : 3) + (shaded ^ 1));

        // Measured on hardware: during a quad's first triangle, 11 minus these words fit behind it. Why only the flat
        // quad keeps its whole packet is unknown. Triangles keep their packet through setup.
        constexpr std::array<u8, 4> quad_held_words = {5, 8, 7, 10}; // flat, textured, gouraud, textured gouraud
        table[i] = {&GPU::HandleRenderPolygonCommand, num_words,
                    quad_or_polyline ? quad_held_words[textured | (shaded << 1)] : num_words};
      }
      break;

      case GPUPrimitive::Line:
      {
        // poly-lines need at least the first two vertices, the terminator is tested after that
        table[i] = {quad_or_polyline ? &GPU::HandleRenderPolyLineCommand : &GPU::HandleRenderLineCommand,
                    static_cast<u8>(3 + shaded), 0};
      }
      break;

      case GPUPrimitive::Rectangle:
      {
        table[i] = {&GPU::HandleRenderRectangleCommand,
                    static_cast<u8>(2 + textured +
                                    BoolToUInt32(static_cast<GPUDrawRectangleSize>((i >> 3) & 0x03) ==
                                                 GPUDrawRectangleSize::Variable)),
                    0};
      }
      break;

      default:
        break;
    }
  }
  table[0xE0] = {&GPU::HandleNOPCommand, 1, 0};
  table[0xE1] = {&GPU::HandleSetDrawModeCommand, 1, 0};
  table[0xE2] = {&GPU::HandleSetTextureWindowCommand, 1, 0};
  table[0xE3] = {&GPU::HandleSetDrawingAreaTopLeftCommand, 1, 0};
  table[0xE4] = {&GPU::HandleSetDrawingAreaBottomRightCommand, 1, 0};
  table[0xE5] = {&GPU::HandleSetDrawingOffsetCommand, 1, 0};
  table[0xE6] = {&GPU::HandleSetMaskBitCommand, 1, 0};
  for (u32 i = 0xE7; i <= 0xEF; i++)
    table[i] = {&GPU::HandleNOPCommand, 1, 0};
  for (u32 i = 0x80; i <= 0x9F; i++)
    table[i] = {&GPU::HandleCopyRectangleVRAMToVRAMCommand, 4, 0};
  for (u32 i = 0xA0; i <= 0xBF; i++)
    table[i] = {&GPU::HandleCopyRectangleCPUToVRAMCommand, 3, 0};
  for (u32 i = 0xC0; i <= 0xDF; i++)
    table[i] = {&GPU::HandleCopyRectangleVRAMToCPUCommand, 3, 0};

  table[0xFF] = {&GPU::HandleNOPCommand, 1, 0};

  return table;
}();
static_assert(s_GP0_command_table[0x02].num_words == 3 && s_GP0_command_table[0x2C].num_words == 9 &&
              s_GP0_command_table[0x3E].num_words == 12 && s_GP0_command_table[0x48].num_words == 3 &&
              s_GP0_command_table[0x65].num_words == 4 && s_GP0_command_table[0x80].num_words == 4 &&
              s_GP0_command_table[0x2C].held_words == 8 && s_GP0_command_table[0x38].held_words == 7);

// aligning VRAM to 4K is fine, since the ARM64 instructions compute 4K page aligned addresses
// or it would be, except we want to import the memory for readbacks on metal..
#ifdef DYNAMIC_HOST_PAGE_SIZE
#define VRAM_STORAGE_ALIGNMENT MIN_HOST_PAGE_SIZE
#else
#define VRAM_STORAGE_ALIGNMENT HOST_PAGE_SIZE
#endif
alignas(VRAM_STORAGE_ALIGNMENT) u16 g_vram[VRAM_WIDTH * VRAM_2MB_HEIGHT];

void GPU::Initialize()
{
  s_locals.force_progressive_scan = (g_settings.display_deinterlacing_mode == DisplayDeinterlacingMode::Progressive);
  s_locals.max_run_ahead = g_settings.gpu_max_run_ahead_cycles;
  s_locals.console_is_pal = System::IsPALRegion();
  // The backend was created with this VRAM size, so set it before Reset() to avoid recreating the backend.
  s_locals.enable_2mb_vram = (g_settings.gpu_vram_size != GPUVRAMSize::Default);
  s_locals.texture_enable_mask = !g_settings.gpu_disable_textures;
  s_locals.force_raw_texture = g_settings.gpu_disable_vertex_lighting;
  s_locals.draw_oversized_polygons = g_settings.gpu_draw_oversized_polygons;

  // VRAM is cleared by the backend when it is created.
  Reset(false);
}

void GPU::Shutdown()
{
  s_locals.command_tick_event.Deactivate();
  s_locals.crtc_tick_event.Deactivate();
  s_locals.frame_done_event.Deactivate();
  s_locals.vblank_end_cheats_enabled = false;

  StopRecordingGPUDump();
}

void GPU::UpdateSettings(const Settings& old_settings)
{
  s_locals.force_progressive_scan = (g_settings.display_deinterlacing_mode == DisplayDeinterlacingMode::Progressive);
  s_locals.max_run_ahead = g_settings.gpu_max_run_ahead_cycles;
  s_locals.texture_enable_mask = !g_settings.gpu_disable_textures;
  s_locals.force_raw_texture = g_settings.gpu_disable_vertex_lighting;
  s_locals.draw_oversized_polygons = g_settings.gpu_draw_oversized_polygons;

  if (const bool console_is_pal = System::IsPALRegion();
      s_locals.console_is_pal != console_is_pal ||
      g_settings.gpu_force_video_timing != old_settings.gpu_force_video_timing)
  {
    // Convert pending ticks at the old clock rate before changing the video timing.
    SynchronizeCRTC();
    s_locals.console_is_pal = console_is_pal;
    UpdateCRTCConfig();
  }
  else if (g_settings.display_deinterlacing_mode != old_settings.display_deinterlacing_mode ||
           g_settings.display_crop_mode != old_settings.display_crop_mode ||
           g_settings.display_active_start_offset != old_settings.display_active_start_offset ||
           g_settings.display_active_end_offset != old_settings.display_active_end_offset ||
           g_settings.display_line_start_offset != old_settings.display_line_start_offset ||
           g_settings.display_line_end_offset != old_settings.display_line_end_offset)
  {
    // Crop mode calls this, so recalculate the display area
    UpdateCRTCDisplayParameters();
  }
}

void GPU::CPUClockChanged()
{
  // The CRTC was brought up to date at the old clock speed. Lines are now a different number of ticks long, so keep the
  // beam at the same point in its line. Double, because the product of two scaled line lengths can overflow 64 bits.
  CRTCState& cs = s_locals.crtc_state;
  const u64 old_line_subticks = GetCRTCLineSubTicks();
  const u64 old_position = u64(cs.current_tick_in_scanline) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks);
  UpdateCRTCConfig();
  if (old_line_subticks == 0) // not configured yet
    return;

  const u64 line_subticks = GetCRTCLineSubTicks();
  const u64 position =
    std::min(static_cast<u64>(static_cast<double>(old_position) * static_cast<double>(line_subticks) /
                              static_cast<double>(old_line_subticks)),
             line_subticks - 1);
  cs.current_tick_in_scanline = static_cast<TickCount>(position / CRTC_SUBTICKS_PER_TICK);
  cs.fractional_ticks = static_cast<TickCount>(position % CRTC_SUBTICKS_PER_TICK);
  UpdateCRTCHBlankFlag();
  RescheduleCRTC();
}

std::pair<u32, u32> GPU::GetFullDisplayResolution()
{
  u32 width, height;
  if (IsDisplayDisabled())
  {
    width = 0;
    height = 0;
  }
  else
  {
    s32 xmin, xmax, ymin, ymax;
    if (!s_locals.GPUSTAT.pal_mode)
    {
      xmin = NTSC_HORIZONTAL_ACTIVE_START;
      xmax = NTSC_HORIZONTAL_ACTIVE_END;
      ymin = NTSC_VERTICAL_ACTIVE_START;
      ymax = NTSC_VERTICAL_ACTIVE_END;
    }
    else
    {
      xmin = PAL_HORIZONTAL_ACTIVE_START;
      xmax = PAL_HORIZONTAL_ACTIVE_END;
      ymin = PAL_VERTICAL_ACTIVE_START;
      ymax = PAL_VERTICAL_ACTIVE_END;
    }

    width = static_cast<u32>(std::max<s32>(std::clamp<s32>(s_locals.crtc_state.regs.X2, xmin, xmax) -
                                             std::clamp<s32>(s_locals.crtc_state.regs.X1, xmin, xmax),
                                           0) /
                             s_locals.crtc_state.dot_clock_divider);
    height = static_cast<u32>(std::max<s32>(std::clamp<s32>(s_locals.crtc_state.regs.Y2, ymin, ymax) -
                                              std::clamp<s32>(s_locals.crtc_state.regs.Y1, ymin, ymax),
                                            0))
             << BoolToUInt8(s_locals.GPUSTAT.vertical_interlace);
  }

  return std::make_pair(width, height);
}

void GPU::Reset(bool clear_vram)
{
  s_locals.fmv_uploads = {};

  // Changes to the VRAM size setting take effect on reset.
  Set2MBVRAM(g_settings.gpu_vram_size != GPUVRAMSize::Default);

  s_locals.GPUSTAT.bits = 0x14802000;
  s_locals.upper_vram_active = (g_settings.gpu_vram_size == GPUVRAMSize::Expanded2MBForced);
  s_locals.GPUREAD_latch = 0;
  s_locals.crtc_state.fractional_ticks = 0;
  s_locals.crtc_state.current_tick_in_scanline = 0;
  s_locals.crtc_state.current_scanline = 0;
  s_locals.crtc_state.in_hblank = false;
  s_locals.crtc_state.in_vblank = true; // line 0 is before Y1
  Timers::SetGate(HBLANK_TIMER_INDEX, true);
  s_locals.crtc_state.interlaced_field = 0;
  s_locals.crtc_state.interlaced_display_field = 0;
  s_locals.crtc_state.frame_end_missed = false;
  s_locals.crtc_state.scanout_start_row = 0;

  // Cancel VRAM writes.
  s_locals.blitter_state = BlitterState::Idle;
  s_locals.active_ticks_since_last_update = 0;

  // Force event to reschedule itself.
  s_locals.crtc_tick_event.Deactivate();
  s_locals.command_tick_event.Deactivate();

  SoftReset();

  // VRAM transfers before the next draw need the addressable height, which is updated with the drawing area.
  PrepareForDraw();

  // GP1(00h) selects NTSC, but at power-on the BIOS will set the console's region, which fast boot skips.
  s_locals.GPUSTAT.pal_mode = System::IsPALRegion();
  UpdateCRTCConfig();

  // Can skip the VRAM clear if it's not a hardware reset.
  if (clear_vram)
    GPUBackend::PushCommand(GPUBackend::NewClearVRAMCommand());
}

void GPU::SoftReset()
{
  if (s_locals.blitter_state == BlitterState::WritingVRAM)
    FinishVRAMWrite(false);

  s_locals.GPUSTAT.interrupt_request = false;
  InterruptController::SetLineState(InterruptController::IRQ::GPU, false);

  s_locals.GPUSTAT.texture_page_x_base = 0;
  s_locals.GPUSTAT.texture_page_y_base = 0;
  s_locals.GPUSTAT.semi_transparency_mode = GPUTransparencyMode::HalfBackgroundPlusHalfForeground;
  s_locals.GPUSTAT.texture_color_mode = GPUTextureMode::Palette4Bit;
  s_locals.GPUSTAT.dither_enable = false;
  s_locals.GPUSTAT.draw_to_displayed_field = false;
  s_locals.GPUSTAT.set_mask_while_drawing = false;
  s_locals.GPUSTAT.check_mask_before_draw = false;
  s_locals.GPUSTAT.reverse_flag = false;
  s_locals.GPUSTAT.texture_page_y_base_2 = false;
  s_locals.GPUSTAT.horizontal_resolution_2 = 0;
  s_locals.GPUSTAT.horizontal_resolution_1 = 0;
  s_locals.GPUSTAT.vertical_resolution = false;
  s_locals.GPUSTAT.pal_mode = false;
  s_locals.GPUSTAT.display_area_color_depth_24 = false;
  s_locals.GPUSTAT.vertical_interlace = false;
  s_locals.GPUSTAT.interlaced_field = 1u;
  s_locals.GPUSTAT.display_disable = true;
  s_locals.GPUSTAT.dma_direction = GPUDMADirection::Off;
  s_locals.drawing_area = {};
  s_locals.drawing_area_changed = true;
  s_locals.drawing_offset = {};
  std::memset(&s_locals.crtc_state.regs, 0, sizeof(s_locals.crtc_state.regs));
  s_locals.crtc_state.regs.horizontal_display_range = 0xC00200;
  s_locals.crtc_state.regs.vertical_display_range = 0x40010;
  s_locals.blitter_state = BlitterState::Idle;
  s_locals.pending_command_ticks = 0;
  s_locals.dreq_hold_ticks = 0;
  s_locals.command_total_words = 0;
  s_locals.vram_transfer = {};
  s_locals.fifo.Clear();
  s_locals.blit_buffer.clear();
  s_locals.polyline_buffer.clear();
  s_locals.blit_remaining_words = 0;
  s_locals.texture_window_reg = 0xFFFFFFFFu;
  SetDrawMode(0);
  SetTextureWindow(0);
  InvalidateCLUT();
  ClearTextureCache();
  UpdateDMARequest();
  UpdateCRTCConfig();
  UpdateCommandTickEvent();
  UpdateGPUIdle();
}

void GPU::ResetCRTCTiming(bool was_in_hblank)
{
  // Hardware restarts the video timing at the start of the line before line 0, i.e. the last line of an odd field,
  // so the next field is even. Blanking is level-triggered: a reset during active display raises the vblank IRQ
  // immediately, a reset during vblank does not. Same for the hblank timer tick. The last line of the counter is the
  // line before line 0 in every mode, so a mode change before it ends doesn't move it.
  CRTCState& cs = s_locals.crtc_state;
  cs.current_scanline = LINE_COUNTER_WRAP - 1;
  cs.current_tick_in_scanline = 0;
  cs.fractional_ticks = 0;
  cs.interlaced_field = 1;
  cs.interlaced_display_field = 0;
  cs.frame_end_missed = false;
  s_locals.GPUSTAT.display_line_lsb = false;

  UpdateCRTCHBlankFlag();
  Timers::SetGate(DOT_TIMER_INDEX, cs.in_hblank);
  if (!was_in_hblank && Timers::IsUsingExternalClock(HBLANK_TIMER_INDEX))
    Timers::AddTicks(HBLANK_TIMER_INDEX, 1);

  // Called from a register write, so frame done has to be deferred.
  if (SetCRTCVBlank(true))
    s_locals.frame_done_event.Schedule(0);

  RescheduleCRTC();
}

bool GPU::DoState(StateWrapper& sw)
{
  if (sw.IsReading())
  {
    s_locals.fmv_uploads = {};
  }
  else // if (sw.IsWriting())
  {
    // Need to ensure our copy of VRAM is good.
    ReadVRAM(0, 0, VRAM_WIDTH, Truncate16(GetVRAMHeight()));
  }

  // The display size is replaced when loading, so we need the previous size to detect resolution changes.
  const u16 old_vram_width = s_locals.crtc_state.display_vram_width;
  const u16 old_vram_height = s_locals.crtc_state.display_vram_height;

  sw.Do(&s_locals.GPUSTAT.bits);

  sw.Do(&s_locals.draw_mode_reg.bits);
  if (sw.GetVersion() < 102) [[unlikely]]
  {
    // texture_palette_reg
    DebugAssert(sw.IsReading());
    sw.SkipBytes(sizeof(u16));
  }
  sw.Do(&s_locals.texture_window_reg);

  if (sw.GetVersion() < 62) [[unlikely]]
  {
    // texture_page_x, texture_page_y, texture_palette_x, texture_palette_y
    DebugAssert(sw.IsReading());
    sw.SkipBytes(sizeof(u32) * 4);
  }

  sw.Do(&s_locals.texture_window.and_x);
  sw.Do(&s_locals.texture_window.and_y);
  sw.Do(&s_locals.texture_window.or_x);
  sw.Do(&s_locals.texture_window.or_y);
  sw.Do(&s_locals.texture_x_flip);
  sw.Do(&s_locals.texture_y_flip);

  sw.Do(&s_locals.drawing_area.left);
  sw.Do(&s_locals.drawing_area.top);
  sw.Do(&s_locals.drawing_area.right);
  sw.Do(&s_locals.drawing_area.bottom);
  sw.Do(&s_locals.drawing_offset.x);
  sw.Do(&s_locals.drawing_offset.y);
  if (sw.GetVersion() < 109) [[unlikely]]
    sw.SkipBytes(sizeof(s_locals.drawing_offset.x)); // drawing_offset.x was written twice before version 109

  if (sw.GetVersion() < 87) [[unlikely]]
    sw.SkipBytes(1); // console_is_pal

  sw.Do(&s_locals.upper_vram_active);
  s_locals.upper_vram_active |= (sw.IsReading() && g_settings.gpu_vram_size == GPUVRAMSize::Expanded2MBForced);

  sw.Do(&s_locals.crtc_state.regs.display_address_start);
  sw.Do(&s_locals.crtc_state.regs.horizontal_display_range);
  sw.Do(&s_locals.crtc_state.regs.vertical_display_range);
  if (sw.GetVersion() < 107) [[unlikely]]
  {
    // dot clock divider, display/visible/total ranges, rebuilt by UpdateCRTCConfig() since version 107
    DebugAssert(sw.IsReading());
    sw.SkipBytes(sizeof(u16) * 19);
  }
  sw.Do(&s_locals.crtc_state.fractional_ticks);
  sw.Do(&s_locals.crtc_state.current_tick_in_scanline);
  s_locals.crtc_state.current_scanline = Truncate16(sw.DoValue(static_cast<u32>(s_locals.crtc_state.current_scanline)));
  if (sw.GetVersion() >= 46 && sw.GetVersion() < 99) [[unlikely]]
    sw.SkipBytes(sizeof(TickCount)); // fractional_dot_ticks, dots are counted from the line position since version 99
  sw.Do(&s_locals.crtc_state.in_hblank);
  sw.Do(&s_locals.crtc_state.in_vblank);
  sw.Do(&s_locals.crtc_state.interlaced_field);
  sw.Do(&s_locals.crtc_state.interlaced_display_field);
  sw.Do(&s_locals.crtc_state.active_line_lsb);
  sw.DoEx(&s_locals.crtc_state.frame_end_missed, 100, false);

  sw.Do(&s_locals.blitter_state, BlitterState::DrawingPolyLine);
  sw.Do(&s_locals.pending_command_ticks);
  sw.DoEx(&s_locals.dreq_hold_ticks, 96, 0);
  if (sw.IsReading() && sw.GetVersion() < 97) [[unlikely]]
  {
    // Command ticks used to be counted at twice the system clock.
    s_locals.pending_command_ticks = (s_locals.pending_command_ticks + 1) / 2;
    s_locals.dreq_hold_ticks = (s_locals.dreq_hold_ticks + 1) / 2;
  }
  sw.Do(&s_locals.command_total_words);
  sw.Do(&s_locals.GPUREAD_latch);

  u16 load_clut_data[GPU_CLUT_SIZE];
  if (sw.GetVersion() < 64) [[unlikely]]
  {
    // Clear CLUT cache and let it populate later.
    InvalidateCLUT();
    std::memset(load_clut_data, 0, sizeof(load_clut_data));
  }
  else
  {
    sw.Do(&s_locals.current_clut_reg_bits);
    if (sw.GetVersion() < 112) [[unlikely]]
    {
      // Colors 16-255 were only tracked when they came from the same CLUT as colors 0-15.
      bool current_clut_is_8bit = false;
      sw.Do(&current_clut_is_8bit);
      s_locals.current_clut_upper_reg_bits =
        current_clut_is_8bit ? s_locals.current_clut_reg_bits : std::numeric_limits<u32>::max();
    }
    else
    {
      sw.Do(&s_locals.current_clut_upper_reg_bits);
    }

    // I hate this extra copy... because I'm a moron and put it in the middle of the state data.
    sw.DoArray(sw.IsReading() ? load_clut_data : GPU_SW_Rasterizer::g_state.clut,
               std::size(GPU_SW_Rasterizer::g_state.clut));
  }

  sw.Do(&s_locals.vram_transfer.x);
  sw.Do(&s_locals.vram_transfer.y);
  sw.Do(&s_locals.vram_transfer.width);
  sw.Do(&s_locals.vram_transfer.height);
  sw.Do(&s_locals.vram_transfer.col);
  sw.Do(&s_locals.vram_transfer.row);

  sw.Do(&s_locals.fifo);
  sw.Do(&s_locals.blit_buffer, MAX_BLIT_BUFFER_SIZE);
  sw.Do(&s_locals.blit_remaining_words);
  sw.Do(&s_locals.render_command.bits);
  if (sw.GetVersion() >= 85)
    sw.Do(&s_locals.polyline_buffer, MAX_POLYLINE_BUFFER_SIZE);
  else
    s_locals.polyline_buffer.clear();

  if (sw.GetVersion() < 83) [[unlikely]]
  {
    // Removed in v83
    DebugAssert(sw.IsReading());
    sw.SkipBytes(sizeof(u32) * 2);
  }

  if (!sw.DoMarker("GPU-VRAM"))
    return false;

  // Like the RAM size, the VRAM size of the state takes priority over the setting.
  u16 vram_height = Truncate16(GetVRAMHeight());
  sw.DoEx(&vram_height, 101, static_cast<u16>(VRAM_1MB_HEIGHT));
  if (vram_height != VRAM_1MB_HEIGHT && vram_height != VRAM_2MB_HEIGHT) [[unlikely]]
  {
    ERROR_LOG("Invalid VRAM height in save state: {}", vram_height);
    return false;
  }

  const u32 vram_size = VRAM_WIDTH * vram_height * sizeof(u16);
  if (sw.IsReading())
  {
    if (vram_height != GetVRAMHeight())
    {
      WARNING_LOG("Save state has {} MB VRAM, switching from {} MB.", vram_height / VRAM_1MB_HEIGHT,
                  GetVRAMHeight() / VRAM_1MB_HEIGHT);
      Set2MBVRAM(vram_height == VRAM_2MB_HEIGHT);
    }

    // Finishing a CPU->VRAM transfer copies width * height pixels out of the blit buffer.
    if (s_locals.blitter_state == BlitterState::WritingVRAM)
    {
      const auto& vt = s_locals.vram_transfer;
      if (vt.x >= VRAM_WIDTH || vt.y >= GetAddressableVRAMHeight() || vt.width == 0 || vt.width > VRAM_WIDTH ||
          vt.height == 0 || vt.height > (VRAM_TRANSFER_HEIGHT_MASK + 1) ||
          (s_locals.blit_buffer.size() + s_locals.blit_remaining_words) !=
            ((ZeroExtend32(vt.width) * ZeroExtend32(vt.height) + 1) / 2)) [[unlikely]]
      {
        ERROR_LOG("Invalid VRAM write in save state: {},{} {}x{} with {}+{} words", vt.x, vt.y, vt.width, vt.height,
                  s_locals.blit_buffer.size(), s_locals.blit_remaining_words);
        return false;
      }
    }

    // Need to calculate the TC data size. But skip over VRAM first, we'll grab it later.
    const size_t vram_start_pos = sw.GetPosition();
    sw.SkipBytes(vram_size);
    if (sw.GetVersion() >= 113)
      sw.SkipBytes(sizeof(GPUTextureCacheLines));
    const size_t tc_data_start_pos = sw.GetPosition();
    u32 tc_data_size;
    if (!GPUTextureCache::GetStateSize(sw, &tc_data_size)) [[unlikely]]
      return false;

    // Now we can actually allocate FIFO storage, and push it to the GPU thread.
    GPUBackendLoadStateCommand* cmd = static_cast<GPUBackendLoadStateCommand*>(VideoThread::AllocateCommand(
      VideoThreadCommandType::LoadState, sizeof(GPUBackendLoadStateCommand) + vram_size + tc_data_size));
    std::memcpy(cmd->clut_data, load_clut_data, sizeof(cmd->clut_data));

    // Older states start with an empty texture cache.
    if (sw.GetVersion() >= 113)
      std::memcpy(&cmd->sw_texture_cache, sw.GetData() + vram_start_pos + vram_size, sizeof(cmd->sw_texture_cache));
    else
      cmd->sw_texture_cache = {};

    cmd->texture_cache_state_version = sw.GetVersion();
    cmd->texture_cache_state_size = tc_data_size;
    std::memcpy(cmd->vram_data, sw.GetData() + vram_start_pos, vram_size);
    std::memcpy(reinterpret_cast<u8*>(cmd->vram_data) + vram_size, sw.GetData() + tc_data_start_pos, tc_data_size);
    VideoThread::PushCommand(cmd);

    s_locals.drawing_area_changed = true;
    SetClampedDrawingArea();
    PrepareForDraw();
    UpdateDMARequest();
    // The restored line counter is already within the field, so pass 0 to skip the NTSC/PAL switch wrap.
    UpdateCRTCConfig(old_vram_width, old_vram_height, 0);
    UpdateCommandTickEvent();

    // States are saved after the frame is done, so a deferred one is from before the load.
    s_locals.frame_done_event.Deactivate();
  }
  else // if not memory state
  {
    // write vram
    sw.DoBytes(g_vram, vram_size);
    sw.DoBytes(&GPU_SW_Rasterizer::g_state.texture_cache, sizeof(GPU_SW_Rasterizer::g_state.texture_cache));

    // write TC data, we have to be super careful here, since we're reading GPU thread state...
    GPUTextureCache::DoState(sw, false);
  }

  return !sw.HasError();
}

void GPU::DoMemoryState(StateWrapper& sw, System::MemorySaveState& mss)
{
  sw.DoBytes(&s_locals.GPUSTAT, OFFSETOF(Locals, gpu_dump) - OFFSETOF(Locals, GPUSTAT));
  sw.Do(&s_locals.fifo);
  sw.Do(&s_locals.blit_buffer, MAX_BLIT_BUFFER_SIZE);
  sw.Do(&s_locals.blit_remaining_words);
  sw.Do(&s_locals.render_command.bits);
  sw.Do(&s_locals.polyline_buffer, MAX_POLYLINE_BUFFER_SIZE);

  if (sw.IsReading())
  {
    s_locals.drawing_area_changed = true;
    SetClampedDrawingArea();
    PrepareForDraw();
    UpdateDMARequest();
    UpdateCRTCConfig();
    UpdateCommandTickEvent();
    s_locals.frame_done_event.Deactivate();
  }

  // Push to thread.
  GPUBackendDoMemoryStateCommand* cmd = static_cast<GPUBackendDoMemoryStateCommand*>(VideoThread::AllocateCommand(
    sw.IsReading() ? VideoThreadCommandType::LoadMemoryState : VideoThreadCommandType::SaveMemoryState,
    sizeof(GPUBackendDoMemoryStateCommand)));
  cmd->memory_save_state = &mss;
  VideoThread::PushCommandAndWakeThread(cmd);
}

void GPU::UpdateDMARequest()
{
  switch (s_locals.blitter_state)
  {
    case BlitterState::Idle:
    {
      s_locals.GPUSTAT.ready_to_send_vram = false;

      // In GP0 DMA mode, the next block is requested while at most one word is queued. Polygons and lines drop the
      // request from their command word until all parameters are in, so a DMA block ending inside one hangs.
      const u32 queued = s_locals.fifo.GetSize();
      const u32 waiting_type =
        (queued > 0 && queued < s_GP0_command_table[FifoPeek(0) >> 24].num_words) ? (FifoPeek(0) >> 29) : 0;
      s_locals.GPUSTAT.ready_to_receive_dma =
        (waiting_type != 1 && waiting_type != 2) &&
        (queued <= BoolToUInt32(s_locals.GPUSTAT.dma_direction == GPUDMADirection::CPUtoGP0) ||
         queued < s_locals.command_total_words);
    }
    break;

    case BlitterState::WritingVRAM:
      s_locals.GPUSTAT.ready_to_send_vram = false;
      s_locals.GPUSTAT.ready_to_receive_dma = (s_locals.fifo.GetSize() < FIFO_SIZE);
      break;

    case BlitterState::ReadingVRAM:
      // Queued words wait for the read to finish, and the next block is only requested while none are queued.
      s_locals.GPUSTAT.ready_to_send_vram = true;
      s_locals.GPUSTAT.ready_to_receive_dma = s_locals.fifo.IsEmpty();
      break;

    case BlitterState::DrawingPolyLine:
      // Held until the terminator, so a DMA block ending inside a poly-line hangs.
      s_locals.GPUSTAT.ready_to_send_vram = false;
      s_locals.GPUSTAT.ready_to_receive_dma = false;
      break;

    default:
      UnreachableCode();
      break;
  }

  // Polygons hold bit 28 through setup, and quads through their first triangle. Holds within the run-ahead window are
  // never recorded, since commands execute that far ahead anyway.
  const bool dreq_held = (s_locals.dreq_hold_ticks > 0);
  s_locals.GPUSTAT.ready_to_receive_dma &= !dreq_held;

  bool dma_request;
  switch (s_locals.GPUSTAT.dma_direction)
  {
    case GPUDMADirection::Off:
      dma_request = false;
      break;

    case GPUDMADirection::FIFO:
    {
      if (s_locals.blitter_state != BlitterState::Idle)
      {
        // A pending VRAM read takes one slot.
        dma_request = (s_locals.blitter_state == BlitterState::ReadingVRAM) ?
                        ((s_locals.fifo.GetSize() + 1) < FIFO_MODE_FULL_WORDS) :
                        (s_locals.fifo.GetSize() < FIFO_SIZE);
        break;
      }

      // Not full until enough words are queued. A held polygon keeps some of its slots until the release.
      const u32 held_words = dreq_held ? s_GP0_command_table[s_locals.render_command.bits >> 24].held_words : 0;
      dma_request = ((s_locals.fifo.GetSize() + held_words) < FIFO_MODE_FULL_WORDS ||
                     s_locals.fifo.GetSize() < s_locals.command_total_words);
    }
    break;

    case GPUDMADirection::CPUtoGP0:
      dma_request = s_locals.GPUSTAT.ready_to_receive_dma;
      break;

    case GPUDMADirection::GPUREADtoCPU:
      dma_request = s_locals.GPUSTAT.ready_to_send_vram;
      break;

    default:
      dma_request = false;
      break;
  }
  s_locals.GPUSTAT.dma_data_request = dma_request;
  DMA::SetRequest(DMA::Channel::GPU, dma_request);
}

void GPU::UpdateGPUIdle()
{
  s_locals.GPUSTAT.gpu_idle =
    (s_locals.blitter_state == BlitterState::Idle && s_locals.pending_command_ticks <= 0 && s_locals.fifo.IsEmpty());
}

u32 GPU::ReadRegister(u32 offset)
{
  switch (offset)
  {
    case 0x00:
      return ReadGPUREAD();

    case 0x04:
    {
      // code can be dependent on the odd/even bit, so update the GPU state when reading.
      // we can mitigate this slightly by only updating when the raster is actually hitting a new line
      if (IsCRTCScanlinePending())
        SynchronizeCRTC();
      if (IsCommandCompletionPending())
        s_locals.command_tick_event.InvokeEarlyNoReschedule();

      return s_locals.GPUSTAT.bits;
    }

    default:
      ERROR_LOG("Unhandled register read: {:02X}", offset);
      return UINT32_C(0xFFFFFFFF);
  }
}

void GPU::WriteRegister(u32 offset, u32 value)
{
  switch (offset)
  {
    case 0x00:
    {
      if (s_locals.gpu_dump) [[unlikely]]
        s_locals.gpu_dump->WriteGP0Packet(value);

      // FIFO can be overflowed through direct GP0 writes if the command tick event hasn't run, because
      // there's no backpressure applied to the CPU. Instead force the GPU to run and catch up.
      if (s_locals.fifo.GetSize() >= FIFO_SIZE) [[unlikely]]
      {
        s_locals.command_tick_event.InvokeEarlyNoReschedule();

        if (s_locals.fifo.GetSize() >= s_locals.fifo.GetCapacity()) [[unlikely]]
        {
          WARNING_LOG("GPU FIFO overflow via GP0 write, size={}", s_locals.fifo.GetSize());
          return;
        }
      }

      s_locals.fifo.Push(value);
      ExecuteCommands();
      return;
    }

    case 0x04:
    {
      if (s_locals.gpu_dump) [[unlikely]]
        s_locals.gpu_dump->WriteGP1Packet(value);

      WriteGP1(value);
      return;
    }

    default:
    {
      ERROR_LOG("Unhandled register write: {:02X} <- {:08X}", offset, value);
      return;
    }
  }
}

void GPU::DMARead(u32* RESTRICT words, u32 word_count)
{
  if (s_locals.GPUSTAT.dma_direction != GPUDMADirection::GPUREADtoCPU)
  {
    ERROR_LOG("Invalid DMA direction from GPU DMA read");
    std::fill_n(words, word_count, UINT32_C(0xFFFFFFFF));
    return;
  }

  for (u32 i = 0; i < word_count; i++)
    words[i] = ReadGPUREAD();
}

void GPU::DMAWrite(const u32* RESTRICT words, u32 address, u32 increment, u32 word_count)
{
  if (s_locals.GPUSTAT.dma_direction != GPUDMADirection::CPUtoGP0 &&
      s_locals.GPUSTAT.dma_direction != GPUDMADirection::FIFO)
  {
    return;
  }

  if (GPUDump::Recorder* dump = GPU::GetGPUDump()) [[unlikely]]
  {
    // No wraparound?
    dump->BeginGP0Packet(word_count);
    dump->WriteWords(words, word_count);
    dump->EndGP0Packet();
  }

  const u32 mask = g_bus.ram_mask;
  if (const u32 contig_words = std::min(word_count, s_locals.fifo.GetContiguousSpace()); contig_words > 0)
  {
    const u32* RESTRICT const contig_words_end = words + contig_words;
    u32* RESTRICT fifo_ptr = reinterpret_cast<u32*>(s_locals.fifo.GetWritePointer());
    while (words < contig_words_end)
    {
      *(fifo_ptr++) = *(words++);
      *(fifo_ptr++) = address;
      address = (address + increment) & mask;
    }

    s_locals.fifo.AdvanceTail(contig_words);
    word_count -= contig_words;
  }

  const u32* RESTRICT const words_end = words + word_count;
  while (words < words_end)
  {
    s_locals.fifo.Push((ZeroExtend64(address) << 32) | ZeroExtend64(*(words++)));
    address = (address + increment) & mask;
  }

  ExecuteCommands();

  // The request is only checked between blocks, so a long block overflows the FIFO when the GPU is busy.
  if (s_locals.fifo.GetSize() > FIFO_SIZE && s_locals.blitter_state == BlitterState::Idle) [[unlikely]]
    HandleFIFOOverflow();
}

/**
 * NTSC GPU clock 53.693175 MHz
 * PAL GPU clock 53.203425 MHz
 * courtesy of @ggrtk
 *
 * NTSC - sysclk * 715909 / 451584
 * PAL - sysclk * 709379 / 451584
 */

TickCount GPU::GetCRTCFrequency()
{
  return s_locals.console_is_pal ? 53203425 : 53693175;
}

u64 GPU::GetCRTCSubTicksPerSystemTick()
{
  return (s_locals.console_is_pal ? u64(709379) : u64(715909)) << BoolToUInt8(s_locals.double_crtc_clock);
}

TickCount GPU::CRTCSubTicksToSystemTicks(u64 subticks)
{
  // Round up at both steps so an event never fires early, even one subtick past a boundary.
  if (s_locals.double_crtc_clock) [[unlikely]]
    subticks = (subticks + 1) / 2;

  // deliberately uses the if to enable optimization of the integer divide
  if (!s_locals.console_is_pal)
    return static_cast<TickCount>((subticks + (715909 - 1)) / 715909);
  else
    return static_cast<TickCount>((subticks + (709379 - 1)) / 709379);
}

std::pair<TickCount, TickCount> GPU::SystemTicksToCRTCTicks(TickCount sysclk_ticks, TickCount fractional_ticks)
{
  const u64 mul = u64(sysclk_ticks) * GetCRTCSubTicksPerSystemTick() + u64(fractional_ticks);
  return {static_cast<TickCount>(mul / CRTC_SUBTICKS_PER_TICK), static_cast<TickCount>(mul % CRTC_SUBTICKS_PER_TICK)};
}

void GPU::AddCommandTicks(TickCount ticks)
{
  s_locals.pending_command_ticks += ticks;
  s_locals.active_ticks_since_last_update += ticks;
}

void GPU::SynchronizeCRTC()
{
  // The event always gets rescheduled.
  s_locals.crtc_tick_event.InvokeEarlyNoReschedule();
}

u64 GPU::GetCRTCLineSubTicks()
{
  const CRTCState& cs = s_locals.crtc_state;
  return u64(cs.horizontal_total) * CRTC_SUBTICKS_PER_TICK + u64(cs.horizontal_total_fraction);
}

u64 GPU::GetCRTCFieldSubTicks()
{
  const CRTCState& cs = s_locals.crtc_state;
  return GetCRTCLineSubTicks() *
         ((cs.current_scanline < cs.vertical_total && !cs.frame_end_missed) ? cs.vertical_total : LINE_COUNTER_WRAP);
}

float GPU::ComputeHorizontalFrequency()
{
  return static_cast<float>(static_cast<double>(u64(System::GetTicksPerSecond()) * GetCRTCSubTicksPerSystemTick()) /
                            static_cast<double>(GetCRTCLineSubTicks()));
}

float GPU::ComputeVerticalFrequency()
{
  // Interlaced fields alternate between the long and short field, so use the average of the two.
  const CRTCState& cs = s_locals.crtc_state;
  const double lines = s_locals.GPUSTAT.vertical_interlace ? (cs.vertical_total + cs.interlaced_field - 0.5) :
                                                             static_cast<double>(cs.vertical_total);
  return static_cast<float>(static_cast<double>(u64(System::GetTicksPerSecond()) * GetCRTCSubTicksPerSystemTick()) /
                            (static_cast<double>(GetCRTCLineSubTicks()) * lines));
}

float GPU::ComputePixelAspectRatio()
{
  float sar =
    (s_locals.crtc_state.display_width > 0 && s_locals.crtc_state.display_height > 0) ?
      static_cast<float>(s_locals.crtc_state.display_width) / static_cast<float>(s_locals.crtc_state.display_height) :
      1.0f;

  // Force 4:3 for 24-bit modes option.
  const DisplayAspectRatio dar_type =
    (!g_settings.display_force_4_3_for_24bit || !s_locals.GPUSTAT.display_area_color_depth_24) ?
      g_settings.display_aspect_ratio :
      DisplayAspectRatio::Auto();
  float dar = 4.0f / 3.0f;
  if (dar_type == DisplayAspectRatio::PAR1_1())
  {
    dar = sar;
  }
  else if (dar_type == DisplayAspectRatio::Stretch())
  {
    const WindowInfo& wi = VideoThread::GetRenderWindowInfo();
    if (!wi.IsSurfaceless() && wi.surface_width > 0 && wi.surface_height > 0)
    {
      // Correction is applied to the GTE for stretch to fit, that way it fills the window.
      dar = static_cast<float>(wi.surface_width) / static_cast<float>(wi.surface_height);
    }
  }
  else
  {
    sar /= ComputeAspectRatioCorrection();
    if (dar_type != DisplayAspectRatio::Auto())
    {
      dar = static_cast<float>(g_settings.display_aspect_ratio.numerator) /
            static_cast<float>(g_settings.display_aspect_ratio.denominator);
    }
  }

  return (dar / sar);
}

float GPU::ComputeAspectRatioCorrection()
{
  const CRTCState& cs = s_locals.crtc_state;
  float relative_width = static_cast<float>(cs.horizontal_visible_end - cs.horizontal_visible_start);
  float relative_height = static_cast<float>(cs.vertical_visible_end - cs.vertical_visible_start);
  if (relative_width <= 0 || relative_height <= 0 || g_settings.display_aspect_ratio == DisplayAspectRatio::PAR1_1())
    return 1.0f;

  // Apply aspect ratio correction for all borders, or overscan with altered display range.
  // That way if cropping is performed, the original aspect ratio is maintained.
  switch (g_settings.display_crop_mode)
  {
    case DisplayCropMode::Borders:
    case DisplayCropMode::None:
    {
      if (s_locals.GPUSTAT.pal_mode)
      {
        relative_width /= static_cast<float>(PAL_HORIZONTAL_ACTIVE_END - PAL_HORIZONTAL_ACTIVE_START);
        relative_height /= static_cast<float>(PAL_VERTICAL_ACTIVE_END - PAL_VERTICAL_ACTIVE_START);
      }
      else
      {
        relative_width /= static_cast<float>(NTSC_HORIZONTAL_ACTIVE_END - NTSC_HORIZONTAL_ACTIVE_START);
        relative_height /= static_cast<float>(NTSC_VERTICAL_ACTIVE_END - NTSC_VERTICAL_ACTIVE_START);
      }
    }
    break;

    case DisplayCropMode::Overscan:
    {
      if (s_locals.GPUSTAT.pal_mode)
      {
        relative_width /= static_cast<float>(PAL_OVERSCAN_HORIZONTAL_ACTIVE_END - PAL_OVERSCAN_HORIZONTAL_ACTIVE_START);
        relative_height /= static_cast<float>(PAL_OVERSCAN_VERTICAL_ACTIVE_END - PAL_OVERSCAN_VERTICAL_ACTIVE_START);
      }
      else
      {
        relative_width /=
          static_cast<float>(NTSC_OVERSCAN_HORIZONTAL_ACTIVE_END - NTSC_OVERSCAN_HORIZONTAL_ACTIVE_START);
        relative_height /= static_cast<float>(NTSC_OVERSCAN_VERTICAL_ACTIVE_END - NTSC_OVERSCAN_VERTICAL_ACTIVE_START);
      }
    }
    break;

    case DisplayCropMode::OverscanUncorrected:
    case DisplayCropMode::BordersUncorrected:
    default:
      return 1.0f;
  }

  return (relative_width / relative_height);
}

GSVector2 GPU::CalculateRenderWindowSize(DisplayFineCropMode mode, std::span<const s16, 4> amount,
                                         float pixel_aspect_ratio, const GSVector2 video_size,
                                         const GSVector2 source_size, const GSVector2 window_size)
{
  GSVector2 size = video_size;
  if (pixel_aspect_ratio < 1.0f)
  {
    // stretch height, preserve width
    size.y = size.y / pixel_aspect_ratio;
  }
  else
  {
    // stretch width, preserve height
    size.x = size.x * pixel_aspect_ratio;
  }

  if (mode != DisplayFineCropMode::None)
  {
    GSVector4 crop_amount = GSVector4(GSVector4i::loadl<false>(amount.data()).s16to32());
    switch (mode)
    {
      case DisplayFineCropMode::VideoResolution:
        break;

      case DisplayFineCropMode::InternalResolution:
        crop_amount *= GSVector4::xyxy(size / source_size);
        break;

      case DisplayFineCropMode::WindowResolution:
        crop_amount *= GSVector4::xyxy(size / window_size);
        break;

        DefaultCaseIsUnreachable();
    }

    size = (size - crop_amount.xy() - crop_amount.zw()).max(GSVector2::cxpr(1.0f));
  }

  return size;
}

void GPU::UpdateCRTCConfig()
{
  UpdateCRTCConfig(s_locals.crtc_state.display_vram_width, s_locals.crtc_state.display_vram_height,
                   s_locals.crtc_state.vertical_total);
}

void GPU::UpdateCRTCConfig(u16 old_vram_width, u16 old_vram_height, u16 old_vertical_total)
{
  static constexpr std::array<u16, 8> dot_clock_dividers = {{10, 8, 5, 4, 7, 7, 7, 7}};
  CRTCState& cs = s_locals.crtc_state;

  const ForceVideoTimingMode timing = g_settings.gpu_force_video_timing;
  s_locals.double_crtc_clock = (timing == ForceVideoTimingMode::NTSC120 || timing == ForceVideoTimingMode::PAL100);

  cs.vertical_total = s_locals.GPUSTAT.pal_mode ? PAL_TOTAL_LINES : NTSC_TOTAL_LINES;
  u16 half_ticks_per_line = s_locals.GPUSTAT.pal_mode ? PAL_HALF_TICKS_PER_LINE : NTSC_HALF_TICKS_PER_LINE;
  cs.horizontal_total = half_ticks_per_line / 2;
  cs.horizontal_active_start = s_locals.GPUSTAT.pal_mode ? PAL_HORIZONTAL_ACTIVE_START : NTSC_HORIZONTAL_ACTIVE_START;
  cs.horizontal_active_end = s_locals.GPUSTAT.pal_mode ? PAL_HORIZONTAL_ACTIVE_END : NTSC_HORIZONTAL_ACTIVE_END;

  const u8 horizontal_resolution_index =
    s_locals.GPUSTAT.horizontal_resolution_1 | (s_locals.GPUSTAT.horizontal_resolution_2 << 2);
  cs.dot_clock_divider = dot_clock_dividers[horizontal_resolution_index];
  cs.horizontal_display_start =
    (std::min<TickCount>(cs.regs.X1, cs.horizontal_total) / cs.dot_clock_divider) * cs.dot_clock_divider;
  cs.horizontal_display_end =
    (std::min<TickCount>(cs.regs.X2, cs.horizontal_total) / cs.dot_clock_divider) * cs.dot_clock_divider;
  cs.vertical_display_start = std::min<u16>(cs.regs.Y1, cs.vertical_total);
  cs.vertical_display_end = std::min<u16>(cs.regs.Y2, cs.vertical_total);

  if (s_locals.GPUSTAT.pal_mode && (timing == ForceVideoTimingMode::NTSC || timing == ForceVideoTimingMode::NTSC120))
  {
    // scale to NTSC parameters
    cs.horizontal_display_start = static_cast<u16>(
      (static_cast<u32>(cs.horizontal_display_start) * NTSC_HALF_TICKS_PER_LINE) / PAL_HALF_TICKS_PER_LINE);
    cs.horizontal_display_end = static_cast<u16>(
      ((static_cast<u32>(cs.horizontal_display_end) * NTSC_HALF_TICKS_PER_LINE) + (PAL_HALF_TICKS_PER_LINE - 1)) /
      PAL_HALF_TICKS_PER_LINE);
    cs.vertical_display_start =
      static_cast<u16>((static_cast<u32>(cs.vertical_display_start) * NTSC_TOTAL_LINES) / PAL_TOTAL_LINES);
    cs.vertical_display_end = static_cast<u16>(
      ((static_cast<u32>(cs.vertical_display_end) * NTSC_TOTAL_LINES) + (PAL_TOTAL_LINES - 1)) / PAL_TOTAL_LINES);

    cs.vertical_total = NTSC_TOTAL_LINES;
    half_ticks_per_line = NTSC_HALF_TICKS_PER_LINE;
  }
  else if (!s_locals.GPUSTAT.pal_mode &&
           (timing == ForceVideoTimingMode::PAL || timing == ForceVideoTimingMode::PAL100))
  {
    // scale to PAL parameters
    cs.horizontal_display_start = static_cast<u16>(
      (static_cast<u32>(cs.horizontal_display_start) * PAL_HALF_TICKS_PER_LINE) / NTSC_HALF_TICKS_PER_LINE);
    cs.horizontal_display_end = static_cast<u16>(
      ((static_cast<u32>(cs.horizontal_display_end) * PAL_HALF_TICKS_PER_LINE) + (NTSC_HALF_TICKS_PER_LINE - 1)) /
      NTSC_HALF_TICKS_PER_LINE);
    cs.vertical_display_start =
      static_cast<u16>((static_cast<u32>(cs.vertical_display_start) * PAL_TOTAL_LINES) / NTSC_TOTAL_LINES);
    cs.vertical_display_end = static_cast<u16>(
      ((static_cast<u32>(cs.vertical_display_end) * PAL_TOTAL_LINES) + (NTSC_TOTAL_LINES - 1)) / NTSC_TOTAL_LINES);

    cs.vertical_total = PAL_TOTAL_LINES;
    half_ticks_per_line = PAL_HALF_TICKS_PER_LINE;
  }

  // Interlaced fields alternate between 263 and 262 lines in NTSC, 313 and 312 in PAL. The odd field is the short one.
  if (s_locals.GPUSTAT.vertical_interlace)
    cs.vertical_total = cs.vertical_total - BoolToUInt16(cs.vertical_total == PAL_TOTAL_LINES) - cs.interlaced_field;

  cs.horizontal_display_start = System::ScaleTicksToOverclock(cs.horizontal_display_start);
  cs.horizontal_display_end = System::ScaleTicksToOverclock(cs.horizontal_display_end);
  cs.horizontal_active_start = System::ScaleTicksToOverclock(cs.horizontal_active_start);
  cs.horizontal_active_end = System::ScaleTicksToOverclock(cs.horizontal_active_end);

  // Scale the whole line in subticks, so NTSC's half tick survives overclocking.
  u64 line_subticks = u64(half_ticks_per_line) * (CRTC_SUBTICKS_PER_TICK / 2);
  if (g_settings.cpu_overclock_active)
  {
    line_subticks = (line_subticks * g_settings.cpu_overclock_numerator + (g_settings.cpu_overclock_denominator - 1)) /
                    g_settings.cpu_overclock_denominator;
  }
  cs.horizontal_total = static_cast<TickCount>(line_subticks / CRTC_SUBTICKS_PER_TICK);
  cs.horizontal_total_fraction = static_cast<TickCount>(line_subticks % CRTC_SUBTICKS_PER_TICK);

  const u64 position =
    (u64(cs.current_tick_in_scanline) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks)) % line_subticks;
  cs.current_tick_in_scanline = static_cast<TickCount>(position / CRTC_SUBTICKS_PER_TICK);
  cs.fractional_ticks = static_cast<TickCount>(position % CRTC_SUBTICKS_PER_TICK);
  UpdateCRTCHBlankFlag();

  // Switching between NTSC and PAL keeps the line within the field. Switching interlace leaves the line counter alone,
  // even if it is now past the end, and a line already past the end keeps running on until the counter wraps.
  if (cs.current_scanline < old_vertical_total && !cs.frame_end_missed &&
      (old_vertical_total > NTSC_TOTAL_LINES) != (cs.vertical_total > NTSC_TOTAL_LINES))
  {
    cs.current_scanline %= cs.vertical_total;
  }

  System::SetVideoFrameRate(ComputeVerticalFrequency());

  UpdateCRTCDisplayParameters(old_vram_width, old_vram_height);
  RescheduleCRTC();
}

void GPU::UpdateCRTCDisplayParameters()
{
  UpdateCRTCDisplayParameters(s_locals.crtc_state.display_vram_width, s_locals.crtc_state.display_vram_height);
}

void GPU::UpdateCRTCDisplayParameters(u16 old_vram_width, u16 old_vram_height)
{
  CRTCState& cs = s_locals.crtc_state;
  const DisplayCropMode crop_mode = g_settings.display_crop_mode;

  // Offsets are specific to the game, the BIOS shell is always at the standard position.
  const bool apply_offsets = System::IsGameStarted();
  const s32 active_start_offset = apply_offsets ? g_settings.display_active_start_offset : 0;
  const s32 active_end_offset = apply_offsets ? g_settings.display_active_end_offset : 0;
  const s32 line_start_offset = apply_offsets ? g_settings.display_line_start_offset : 0;
  const s32 line_end_offset = apply_offsets ? g_settings.display_line_end_offset : 0;

  const u16 horizontal_total = (s_locals.GPUSTAT.pal_mode ? PAL_HALF_TICKS_PER_LINE : NTSC_HALF_TICKS_PER_LINE) / 2;
  const u16 vertical_total = s_locals.GPUSTAT.pal_mode ? PAL_TOTAL_LINES : NTSC_TOTAL_LINES;
  const u16 horizontal_display_start =
    (std::min<u16>(cs.regs.X1, horizontal_total) / cs.dot_clock_divider) * cs.dot_clock_divider;
  const u16 horizontal_display_end =
    (std::min<u16>(cs.regs.X2, horizontal_total) / cs.dot_clock_divider) * cs.dot_clock_divider;
  const u16 vertical_display_start = std::min<u16>(cs.regs.Y1, vertical_total);
  const u16 vertical_display_end = std::min<u16>(cs.regs.Y2, vertical_total);
  const u16 old_horizontal_visible_start = cs.horizontal_visible_start;
  const u16 old_horizontal_visible_end = cs.horizontal_visible_end;
  const u16 old_vertical_visible_start = cs.vertical_visible_start;
  const u16 old_vertical_visible_end = cs.vertical_visible_end;

  if (s_locals.GPUSTAT.pal_mode)
  {
    // TODO: Verify PAL numbers.
    switch (crop_mode)
    {
      case DisplayCropMode::None:
        cs.horizontal_visible_start = PAL_HORIZONTAL_ACTIVE_START;
        cs.horizontal_visible_end = PAL_HORIZONTAL_ACTIVE_END;
        cs.vertical_visible_start = PAL_VERTICAL_ACTIVE_START;
        cs.vertical_visible_end = PAL_VERTICAL_ACTIVE_END;
        break;

      case DisplayCropMode::Overscan:
      case DisplayCropMode::OverscanUncorrected:
        cs.horizontal_visible_start = static_cast<u16>(
          std::max<s32>(0, static_cast<s32>(PAL_OVERSCAN_HORIZONTAL_ACTIVE_START) + active_start_offset));
        cs.horizontal_visible_end = static_cast<u16>(std::max<s32>(
          cs.horizontal_visible_start, static_cast<s32>(PAL_OVERSCAN_HORIZONTAL_ACTIVE_END) + active_end_offset));
        cs.vertical_visible_start =
          static_cast<u16>(std::max<s32>(0, static_cast<s32>(PAL_OVERSCAN_VERTICAL_ACTIVE_START) + line_start_offset));
        cs.vertical_visible_end = static_cast<u16>(std::max<s32>(
          cs.vertical_visible_start, static_cast<s32>(PAL_OVERSCAN_VERTICAL_ACTIVE_END) + line_end_offset));
        break;

      case DisplayCropMode::Borders:
      case DisplayCropMode::BordersUncorrected:
      default:
        cs.horizontal_visible_start = horizontal_display_start;
        cs.horizontal_visible_end = horizontal_display_end;
        cs.vertical_visible_start = vertical_display_start;
        cs.vertical_visible_end = vertical_display_end;
        break;
    }
    cs.horizontal_visible_start =
      std::clamp<u16>(cs.horizontal_visible_start, PAL_HORIZONTAL_ACTIVE_START, PAL_HORIZONTAL_ACTIVE_END);
    cs.horizontal_visible_end =
      std::clamp<u16>(cs.horizontal_visible_end, cs.horizontal_visible_start, PAL_HORIZONTAL_ACTIVE_END);
    cs.vertical_visible_start =
      std::clamp<u16>(cs.vertical_visible_start, PAL_VERTICAL_ACTIVE_START, PAL_VERTICAL_ACTIVE_END);
    cs.vertical_visible_end =
      std::clamp<u16>(cs.vertical_visible_end, cs.vertical_visible_start, PAL_VERTICAL_ACTIVE_END);
  }
  else
  {
    switch (crop_mode)
    {
      case DisplayCropMode::None:
        cs.horizontal_visible_start = NTSC_HORIZONTAL_ACTIVE_START;
        cs.horizontal_visible_end = NTSC_HORIZONTAL_ACTIVE_END;
        cs.vertical_visible_start = NTSC_VERTICAL_ACTIVE_START;
        cs.vertical_visible_end = NTSC_VERTICAL_ACTIVE_END;
        break;

      case DisplayCropMode::Overscan:
      case DisplayCropMode::OverscanUncorrected:
        cs.horizontal_visible_start = static_cast<u16>(
          std::max<s32>(0, static_cast<s32>(NTSC_OVERSCAN_HORIZONTAL_ACTIVE_START) + active_start_offset));
        cs.horizontal_visible_end = static_cast<u16>(std::max<s32>(
          cs.horizontal_visible_start, static_cast<s32>(NTSC_OVERSCAN_HORIZONTAL_ACTIVE_END) + active_end_offset));
        cs.vertical_visible_start =
          static_cast<u16>(std::max<s32>(0, static_cast<s32>(NTSC_OVERSCAN_VERTICAL_ACTIVE_START) + line_start_offset));
        cs.vertical_visible_end = static_cast<u16>(std::max<s32>(
          cs.vertical_visible_start, static_cast<s32>(NTSC_OVERSCAN_VERTICAL_ACTIVE_END) + line_end_offset));
        break;

      case DisplayCropMode::Borders:
      case DisplayCropMode::BordersUncorrected:
      default:
        cs.horizontal_visible_start = horizontal_display_start;
        cs.horizontal_visible_end = horizontal_display_end;
        cs.vertical_visible_start = vertical_display_start;
        cs.vertical_visible_end = vertical_display_end;
        break;
    }
    cs.horizontal_visible_start =
      std::clamp<u16>(cs.horizontal_visible_start, NTSC_HORIZONTAL_ACTIVE_START, NTSC_HORIZONTAL_ACTIVE_END);
    cs.horizontal_visible_end =
      std::clamp<u16>(cs.horizontal_visible_end, cs.horizontal_visible_start, NTSC_HORIZONTAL_ACTIVE_END);
    cs.vertical_visible_start =
      std::clamp<u16>(cs.vertical_visible_start, NTSC_VERTICAL_ACTIVE_START, NTSC_VERTICAL_ACTIVE_END);
    cs.vertical_visible_end =
      std::clamp<u16>(cs.vertical_visible_end, cs.vertical_visible_start, NTSC_VERTICAL_ACTIVE_END);
  }

  // If force-progressive is enabled, we only double the height in 480i mode. This way non-interleaved 480i framebuffers
  // won't be broken when displayed.
  const u8 y_shift = BoolToUInt8(s_locals.GPUSTAT.vertical_interlace && s_locals.GPUSTAT.vertical_resolution);
  const u8 height_shift = s_locals.force_progressive_scan ? y_shift : BoolToUInt8(s_locals.GPUSTAT.vertical_interlace);

  // Determine screen size.
  cs.display_width = (cs.horizontal_visible_end - cs.horizontal_visible_start) / cs.dot_clock_divider;
  cs.display_height = (cs.vertical_visible_end - cs.vertical_visible_start) << height_shift;

  // Determine number of pixels outputted from VRAM (in general, round to 4-pixel multiple).
  // TODO: Verify behavior if values are outside of the active video portion of scanline.
  const u16 horizontal_display_ticks =
    (horizontal_display_end < horizontal_display_start) ? 0 : (horizontal_display_end - horizontal_display_start);

  const u16 horizontal_display_pixels = horizontal_display_ticks / cs.dot_clock_divider;
  if (horizontal_display_pixels == 1u)
    cs.display_vram_width = 4u;
  else
    cs.display_vram_width = (horizontal_display_pixels + 2u) & ~3u;

  // Determine if we need to adjust the VRAM rectangle (because the display is starting outside the visible area) or add
  // padding.
  u16 horizontal_skip_pixels;
  if (horizontal_display_start >= cs.horizontal_visible_start)
  {
    cs.display_origin_left = (horizontal_display_start - cs.horizontal_visible_start) / cs.dot_clock_divider;
    cs.display_vram_left = cs.regs.X;
    horizontal_skip_pixels = 0;
  }
  else
  {
    horizontal_skip_pixels = (cs.horizontal_visible_start - horizontal_display_start) / cs.dot_clock_divider;
    cs.display_origin_left = 0;
    cs.display_vram_left = (cs.regs.X + horizontal_skip_pixels) % VRAM_WIDTH;
  }

  // apply the crop from the start (usually overscan)
  cs.display_vram_width -= std::min(cs.display_vram_width, horizontal_skip_pixels);

  // Apply crop from the end by shrinking VRAM rectangle width if display would end outside the visible area.
  cs.display_vram_width = std::min<u16>(cs.display_vram_width, cs.display_width - cs.display_origin_left);

  if (vertical_display_start >= cs.vertical_visible_start)
  {
    cs.display_origin_top = (vertical_display_start - cs.vertical_visible_start) << y_shift;
    cs.display_vram_top = cs.regs.Y & GetAddressableVRAMHeightMask();
  }
  else
  {
    cs.display_origin_top = 0;
    cs.display_vram_top =
      (cs.regs.Y + ((cs.vertical_visible_start - vertical_display_start) << y_shift)) & GetAddressableVRAMHeightMask();
  }

  if (vertical_display_end <= cs.vertical_visible_end)
  {
    cs.display_vram_height =
      (vertical_display_end -
       std::min(vertical_display_end, std::max(vertical_display_start, cs.vertical_visible_start)))
      << height_shift;
  }
  else
  {
    cs.display_vram_height =
      (cs.vertical_visible_end -
       std::min(cs.vertical_visible_end, std::max(vertical_display_start, cs.vertical_visible_start)))
      << height_shift;
  }

  if (old_horizontal_visible_start != cs.horizontal_visible_start ||
      old_horizontal_visible_end != cs.horizontal_visible_end ||
      old_vertical_visible_start != cs.vertical_visible_start || old_vertical_visible_end != cs.vertical_visible_end)
  {
    System::UpdateGTEAspectRatio();
  }

  if ((cs.display_vram_width != old_vram_width || cs.display_vram_height != old_vram_height) &&
      g_settings.gpu_automatic_resolution_scale)
  {
    System::UpdateAutomaticResolutionScale();
  }
}

GSVector2i GPU::GetCRTCVideoSize()
{
  // Verify assumptions about struct layout.
  static_assert(offsetof(CRTCState, display_width) + sizeof(u16) == offsetof(CRTCState, display_height));
  return GSVector2i::load32(&s_locals.crtc_state.display_width).u16to32();
}

GSVector4i GPU::GetCRTCVideoActiveRect()
{
  static_assert(offsetof(CRTCState, display_origin_left) + sizeof(u16) == offsetof(CRTCState, display_origin_top) &&
                offsetof(CRTCState, display_vram_width) + sizeof(u16) == offsetof(CRTCState, display_vram_height));
  const GSVector2i origin = GSVector2i::load32(&s_locals.crtc_state.display_origin_left).u16to32();
  const GSVector2i size = GSVector2i::load32(&s_locals.crtc_state.display_vram_width).u16to32();
  return GSVector4i::xyxy(origin, origin.add32(size));
}

GSVector4i GPU::GetCRTCVRAMSourceRect()
{
  static_assert(offsetof(CRTCState, display_vram_left) + sizeof(u16) == offsetof(CRTCState, display_vram_top) &&
                offsetof(CRTCState, display_vram_top) + sizeof(u16) == offsetof(CRTCState, display_vram_width) &&
                offsetof(CRTCState, display_vram_width) + sizeof(u16) == offsetof(CRTCState, display_vram_height));
  const GSVector4i rc = GSVector4i::loadl<false>(&s_locals.crtc_state.display_vram_left).u16to32();
  const GSVector2i origin = rc.xy();
  return GSVector4i::xyxy(origin, origin.add32(rc.zw()));
}

ALWAYS_INLINE bool GPU::IsDisplayDisabled()
{
  return s_locals.GPUSTAT.display_disable || s_locals.crtc_state.display_vram_width == 0 ||
         s_locals.crtc_state.display_vram_height == 0;
}

bool GPU::IsInterlacedDisplayEnabled()
{
  return (!s_locals.force_progressive_scan && s_locals.GPUSTAT.vertical_interlace);
}

bool GPU::IsProgressiveDisplayScanForced()
{
  return (s_locals.force_progressive_scan && s_locals.GPUSTAT.vertical_interlace);
}

ALWAYS_INLINE bool GPU::IsInterlacedRenderingEnabled()
{
  return (!s_locals.force_progressive_scan && s_locals.GPUSTAT.SkipDrawingToActiveField());
}

bool GPU::IsInPALMode()
{
  return s_locals.GPUSTAT.pal_mode;
}

ALWAYS_INLINE_RELEASE u64 GPU::GetPendingCRTCSubTicks()
{
  return u64(s_locals.crtc_tick_event.GetTicksSinceLastExecution()) * GetCRTCSubTicksPerSystemTick();
}

ALWAYS_INLINE_RELEASE TickCount GPU::GetPendingCommandTicks()
{
  if (!s_locals.command_tick_event.IsActive())
    return 0;

  return s_locals.command_tick_event.GetTicksSinceLastExecution();
}

ALWAYS_INLINE_RELEASE TickCount GPU::GetTicksUntilLine(u32 line)
{
  const CRTCState& cs = s_locals.crtc_state;
  const u32 wrap_line =
    (cs.current_scanline < cs.vertical_total && !cs.frame_end_missed) ? cs.vertical_total : LINE_COUNTER_WRAP;
  line = line ? line : wrap_line;
  return static_cast<TickCount>((line > cs.current_scanline) ? (line - cs.current_scanline) :
                                                               (wrap_line - cs.current_scanline + line));
}

void GPU::RescheduleCRTC()
{
  CRTCState& cs = s_locals.crtc_state;

  // figure out how many GPU ticks until the next vblank or event
  // line 0 is reached at the wrap, as in CRTCTickEvent(), and Y1 can be after or before Y2
  TickCount lines_until_event = GetTicksUntilLine(cs.vertical_display_end);

  // when the timer sync is enabled or vblank end cheats are active we need to sync at vblank start and end
  if (Timers::IsSyncEnabled(HBLANK_TIMER_INDEX) || s_locals.vblank_end_cheats_enabled)
    lines_until_event = std::min(lines_until_event, GetTicksUntilLine(cs.vertical_display_start));
  if (Timers::IsExternalIRQEnabled(HBLANK_TIMER_INDEX))
    lines_until_event = std::min(lines_until_event, Timers::GetTicksUntilIRQ(HBLANK_TIMER_INDEX));

  const u64 line_subticks = GetCRTCLineSubTicks();
  const u64 position = u64(cs.current_tick_in_scanline) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks);
  u64 subticks_until_event = u64(lines_until_event) * line_subticks - position;
  if (Timers::IsExternalIRQEnabled(DOT_TIMER_INDEX))
  {
    // Dots restart on every line, and PAL 320's partial dot counts at the end of the line, see CRTCTickEvent().
    // Lines are scaled to CPU ticks when overclocking, so dots have to be too. Rounded down, because the line is
    // rounded up, so a line that is a whole number of dots (PAL 512 is 681) can't lose one.
    const u64 dots_until_irq = static_cast<u64>(std::max<TickCount>(Timers::GetTicksUntilIRQ(DOT_TIMER_INDEX), 0));
    const u64 subticks_per_dot =
      g_settings.cpu_overclock_active ?
        ((u64(cs.dot_clock_divider) * CRTC_SUBTICKS_PER_TICK * g_settings.cpu_overclock_numerator) /
         g_settings.cpu_overclock_denominator) :
        (u64(cs.dot_clock_divider) * CRTC_SUBTICKS_PER_TICK);
    const u64 dots_per_line = line_subticks / subticks_per_dot +
                              BoolToUInt64(cs.dot_clock_divider == 8 && cs.vertical_total > NTSC_TOTAL_LINES);
    const u64 line_dot = position / subticks_per_dot;
    u64 subticks_until_irq;
    if (dots_until_irq <= (dots_per_line - line_dot))
    {
      subticks_until_irq =
        std::max(std::min((line_dot + dots_until_irq) * subticks_per_dot, line_subticks), position) - position;
    }
    else
    {
      const u64 next_line_dots = dots_until_irq - (dots_per_line - line_dot);
      const u64 full_lines = (next_line_dots - 1) / dots_per_line;
      subticks_until_irq = (line_subticks - position) + full_lines * line_subticks +
                           std::min((next_line_dots - full_lines * dots_per_line) * subticks_per_dot, line_subticks);
    }
    subticks_until_event = std::min(subticks_until_event, subticks_until_irq);
  }

  if (Timers::IsSyncEnabled(DOT_TIMER_INDEX))
  {
    // This could potentially be optimized to skip the time the gate is active, if we're resetting and free running.
    // But realistically, I've only seen sync off (most games), or reset+pause on gate (Konami Lightgun games).
    u64 subticks_until_hblank_start_or_end;
    if (cs.current_tick_in_scanline >= cs.horizontal_active_end)
      subticks_until_hblank_start_or_end =
        line_subticks - position + cs.horizontal_active_start * CRTC_SUBTICKS_PER_TICK;
    else if (cs.current_tick_in_scanline < cs.horizontal_active_start)
      subticks_until_hblank_start_or_end = cs.horizontal_active_start * CRTC_SUBTICKS_PER_TICK - position;
    else
      subticks_until_hblank_start_or_end = cs.horizontal_active_end * CRTC_SUBTICKS_PER_TICK - position;

    subticks_until_event = std::min(subticks_until_event, subticks_until_hblank_start_or_end);
  }

  s_locals.crtc_tick_event.Schedule(CRTCSubTicksToSystemTicks(subticks_until_event));
}

void GPU::SetVBlankEndCheatsEnabled(bool enabled)
{
  if (s_locals.vblank_end_cheats_enabled == enabled)
    return;

  // Can be behind if stopped mid-frame, e.g. at a breakpoint.
  // Frame done runs from the CRTC event, so it's current there.
  if (System::IsValid() && !TimingEvents::IsRunningEvents())
    SynchronizeCRTC();

  // Synchronizing doesn't reschedule if no time has passed.
  s_locals.vblank_end_cheats_enabled = enabled;
  if (System::IsValid())
    RescheduleCRTC();
}

bool GPU::IsCRTCScanlinePending()
{
  // TODO: Most of these should be fields, not lines.
  CRTCState& cs = s_locals.crtc_state;
  const u64 position =
    u64(cs.current_tick_in_scanline) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks) + GetPendingCRTCSubTicks();
  return (position >= GetCRTCLineSubTicks());
}

ALWAYS_INLINE void GPU::UpdateCRTCHBlankFlag()
{
  CRTCState& cs = s_locals.crtc_state;
  cs.in_hblank = (cs.current_tick_in_scanline < cs.horizontal_active_start ||
                  cs.current_tick_in_scanline >= cs.horizontal_active_end);
}

bool GPU::SetCRTCVBlank(bool new_vblank)
{
  CRTCState& cs = s_locals.crtc_state;
  if (cs.in_vblank == new_vblank)
    return false;

  if (new_vblank)
  {
    DEBUG_LOG("Now in v-blank");

    if (s_locals.gpu_dump) [[unlikely]]
    {
      s_locals.gpu_dump->WriteVSync(System::GetGlobalTickCounter());
      if (s_locals.gpu_dump->IsFinished()) [[unlikely]]
        StopRecordingGPUDump();
    }

    // flush any pending draws and "scan out" the image
    System::IncrementFrameNumber();
    UpdateDisplay(!System::IsRunaheadActive());

    // switch fields early. this is needed so we draw to the correct one.
    if (s_locals.GPUSTAT.InInterleaved480iMode())
      cs.interlaced_display_field = cs.interlaced_field ^ 1u;
    else
      cs.interlaced_display_field = 0;
  }

  Timers::SetGate(HBLANK_TIMER_INDEX, new_vblank);
  InterruptController::SetLineState(InterruptController::IRQ::VBLANK, new_vblank);
  cs.in_vblank = new_vblank;
  if (!new_vblank && s_locals.vblank_end_cheats_enabled)
    Cheats::ApplyVBlankEndCodes();

  return new_vblank;
}

ALWAYS_INLINE_RELEASE bool GPU::IsCommandCompletionPending()
{
  if (s_locals.pending_command_ticks <= 0)
    return false;

  // also sync if the DMA request hold has expired, so that bit 28 polling sees the release
  const TickCount elapsed = GetPendingCommandTicks();
  return (elapsed >= s_locals.pending_command_ticks ||
          (s_locals.dreq_hold_ticks > 0 && elapsed >= s_locals.dreq_hold_ticks));
}

void GPU::CRTCTickEvent(void*, TickCount ticks)
{
  CRTCState& cs = s_locals.crtc_state;

  // convert cpu/master clock to GPU ticks, accounting for partial cycles because of the non-integer divider
  const TickCount prev_tick = cs.current_tick_in_scanline;
  const u64 prev_position = u64(prev_tick) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks);
  const auto [gpu_ticks, fractional_ticks] = SystemTicksToCRTCTicks(ticks, cs.fractional_ticks);
  cs.fractional_ticks = fractional_ticks;
  cs.current_tick_in_scanline += gpu_ticks;

  const u64 line_subticks = GetCRTCLineSubTicks();
  u64 position = u64(cs.current_tick_in_scanline) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks);

  if (Timers::IsUsingExternalClock(DOT_TIMER_INDEX))
  {
    // The dot clock restarts on every line, so Timer 0 only counts the dots completed in each line, rounded down.
    // Except PAL 320, which counts 426 like NTSC: the partial dot at the end of the line counts as one.
    // Lines are scaled to CPU ticks when overclocking, so dots have to be too. Rounded down, because the line is
    // rounded up, so a line that is a whole number of dots (PAL 512 is 681) can't lose one.
    const u64 subticks_per_dot =
      g_settings.cpu_overclock_active ?
        ((u64(cs.dot_clock_divider) * CRTC_SUBTICKS_PER_TICK * g_settings.cpu_overclock_numerator) /
         g_settings.cpu_overclock_denominator) :
        (u64(cs.dot_clock_divider) * CRTC_SUBTICKS_PER_TICK);
    const u64 dots_per_line = line_subticks / subticks_per_dot +
                              BoolToUInt64(cs.dot_clock_divider == 8 && cs.vertical_total > NTSC_TOTAL_LINES);
    const u64 lines = position / line_subticks;
    const u64 dots =
      lines * dots_per_line + (position % line_subticks) / subticks_per_dot - prev_position / subticks_per_dot;
    if (dots > 0)
      Timers::AddTicks(DOT_TIMER_INDEX, static_cast<TickCount>(dots));
  }
  if (position < line_subticks)
  {
    // short path when we execute <1 line.. this shouldn't occur often, except when gated (konami lightgun games).
    UpdateCRTCHBlankFlag();
    Timers::SetGate(DOT_TIMER_INDEX, cs.in_hblank);
    if (Timers::IsUsingExternalClock(HBLANK_TIMER_INDEX))
    {
      const u32 hblank_timer_ticks = BoolToUInt32(cs.current_tick_in_scanline >= cs.horizontal_active_end) -
                                     BoolToUInt32(prev_tick >= cs.horizontal_active_end);
      if (hblank_timer_ticks > 0)
        Timers::AddTicks(HBLANK_TIMER_INDEX, static_cast<TickCount>(hblank_timer_ticks));
    }

    RescheduleCRTC();
    return;
  }

  u32 lines_to_draw = static_cast<u32>(position / line_subticks);
  position %= line_subticks;
  cs.current_tick_in_scanline = static_cast<TickCount>(position / CRTC_SUBTICKS_PER_TICK);
  cs.fractional_ticks = static_cast<TickCount>(position % CRTC_SUBTICKS_PER_TICK);
#if 0
  WARNING_LOG("Old line: {}, new line: {}, drawing {}", cs.current_scanline, cs.current_scanline + lines_to_draw,
              lines_to_draw);
#endif

  UpdateCRTCHBlankFlag();
  Timers::SetGate(DOT_TIMER_INDEX, cs.in_hblank);

  if (Timers::IsUsingExternalClock(HBLANK_TIMER_INDEX))
  {
    // lines_to_draw => number of times ticks passed horizontal_total.
    // Subtract one if we were previously in hblank, but only on that line. If it was previously less than
    // horizontal_active_start, we still want to add one, because hblank would have gone inactive, and then active again
    // during the line. Finally add the current line being drawn, if hblank went inactive->active during the line.
    const u32 hblank_timer_ticks = lines_to_draw - BoolToUInt32(prev_tick >= cs.horizontal_active_end) +
                                   BoolToUInt32(cs.current_tick_in_scanline >= cs.horizontal_active_end);
    if (hblank_timer_ticks > 0)
      Timers::AddTicks(HBLANK_TIMER_INDEX, static_cast<TickCount>(hblank_timer_ticks));
  }

  bool frame_done = false;
  while (lines_to_draw > 0)
  {
    // A mode change can leave the line past the end of the field, it then runs on until the counter wraps.
    const u32 wrap_line =
      (cs.current_scanline < cs.vertical_total && !cs.frame_end_missed) ? cs.vertical_total : LINE_COUNTER_WRAP;
    const u32 lines_to_draw_this_loop = std::min(lines_to_draw, wrap_line - cs.current_scanline);
    const u32 prev_scanline = cs.current_scanline;
    cs.current_scanline = Truncate16(cs.current_scanline + lines_to_draw_this_loop);
    lines_to_draw -= lines_to_draw_this_loop;

    // Vblank starts when the scan reaches Y2 and ends when it reaches Y1, the current line isn't compared against the
    // range. Line 0 is reached at the wrap. If both are passed, apply them in scan order, Y2 wins on the same line.
    const u32 start_line = cs.vertical_display_start ? cs.vertical_display_start : wrap_line;
    const u32 end_line = cs.vertical_display_end ? cs.vertical_display_end : wrap_line;
    const bool reached_start = (prev_scanline < start_line && cs.current_scanline >= start_line);
    const bool reached_end = (prev_scanline < end_line && cs.current_scanline >= end_line);
    if (reached_start && (!reached_end || start_line < end_line))
      SetCRTCVBlank(false);
    if (reached_end)
      frame_done |= SetCRTCVBlank(true);
    if (reached_start && reached_end && end_line < start_line)
      SetCRTCVBlank(false);

    // v2 GPUs change bit 13 at the start of the last line, to the inverse of the next field. It holds while interlace
    // is off, or the line counter runs past the field, so the field does too.
    if (s_locals.GPUSTAT.vertical_interlace && !cs.frame_end_missed && prev_scanline < (cs.vertical_total - 1u) &&
        cs.current_scanline >= (cs.vertical_total - 1u))
    {
      s_locals.GPUSTAT.interlaced_field = ConvertToBoolUnchecked(cs.interlaced_field);
    }

    // past the end of vblank?
    if (cs.current_scanline == wrap_line)
    {
      // start the new frame, interlaced odd fields are one line shorter
      const u8 new_field = BoolToUInt8(!s_locals.GPUSTAT.interlaced_field);
      if (s_locals.GPUSTAT.vertical_interlace)
        cs.vertical_total = cs.vertical_total + cs.interlaced_field - new_field;
      cs.current_scanline = 0;
      cs.interlaced_field = new_field;
      cs.frame_end_missed = false;

      // The display field is switched early at vblank start for drawing, but that may have been before the switch to
      // 480i, or vblank may not have started in this field.
      if (s_locals.GPUSTAT.InInterleaved480iMode())
        cs.interlaced_display_field = new_field;
    }
  }

  // alternating even line bit in 240-line mode
  if (s_locals.GPUSTAT.InInterleaved480iMode())
  {
    cs.active_line_lsb = Truncate8((cs.regs.Y + BoolToUInt32(cs.interlaced_display_field)) & u32(1));
    s_locals.GPUSTAT.display_line_lsb =
      ConvertToBoolUnchecked((cs.regs.Y + (BoolToUInt8(!cs.in_vblank) & cs.interlaced_display_field)) & u32(1));
  }
  else
  {
    // Bit 31 is the parity of the VRAM row being displayed, with Y1 showing row Y, and of Y itself outside the display.
    cs.active_line_lsb = 0;
    s_locals.GPUSTAT.display_line_lsb = ConvertToBoolUnchecked(
      (cs.regs.Y + (cs.in_vblank ? 0u : (cs.current_scanline - cs.vertical_display_start))) & u32(1));
  }

  RescheduleCRTC();

  if (frame_done)
  {
    // we can't issue frame done if we're in the middle of executing a rec block, e.g. from reading GPUSTAT
    // defer it until the end of the block in this case.
    if (!TimingEvents::IsRunningEvents()) [[unlikely]]
    {
      DEBUG_LOG("Deferring frame done call");
      s_locals.frame_done_event.Schedule(0);
    }
    else
    {
      System::FrameDone();
    }
  }
}

void GPU::CommandTickEvent(void*, TickCount ticks)
{
  s_locals.pending_command_ticks -= ticks;
  s_locals.dreq_hold_ticks = std::max(s_locals.dreq_hold_ticks - ticks, 0);

  s_locals.executing_commands = true;
  ExecuteCommands();
  UpdateCommandTickEvent();
  s_locals.executing_commands = false;
}

void GPU::FrameDoneEvent(void*, TickCount ticks)
{
  DebugAssert(TimingEvents::IsRunningEvents());
  s_locals.frame_done_event.Deactivate();
  System::FrameDone();
}

void GPU::UpdateCommandTickEvent()
{
  if (s_locals.pending_command_ticks <= 0)
  {
    s_locals.pending_command_ticks = 0;
    s_locals.dreq_hold_ticks = 0;
    s_locals.command_tick_event.Deactivate();
  }
  else
  {
    // Wake up early to release the DMA request if a polygon is holding it.
    // Both are relative to the last execution, so take off the time that has passed since then.
    const TickCount ticks = (s_locals.dreq_hold_ticks > 0) ? s_locals.dreq_hold_ticks : s_locals.pending_command_ticks;
    s_locals.command_tick_event.SetIntervalAndSchedule(std::max(ticks - GetPendingCommandTicks(), 1));
  }
}

u8 GPU::UpdateOrGetGPUBusyPct()
{
  // Keep both divisors constant so the per-frame check avoids an integer divide.
  const u32 frame_number = System::GetFrameNumber();
  if ((s_locals.GPUSTAT.pal_mode ? (frame_number % 50) : (frame_number % 60)) != 0) [[likely]]
    return s_locals.last_gpu_busy_pct;

  const u32 sample_frames = s_locals.GPUSTAT.pal_mode ? 50 : 60;
  const double ticks_per_frame = static_cast<double>(s_locals.active_ticks_since_last_update) / sample_frames;
  const double usage_pct = ComputeGPUBusyPercentage(ticks_per_frame, ComputeVerticalFrequency(),
                                                    System::ScaleTicksToOverclock(System::MASTER_CLOCK));

  DEBUG_LOG("PSX GPU Usage: {:.2f}% [{:.0f} cycles avg per frame]", usage_pct, ticks_per_frame);
  s_locals.active_ticks_since_last_update = 0;

  s_locals.last_gpu_busy_pct = static_cast<u8>(std::min<double>(std::round(usage_pct), 100));
  return s_locals.last_gpu_busy_pct;
}

GSVector2 GPU::ConvertScreenCoordinatesToDisplayCoordinates(GSVector2 window_pos)
{
  const WindowInfo& wi = VideoThread::GetRenderWindowInfo();
  if (wi.IsSurfaceless())
    return GSVector2::cxpr(-1.0f);

  GSVector4 crop_amount = GSVector4::zero();
  GSVector4i source_rc, display_rc, draw_rc;
  const GSVector2i crtc_video_size = GetCRTCVideoSize();
  CalculateDrawRect(GSVector2i(wi.surface_width, wi.surface_height), crtc_video_size, GetCRTCVideoActiveRect(),
                    GetCRTCVRAMSourceRect(), g_settings.display_rotation, g_settings.display_alignment,
                    ComputePixelAspectRatio(),
                    (g_settings.display_scaling == DisplayScalingMode::NearestInteger ||
                     g_settings.display_scaling == DisplayScalingMode::BilinearInteger),
                    g_settings.display_fine_crop_mode, g_settings.display_fine_crop_amount, &source_rc, &display_rc,
                    &draw_rc, &crop_amount);

  // convert coordinates to active display region, then to full display region
  const GSVector2 local_pos = window_pos - GSVector2(display_rc.xy());
  GSVector2 scaled_display_pos = local_pos / GSVector2(display_rc.rsize());

  // scale back to internal resolution
  const GSVector2 cropped_video_size = GSVector2(crtc_video_size) - crop_amount.xy() - crop_amount.zw();
  const GSVector2 display_pos = scaled_display_pos * cropped_video_size + crop_amount.xy();

  // TODO: apply rotation matrix

  DEV_LOG("win {} -> local {}, disp {} (size {} frac {})", window_pos, local_pos, display_pos, cropped_video_size,
          display_pos / cropped_video_size);

  return display_pos;
}

bool GPU::ConvertDisplayCoordinatesToBeamTicksAndLines(const GSVector2& display_pos, float x_scale, u32* out_tick,
                                                       u32* out_line)
{
  float display_x = display_pos.x;
  float display_y = display_pos.y;
  if (x_scale != 1.0f)
  {
    const float dw = static_cast<float>(s_locals.crtc_state.display_width);
    float scaled_x = ((display_x / dw) * 2.0f) - 1.0f; // 0..1 -> -1..1
    scaled_x *= x_scale;
    display_x = (((scaled_x + 1.0f) * 0.5f) * dw); // -1..1 -> 0..1
  }

  if (display_x < 0 || static_cast<u32>(display_x) >= s_locals.crtc_state.display_width || display_y < 0 ||
      static_cast<u32>(display_y) >= s_locals.crtc_state.display_height)
  {
    return false;
  }

  const bool double_height =
    s_locals.GPUSTAT.vertical_interlace && (!s_locals.force_progressive_scan || s_locals.GPUSTAT.vertical_resolution);
  *out_line = (static_cast<u32>(display_y) >> BoolToUInt8(double_height)) + s_locals.crtc_state.vertical_visible_start;
  *out_tick = static_cast<u32>(System::ScaleTicksToOverclock(
    static_cast<TickCount>(std::round(display_x * static_cast<float>(s_locals.crtc_state.dot_clock_divider))) +
    s_locals.crtc_state.horizontal_visible_start));
  return true;
}

u64 GPU::GetCRTCBeamSubTicks()
{
  // Fields differ in length, so catch up first, pending ticks could have crossed into the next field.
  SynchronizeCRTC();

  const CRTCState& cs = s_locals.crtc_state;
  const u64 position = cs.current_scanline * GetCRTCLineSubTicks() +
                       u64(cs.current_tick_in_scanline) * CRTC_SUBTICKS_PER_TICK + u64(cs.fractional_ticks) +
                       GetPendingCRTCSubTicks();
  return position % GetCRTCFieldSubTicks();
}

void GPU::GetBeamPosition(u32* out_ticks, u32* out_line)
{
  const u64 line_subticks = GetCRTCLineSubTicks();
  const u64 position = GetCRTCBeamSubTicks();
  *out_line = static_cast<u32>(position / line_subticks);
  *out_ticks = static_cast<u32>((position % line_subticks) / CRTC_SUBTICKS_PER_TICK);
}

TickCount GPU::GetSystemTicksUntilTicksAndLine(u32 ticks, u32 line)
{
  const u64 current_position = GetCRTCBeamSubTicks();
  u64 target_position = line * GetCRTCLineSubTicks() + u64(ticks) * CRTC_SUBTICKS_PER_TICK;
  if (target_position < current_position)
    target_position += GetCRTCFieldSubTicks();

  return CRTCSubTicksToSystemTicks(target_position - current_position);
}

u16 GPU::GetCRTCActiveStartLine()
{
  return s_locals.crtc_state.vertical_display_start;
}

u16 GPU::GetCRTCActiveEndLine()
{
  return s_locals.crtc_state.vertical_display_end;
}

u32 GPU::ReadGPUREAD()
{
  if (s_locals.blitter_state != BlitterState::ReadingVRAM)
    return s_locals.GPUREAD_latch;

  // Read two pixels out of VRAM and combine them.
  u32 value = 0;
  for (u32 i = 0; i < 2; i++)
  {
    // Read with correct wrap-around behavior.
    const u16 read_x = (s_locals.vram_transfer.x + s_locals.vram_transfer.col) % VRAM_WIDTH;
    const u16 read_y = (s_locals.vram_transfer.y + s_locals.vram_transfer.row) & GetAddressableVRAMHeightMask();
    value |= ZeroExtend32(g_vram[read_y * VRAM_WIDTH + read_x]) << (i * 16);

    if (++s_locals.vram_transfer.col == s_locals.vram_transfer.width)
    {
      s_locals.vram_transfer.col = 0;

      if (++s_locals.vram_transfer.row == s_locals.vram_transfer.height)
      {
        // An odd pixel count pads the last word with the next pixel on the same VRAM row.
        if (i == 0)
          value |= ZeroExtend32(g_vram[read_y * VRAM_WIDTH + ((read_x + 1) % VRAM_WIDTH)]) << 16;

        DEBUG_LOG("End of VRAM->CPU transfer");
        s_locals.vram_transfer = {};
        s_locals.blitter_state = BlitterState::Idle;

        // end of transfer, catch up on any commands which were written (unlikely)
        ExecuteCommands();
        break;
      }
    }
  }

  s_locals.GPUREAD_latch = value;
  return value;
}

void GPU::WriteGP1(u32 value)
{
  const u32 command = value >> 24;
  const u32 param = value & UINT32_C(0x00FFFFFF);
  switch (command)
  {
    case static_cast<u8>(GP1Command::ResetGPU):
    {
      DEBUG_LOG("GP1 reset GPU");
      s_locals.command_tick_event.InvokeEarlyNoReschedule();
      SynchronizeCRTC();
      const bool was_in_hblank = s_locals.crtc_state.in_hblank;
      SoftReset();
      ResetCRTCTiming(was_in_hblank);
    }
    break;

    case static_cast<u8>(GP1Command::ClearFIFO):
    {
      DEBUG_LOG("GP1 clear FIFO");
      s_locals.command_tick_event.InvokeEarlyNoReschedule();
      SynchronizeCRTC();

      // flush partial writes
      if (s_locals.blitter_state == BlitterState::WritingVRAM)
        FinishVRAMWrite();

      s_locals.blitter_state = BlitterState::Idle;
      s_locals.command_total_words = 0;
      s_locals.vram_transfer = {};
      s_locals.fifo.Clear();
      s_locals.blit_buffer.clear();
      s_locals.polyline_buffer.clear();
      s_locals.blit_remaining_words = 0;
      s_locals.pending_command_ticks = 0;
      s_locals.dreq_hold_ticks = 0;
      s_locals.command_tick_event.Deactivate();
      UpdateDMARequest();
      UpdateGPUIdle();
    }
    break;

    case static_cast<u8>(GP1Command::AcknowledgeInterrupt):
    {
      DEBUG_LOG("Acknowledge interrupt");
      s_locals.GPUSTAT.interrupt_request = false;
      InterruptController::SetLineState(InterruptController::IRQ::GPU, false);
    }
    break;

    case static_cast<u8>(GP1Command::SetDisplayDisable):
    {
      const bool disable = ConvertToBoolUnchecked(value & 0x01);
      DEBUG_LOG("Display {}", disable ? "disabled" : "enabled");
      SynchronizeCRTC();

      s_locals.GPUSTAT.display_disable = disable;
    }
    break;

    case static_cast<u8>(GP1Command::SetDMADirection):
    {
      DEBUG_LOG("DMA direction <- 0x{:02X}", static_cast<u32>(param));
      if (s_locals.GPUSTAT.dma_direction != static_cast<GPUDMADirection>(param))
      {
        s_locals.GPUSTAT.dma_direction = static_cast<GPUDMADirection>(param);
        UpdateDMARequest();
      }
    }
    break;

    case static_cast<u8>(GP1Command::SetDisplayStartAddress):
    {
      // The upper Y bit is only latched with 2MB VRAM, and masked at use when the upper bank isn't enabled.
      const u32 new_value = param & (s_locals.enable_2mb_vram ? CRTCState::Regs::DISPLAY_ADDRESS_START_MASK_2MB :
                                                                CRTCState::Regs::DISPLAY_ADDRESS_START_MASK);
      DEBUG_LOG("Display address start <- 0x{:08X}", new_value);

      System::IncrementInternalFrameNumber();
      if (s_locals.crtc_state.regs.display_address_start != new_value)
      {
        SynchronizeCRTC();

        // Lines that were already displayed this frame came from the old address.
        if (g_settings.gpu_mid_frame_scanout && !s_locals.crtc_state.in_vblank) [[unlikely]]
          UpdatePartialDisplay();

        s_locals.crtc_state.regs.display_address_start = new_value;
        UpdateCRTCDisplayParameters();
        GPUBackend::PushCommand(GPUBackend::NewBufferSwappedCommand());
      }
    }
    break;

    case static_cast<u8>(GP1Command::SetHorizontalDisplayRange):
    {
      const u32 new_value = param & CRTCState::Regs::HORIZONTAL_DISPLAY_RANGE_MASK;
      DEBUG_LOG("Horizontal display range <- 0x{:08X}", new_value);

      if (s_locals.crtc_state.regs.horizontal_display_range != new_value)
      {
        SynchronizeCRTC();
        s_locals.crtc_state.regs.horizontal_display_range = new_value;
        UpdateCRTCConfig();
      }
    }
    break;

    case static_cast<u8>(GP1Command::SetVerticalDisplayRange):
    {
      const u32 new_value = param & CRTCState::Regs::VERTICAL_DISPLAY_RANGE_MASK;
      DEBUG_LOG("Vertical display range <- 0x{:08X}", new_value);

      if (s_locals.crtc_state.regs.vertical_display_range != new_value)
      {
        SynchronizeCRTC();
        s_locals.crtc_state.regs.vertical_display_range = new_value;
        UpdateCRTCConfig();
      }
    }
    break;

    case static_cast<u8>(GP1Command::SetDisplayMode):
    {
      const GP1SetDisplayMode dm{param};
      GPUSTATReg new_GPUSTAT{s_locals.GPUSTAT.bits};
      new_GPUSTAT.horizontal_resolution_1 = dm.horizontal_resolution_1;
      new_GPUSTAT.vertical_resolution = dm.vertical_resolution;
      new_GPUSTAT.pal_mode = dm.pal_mode;
      new_GPUSTAT.display_area_color_depth_24 = dm.display_area_color_depth;
      new_GPUSTAT.vertical_interlace = dm.vertical_interlace;
      new_GPUSTAT.horizontal_resolution_2 = dm.horizontal_resolution_2;
      new_GPUSTAT.reverse_flag = dm.reverse_flag;
      DEBUG_LOG("Set display mode <- 0x{:08X}", dm.bits);

      if (!s_locals.GPUSTAT.vertical_interlace && dm.vertical_interlace && !s_locals.force_progressive_scan)
      {
        // bit of a hack, technically we should pull the previous frame in, but this may not exist anymore
        ClearDisplay();
      }

      if (s_locals.GPUSTAT.bits != new_GPUSTAT.bits)
      {
        // Have to be careful when setting this because Synchronize() can modify GPUSTAT.
        static constexpr u32 SET_MASK = UINT32_C(0b00000000011111110100000000000000);
        s_locals.command_tick_event.InvokeEarlyNoReschedule();
        SynchronizeCRTC();

        // The next field is chosen in scanline 311 (261 in NTSC), the last line of a short field and the line before
        // the last of a long one. Turning interlace off from there holds that field, before it the field in progress,
        // even though bit 13 has already changed at the start of a short field's last line.
        CRTCState& cs = s_locals.crtc_state;
        if (s_locals.GPUSTAT.vertical_interlace && !dm.vertical_interlace && cs.current_scanline < cs.vertical_total &&
            !cs.frame_end_missed && cs.current_scanline >= (cs.vertical_total + cs.interlaced_field - 2u))
        {
          // It was measured between the start of the line and 45% into it, so take a quarter.
          const bool chosen = (cs.current_scanline > (cs.vertical_total + cs.interlaced_field - 2u) ||
                               cs.current_tick_in_scanline >= static_cast<TickCount>(cs.horizontal_total / 4u));
          s_locals.GPUSTAT.interlaced_field = ConvertToBoolUnchecked(cs.interlaced_field ^ BoolToUInt8(!chosen));
        }

        const bool interlace_on = !s_locals.GPUSTAT.vertical_interlace && dm.vertical_interlace;
        const u16 old_vertical_total = cs.vertical_total;
        s_locals.GPUSTAT.bits = (s_locals.GPUSTAT.bits & ~SET_MASK) | (new_GPUSTAT.bits & SET_MASK);
        UpdateCRTCConfig();

        // A short field's end is decided at the start of its last line, a long field's with the next field, a quarter
        // into the line before. Turning interlace on from there misses it and the counter runs on, unless the 240p
        // frame's end was already decided at the start of its own last line, then it finishes.
        // TODO: A short field's window ends a quarter into the 240p frame's second last line, not at its last line.
        if (interlace_on && !cs.frame_end_missed && cs.current_scanline < old_vertical_total &&
            (old_vertical_total > NTSC_TOTAL_LINES) == (cs.vertical_total > NTSC_TOTAL_LINES))
        {
          const u32 position = cs.current_scanline * 4u + (cs.current_tick_in_scanline * 4u) / cs.horizontal_total;
          const u32 missed_from = (cs.vertical_total + cs.interlaced_field - 2u) * 4u + (cs.interlaced_field ^ 1u);
          if (cs.current_scanline == (old_vertical_total - 1u))
            cs.current_scanline = cs.vertical_total - 1u;
          else if (position >= missed_from)
            cs.frame_end_missed = (cs.current_scanline < cs.vertical_total);
          RescheduleCRTC();
        }
      }
    }
    break;

    case static_cast<u8>(GP1Command::SetVRAMSize):
    {
      // TODO: On 1MB consoles, enabling the upper bank should drop VRAM writes to Y>=512, read FFFFh from there, and
      // make textures from E1h.11 pages disappear, since the second chip select is not connected. We alias instead.
      // The forced 2MB mode keeps the upper bank addressable for software that never sets GP1(09h).0.
      const bool upper_vram_active =
        (ConvertToBoolUnchecked(param & 0x01) || g_settings.gpu_vram_size == GPUVRAMSize::Expanded2MBForced);
      DEBUG_LOG("Upper VRAM addressing <- {}", upper_vram_active ? "allowed" : "ignored");
      if (s_locals.upper_vram_active != upper_vram_active)
      {
        const bool was_addressable = IsUpperVRAMAddressable();
        s_locals.upper_vram_active = upper_vram_active;
        if (IsUpperVRAMAddressable() != was_addressable)
        {
          // Coordinates are masked differently now. VRAM transfers before the next draw need the new height.
          s_locals.drawing_area_changed = true;
          SetClampedDrawingArea();
          PrepareForDraw();
          InvalidateCLUT();
          UpdateCRTCDisplayParameters();
        }
      }
    }
    break;

    default:
    {
      // GP1(10h) ignores command bits 24-27 and 30-31, every other command decodes the full byte,
      // so 40h..FFh are not mirrors of 00h..3Fh (measured on v0 and v2 GPUs).
      if ((command & 0x30u) == 0x10u) [[likely]]
        HandleGetGPUInfoCommand(value);
      else
        DEV_LOG("Unimplemented GP1 command 0x{:02X}", command);
    }
    break;
  }
}

void GPU::HandleGetGPUInfoCommand(u32 value)
{
  const u8 subcommand = Truncate8(value & 0x0F);
  switch (subcommand)
  {
    case 0x00:
    case 0x01:
    case 0x06:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F:
      // leave GPUREAD intact
      break;

    case 0x07: // GPU version (v2)
      s_locals.GPUREAD_latch = 2;
      break;

    case 0x08:
      s_locals.GPUREAD_latch = 0;
      break;

    case 0x02: // Get Texture Window
    {
      s_locals.GPUREAD_latch = s_locals.texture_window_reg;
      DEBUG_LOG("Get texture window => 0x{:08X}", s_locals.GPUREAD_latch);
    }
    break;

    case 0x03: // Get Draw Area Top Left
    {
      s_locals.GPUREAD_latch = (s_locals.drawing_area.left | (s_locals.drawing_area.top << 10));
      DEBUG_LOG("Get drawing area top left: ({}, {}) => 0x{:08X}", s_locals.drawing_area.left,
                s_locals.drawing_area.top, s_locals.GPUREAD_latch);
    }
    break;

    case 0x04: // Get Draw Area Bottom Right
    {
      s_locals.GPUREAD_latch = (s_locals.drawing_area.right | (s_locals.drawing_area.bottom << 10));
      DEBUG_LOG("Get drawing area bottom right: ({}, {}) => 0x{:08X}", s_locals.drawing_area.right,
                s_locals.drawing_area.bottom, s_locals.GPUREAD_latch);
    }
    break;

    case 0x05: // Get Drawing Offset
    {
      s_locals.GPUREAD_latch = (s_locals.drawing_offset.x & 0x7FF) | ((s_locals.drawing_offset.y & 0x7FF) << 11);
      DEBUG_LOG("Get drawing offset: ({}, {}) => 0x{:08X}", s_locals.drawing_offset.x, s_locals.drawing_offset.y,
                s_locals.GPUREAD_latch);
    }
    break;

      DefaultCaseIsUnreachable();
  }
}

void GPU::UpdateCLUTIfNeeded(GPUTextureMode texmode, GPUTexturePaletteReg clut)
{
  if (texmode >= GPUTextureMode::Direct16Bit)
    return;

  // 8-bit draws only reload colors 0-15 if colors 16-255 are still from the same CLUT.
  const bool needs_8bit = (texmode == GPUTextureMode::Palette8Bit && clut.bits != s_locals.current_clut_upper_reg_bits);
  if (needs_8bit || clut.bits != s_locals.current_clut_reg_bits)
  {
    DEBUG_LOG("Reloading CLUT from {},{}, {}", clut.GetXBase(), clut.GetYBase(), needs_8bit ? "8-bit" : "4-bit");
    AddCommandTicks(needs_8bit ? 275 : 25); // Measured on the v2 GPU.
    s_locals.current_clut_reg_bits = clut.bits;
    if (needs_8bit)
      s_locals.current_clut_upper_reg_bits = clut.bits;

    GPUBackendUpdateCLUTCommand* cmd = GPUBackend::NewUpdateCLUTCommand();
    cmd->reg.bits = clut.bits;
    cmd->clut_is_8bit = needs_8bit;
    GPUBackend::PushCommand(cmd);
  }
}

void GPU::InvalidateCLUT()
{
  s_locals.current_clut_reg_bits =
    std::numeric_limits<decltype(s_locals.current_clut_reg_bits)>::max(); // will never match
  s_locals.current_clut_upper_reg_bits = s_locals.current_clut_reg_bits;
}

void GPU::ClearTextureCache()
{
  if (!g_settings.gpu_sw_texture_cache)
    return;

  GPUBackendClearCacheCommand* const cmd = GPUBackend::NewClearCacheCommand();
  cmd->software_only = true;
  GPUBackend::PushCommand(cmd);
}

void GPU::SetClampedDrawingArea()
{
  s_locals.clamped_drawing_area = GetClampedDrawingArea(s_locals.drawing_area, GetAddressableVRAMHeight());
}

GSVector4i GPU::GetClampedDrawingArea(const GPUDrawingArea& drawing_area, u32 vram_height)
{
  if (drawing_area.left > drawing_area.right || drawing_area.top > drawing_area.bottom) [[unlikely]]
    return GSVector4i::zero();

  const u32 right = std::min(drawing_area.right + 1, static_cast<u32>(VRAM_WIDTH));
  const u32 left = std::min(drawing_area.left, std::min(drawing_area.right, VRAM_WIDTH - 1));
  const u32 bottom = std::min(drawing_area.bottom + 1, vram_height);
  const u32 top = std::min(drawing_area.top, std::min(drawing_area.bottom, vram_height - 1));
  return GSVector4i(left, top, right, bottom);
}

void GPU::SetDrawMode(u16 value)
{
  GPUDrawModeReg new_mode_reg{static_cast<u16>(value & GPUDrawModeReg::MASK)};

  // Changing the page flushes the texture cache, even if nothing is drawn from it. So does changing between 4-bit and
  // the other modes, but 8-bit and direct textures can use lines loaded by each other.
  const bool page_changed = (new_mode_reg.texture_page != s_locals.draw_mode_reg.texture_page);
  const bool was_4bit = (s_locals.draw_mode_reg.texture_mode == GPUTextureMode::Palette4Bit);
  const bool is_4bit = (new_mode_reg.texture_mode == GPUTextureMode::Palette4Bit);
  if (page_changed || was_4bit != is_4bit)
    ClearTextureCache();

  s_locals.draw_mode_reg.bits = new_mode_reg.bits;

  // Bits 0..10 are returned in the GPU status register.
  s_locals.GPUSTAT.bits = (s_locals.GPUSTAT.bits & ~(GPUDrawModeReg::GPUSTAT_MASK)) |
                          (ZeroExtend32(new_mode_reg.bits) & GPUDrawModeReg::GPUSTAT_MASK);
  s_locals.GPUSTAT.texture_page_y_base_2 = s_locals.draw_mode_reg.texture_page_y_base_2;
}

GPUTexturePaletteReg GPU::DecodeTexturePalette(u16 value)
{
  return GPUTexturePaletteReg{
    IsUpperVRAMAddressable() ? value : static_cast<u16>(value & ~GPUTexturePaletteReg::UPPER_VRAM_BIT)};
}

void GPU::SetTextureWindow(u32 value)
{
  static constexpr u32 REGISTER_MASK = UINT32_C(0b11111111111111111111);

  value &= REGISTER_MASK;
  if (s_locals.texture_window_reg == value)
    return;

  const u8 mask_x = Truncate8(value & UINT32_C(0x1F));
  const u8 mask_y = Truncate8((value >> 5) & UINT32_C(0x1F));
  const u8 offset_x = Truncate8((value >> 10) & UINT32_C(0x1F));
  const u8 offset_y = Truncate8((value >> 15) & UINT32_C(0x1F));
  DEBUG_LOG("Set texture window {:02X} {:02X} {:02X} {:02X}", mask_x, mask_y, offset_x, offset_y);

  s_locals.texture_window.and_x = ~(mask_x * 8);
  s_locals.texture_window.and_y = ~(mask_y * 8);
  s_locals.texture_window.or_x = (offset_x & mask_x) * 8u;
  s_locals.texture_window.or_y = (offset_y & mask_y) * 8u;
  s_locals.texture_window_reg = value;
}

static bool IntegerScalePreferWidth(float display_width, float display_height, float pixel_aspect_ratio,
                                    float fwindow_width, float fwindow_height)
{
  static constexpr auto get_integer_scale = [](float dwidth, float dheight, float wwidth, float wheight) {
    if ((dwidth / dheight) >= (wwidth / wheight))
      return std::floor(wwidth / dwidth);
    else
      return std::floor(wheight / dheight);
  };

  const float scale_width =
    get_integer_scale(display_width * pixel_aspect_ratio, display_height, fwindow_width, fwindow_height);
  const float scale_height =
    get_integer_scale(display_width, display_height / pixel_aspect_ratio, fwindow_width, fwindow_height);

  return (scale_width >= scale_height);
}

void GPU::CalculateDrawRect(const GSVector2i& window_size, const GSVector2i& video_size,
                            const GSVector4i& video_active_rect, const GSVector4i& source_rect,
                            DisplayRotation rotation, DisplayAlignment alignment, float pixel_aspect_ratio,
                            bool integer_scale, DisplayFineCropMode fine_crop,
                            const std::span<const s16, 4>& fine_crop_amount, GSVector4i* out_source_rect,
                            GSVector4i* out_display_rect, GSVector4i* out_draw_rect, GSVector4* out_crop_amount)
{
  GSVector2 fwindow_size = GSVector2(window_size);
  GSVector2 fvideo_size = GSVector2(video_size);
  GSVector4 fvideo_active_rect = GSVector4(video_active_rect);
  GSVector4 fsource_rect = GSVector4(source_rect);

  // for integer scale, use whichever gets us a greater effective display size
  // this is needed for games like crash where the framebuffer is wide to not lose detail
  if (integer_scale ?
        IntegerScalePreferWidth(fvideo_size.x, fvideo_size.y, pixel_aspect_ratio, fwindow_size.x, fwindow_size.y) :
        (pixel_aspect_ratio >= 1.0f))
  {
    fvideo_size.x *= pixel_aspect_ratio;
    fvideo_active_rect = fvideo_active_rect.blend32<5>(fvideo_active_rect * pixel_aspect_ratio);
  }
  else
  {
    fvideo_size.y /= pixel_aspect_ratio;
    fvideo_active_rect = fvideo_active_rect.blend32<10>(fvideo_active_rect / pixel_aspect_ratio);
  }

  if (fine_crop != DisplayFineCropMode::None)
  {
    GSVector4 crop_amount = GSVector4(GSVector4i::loadl<false>(fine_crop_amount.data()).s16to32());
    switch (fine_crop)
    {
      case DisplayFineCropMode::VideoResolution:
        break;

      case DisplayFineCropMode::InternalResolution:
        crop_amount *= GSVector4::xyxy(fvideo_size / fsource_rect.rsize());
        break;

      case DisplayFineCropMode::WindowResolution:
        crop_amount *= GSVector4::xyxy(fvideo_size / fwindow_size);
        break;

        DefaultCaseIsUnreachable();
    }

    if (out_crop_amount)
      *out_crop_amount = crop_amount;

    // apply crop to padding first
    const GSVector2 crop_padding_left_top = fvideo_active_rect.xy().min(crop_amount.xy());
    const GSVector2 crop_padding_right_bottom = (fvideo_size - fvideo_active_rect.zw()).min(crop_amount.zw());
    fvideo_active_rect = fvideo_active_rect - GSVector4::xyxy(crop_padding_left_top);
    fvideo_size = fvideo_size - crop_padding_left_top - crop_padding_right_bottom;
    crop_amount = crop_amount - GSVector4::xyxy(crop_padding_left_top, crop_padding_right_bottom);

    // Convert using the original active size, before removing any source pixels.
    const GSVector2 video_to_source = fsource_rect.rsize() / fvideo_active_rect.rsize().max(GSVector2::cxpr(1.0f));

    // apply remaining crop to active area
    const GSVector2 crop_size = crop_amount.xy() + crop_amount.zw();
    fvideo_active_rect -= GSVector4::loadh(crop_size);
    fvideo_size -= crop_size;

    // need to take it off the source too
    const GSVector4 source_crop_amount = crop_amount * GSVector4::xyxy(video_to_source);
    const GSVector4 original_source_rect = fsource_rect;
    fsource_rect = (fsource_rect + source_crop_amount).blend32<12>(fsource_rect - source_crop_amount);

    // ensure we haven't cropped everything away
    fvideo_active_rect = fvideo_active_rect.max(fvideo_active_rect.xyxy());
    fvideo_size = fvideo_size.max(GSVector2::cxpr(1.0f));
    fsource_rect = fsource_rect.sat(original_source_rect);
    fsource_rect = fsource_rect.max(fsource_rect.xyxy());
  }

  // swap width/height when rotated, the flipping of padding is taken care of in the shader with the rotation matrix
  if (rotation == DisplayRotation::Rotate90 || rotation == DisplayRotation::Rotate270)
  {
    fvideo_size = fvideo_size.yx();
    fvideo_active_rect = fvideo_active_rect.yxwz();
  }

  // now fit it within the window
  float scale;
  GSVector2 padding;
  if ((fvideo_size.x / fvideo_size.y) >= (fwindow_size.x / fwindow_size.y))
  {
    // align in middle vertically
    scale = fwindow_size.x / fvideo_size.x;
    if (integer_scale)
    {
      // skip integer scaling if we cannot fit in the window at all
      scale = (scale >= 1.0f) ? std::floor(scale) : scale;
      padding.x = std::max<float>((fwindow_size.x - fvideo_size.x * scale) / 2.0f, 0.0f);
    }
    else
    {
      padding.x = 0.0f;
    }

    switch (alignment)
    {
      case DisplayAlignment::RightOrBottom:
        padding.y = std::max<float>(fwindow_size.y - (fvideo_size.y * scale), 0.0f);
        break;

      case DisplayAlignment::Center:
        padding.y = std::max<float>((fwindow_size.y - (fvideo_size.y * scale)) / 2.0f, 0.0f);
        break;

      case DisplayAlignment::LeftOrTop:
      default:
        padding.y = 0.0f;
        break;
    }
  }
  else
  {
    // align in middle horizontally
    scale = fwindow_size.y / fvideo_size.y;
    if (integer_scale)
    {
      // skip integer scaling if we cannot fit in the window at all
      scale = (scale >= 1.0f) ? std::floor(scale) : scale;
      padding.y = std::max<float>((fwindow_size.y - (fvideo_size.y * scale)) / 2.0f, 0.0f);
    }
    else
    {
      padding.y = 0.0f;
    }

    switch (alignment)
    {
      case DisplayAlignment::RightOrBottom:
        padding.x = std::max<float>(fwindow_size.x - (fvideo_size.x * scale), 0.0f);
        break;

      case DisplayAlignment::Center:
        padding.x = std::max<float>((fwindow_size.x - (fvideo_size.x * scale)) / 2.0f, 0.0f);
        break;

      case DisplayAlignment::LeftOrTop:
      default:
        padding.x = 0.0f;
        break;
    }
  }

  const GSVector4 padding4 = GSVector4::xyxy(padding);
  fvideo_size *= scale;
  fvideo_active_rect *= scale;
  *out_source_rect = GSVector4i(fsource_rect);
  *out_draw_rect = GSVector4i(fvideo_active_rect + padding4);
  *out_display_rect = GSVector4i(GSVector4::loadh(fvideo_size) + padding4);
}

u32 GPU::GetVRAMHeight()
{
  return s_locals.enable_2mb_vram ? VRAM_2MB_HEIGHT : VRAM_1MB_HEIGHT;
}

bool GPU::Is2MBVRAMEnabled()
{
  return s_locals.enable_2mb_vram;
}

void GPU::Set2MBVRAM(bool enabled)
{
  if (s_locals.enable_2mb_vram == enabled)
    return;

  INFO_LOG("Switching to {} MB VRAM.", enabled ? 2 : 1);
  s_locals.enable_2mb_vram = enabled;

  // The backend's VRAM size is fixed, so it has to be recreated. This also clears memory save states.
  // Callers (reset/state load) are responsible for the registers, drawing area and CLUT.
  System::RecreateGPU(VideoThread::GetRequestedRenderer().value_or(g_settings.gpu_renderer), enabled);
}

void GPU::ReadVRAM(u16 x, u16 y, u16 width, u16 height)
{
  // If we're using the software renderer, we only need to sync the thread.
  // If stats are enabled, still send the packet to update the read counter.
  if ((!GPUBackend::IsUsingHardwareBackend() || g_settings.gpu_use_software_renderer_for_readbacks) &&
      !g_settings.display_show_gpu_stats)
  {
    VideoThread::SyncThread(true);
    return;
  }

  GPUBackendReadVRAMCommand* cmd = GPUBackend::NewReadVRAMCommand();
  cmd->x = x;
  cmd->y = y;
  cmd->width = width;
  cmd->height = height;
  GPUBackend::PushCommandAndSync(cmd, true);
}

void GPU::UpdateVRAM(u16 x, u16 y, u16 width, u16 height, const void* data, bool set_mask, bool check_mask)
{
  if (g_settings.display_24bit_deblocking)
  {
    const GSVector4i rect(x, y, x + width, y + height);
    for (Locals::FMVUpload& upload : s_locals.fmv_uploads)
    {
      if (upload.rect.rintersects(rect))
        upload = {};
    }

    // FMVs are uploaded in strips which are one macroblock wide.
    if (width == 24 && (height % 16) == 0 && s_locals.GPUSTAT.display_area_color_depth_24 && MDEC::IsActive())
    {
      // Don't merge with an adjacent framebuffer. Uses the uncropped width, since games upload the cropped columns too.
      const s32 max_width = (2560 / s_locals.crtc_state.dot_clock_divider) * 3 / 2;
      Locals::FMVUpload& last = s_locals.fmv_uploads[0];
      if (last.rect.right == rect.left && last.rect.top == rect.top && last.rect.bottom == rect.bottom &&
          last.rect.width() < max_width)
      {
        last.rect.right = rect.right;
      }
      else
      {
        const auto [luma_step, chroma_step] = MDEC::GetQuantizationSteps();
        if (last.luma_step != 0)
          s_locals.fmv_uploads[1] = last;
        last = {rect, luma_step, chroma_step};
      }
    }
  }

  const u32 num_words = width * height;
  GPUBackendUpdateVRAMCommand* cmd = GPUBackend::NewUpdateVRAMCommand(num_words);
  cmd->x = x;
  cmd->y = y;
  cmd->width = width;
  cmd->height = height;
  cmd->set_mask_while_drawing = set_mask;
  cmd->check_mask_before_draw = check_mask;
  std::memcpy(cmd->data, data, num_words * sizeof(u16));
  GPUBackend::PushCommand(cmd);
}

void GPU::ClearDisplay()
{
  GPUBackend::PushCommand(GPUBackend::NewClearDisplayCommand());
}

void GPU::FillUpdateDisplayCommand(GPUBackendUpdateDisplayCommand* cmd)
{
  const bool interlaced = IsInterlacedDisplayEnabled();
  const u8 interlaced_field = s_locals.crtc_state.interlaced_field;
  const bool line_skip = (interlaced && s_locals.GPUSTAT.vertical_resolution);

  cmd->display_width = s_locals.crtc_state.display_width;
  cmd->display_height = s_locals.crtc_state.display_height;
  cmd->display_origin_left = s_locals.crtc_state.display_origin_left;
  cmd->display_origin_top = s_locals.crtc_state.display_origin_top;
  cmd->display_vram_left = s_locals.crtc_state.display_vram_left;
  cmd->display_vram_top = s_locals.crtc_state.display_vram_top;
  cmd->display_vram_width = s_locals.crtc_state.display_vram_width;
  cmd->display_vram_height = s_locals.crtc_state.display_vram_height >> BoolToUInt8(interlaced);
  cmd->X = s_locals.crtc_state.regs.X;
  cmd->scanout_start_row = std::min(s_locals.crtc_state.scanout_start_row, cmd->display_vram_height);
  cmd->scanout_end_row = cmd->display_vram_height;
  cmd->interlaced_display_enabled = interlaced;
  cmd->interlaced_display_field = ConvertToBoolUnchecked(interlaced_field);
  cmd->interlaced_display_interleaved = line_skip;
  cmd->interleaved_480i_mode = s_locals.GPUSTAT.InInterleaved480iMode();
  cmd->display_24bit = s_locals.GPUSTAT.display_area_color_depth_24;
  cmd->fmv_luma_step = 0;

  if (g_settings.display_24bit_deblocking && cmd->display_24bit && !line_skip)
  {
    const s32 skip_x = (cmd->display_vram_left - cmd->X) & VRAM_WIDTH_MASK;
    for (const Locals::FMVUpload& upload : s_locals.fmv_uploads)
    {
      // Every three halfwords store two pixels. Ignore scanouts which start part-way through a pair.
      const s32 offset_x = upload.rect.left - cmd->X;
      const s32 left = offset_x / 3 * 2 - skip_x;
      const s32 top = upload.rect.top - cmd->display_vram_top;
      const s32 right = left + upload.rect.width() / 3 * 2;
      const s32 bottom = top + upload.rect.height();
      if (upload.luma_step == 0 || (offset_x % 3) != 0 || left >= cmd->display_vram_width || right <= 0 ||
          top >= cmd->display_vram_height || bottom <= 0)
      {
        continue;
      }

      cmd->fmv_left = static_cast<s16>(left);
      cmd->fmv_top = static_cast<s16>(top);
      cmd->fmv_right = static_cast<s16>(right);
      cmd->fmv_bottom = static_cast<s16>(bottom);
      cmd->fmv_luma_step = upload.luma_step;
      cmd->fmv_chroma_step = upload.chroma_step;
      break;
    }
  }

  cmd->display_disabled = IsDisplayDisabled();
  cmd->partial_scanout = false;
  cmd->display_pixel_aspect_ratio = ComputePixelAspectRatio();
}

void GPU::UpdateDisplay(bool submit_frame)
{
  // NOTE: Must be split out, since this can push commands itself (e.g. media capture).
  GPUBackendFramePresentationParameters frame;
  submit_frame = (submit_frame && System::GetFramePresentationParameters(&frame));

  GPUBackendUpdateDisplayCommand* cmd = GPUBackend::NewUpdateDisplayCommand();
  cmd->gpu_busy_pct =
    (g_settings.display_show_gpu_stats || ImGuiManager::IsGPUDebugWindowVisible(g_settings.debug_window_visibility)) ?
      UpdateOrGetGPUBusyPct() :
      0;
  if (!g_settings.gpu_show_vram) [[likely]]
  {
    FillUpdateDisplayCommand(cmd);
  }
  else
  {
    const u16 vram_height = Truncate16(GetVRAMHeight());
    cmd->display_width = VRAM_WIDTH;
    cmd->display_height = vram_height;
    cmd->display_origin_left = 0;
    cmd->display_origin_top = 0;
    cmd->display_vram_left = 0;
    cmd->display_vram_top = 0;
    cmd->display_vram_width = VRAM_WIDTH;
    cmd->display_vram_height = vram_height;
    cmd->X = 0;
    cmd->scanout_start_row = 0;
    cmd->scanout_end_row = vram_height;
    cmd->interlaced_display_enabled = false;
    cmd->interlaced_display_field = false;
    cmd->interlaced_display_interleaved = false;
    cmd->interleaved_480i_mode = false;
    cmd->display_24bit = false;
    cmd->display_disabled = false;
    cmd->partial_scanout = false;
    cmd->display_pixel_aspect_ratio = 1.0f;
  }

  // Next frame starts from the top.
  s_locals.crtc_state.scanout_start_row = 0;

  if ((cmd->submit_frame = submit_frame))
  {
    std::memcpy(&cmd->frame, &frame, sizeof(frame));

    const bool drain_one = cmd->frame.present_frame && GPUBackend::BeginQueueFrame();
    VideoThread::PushCommandAndWakeThread(cmd);
    if (drain_one)
      GPUBackend::WaitForOneQueuedFrame();
  }
  else
  {
    VideoThread::PushCommand(cmd);
  }
}

void GPU::UpdatePartialDisplay()
{
  CRTCState& cs = s_locals.crtc_state;

  // GPU dumps don't record the beam position, so the split would be in the wrong place.
  if (IsDisplayDisabled() || g_settings.gpu_show_vram || System::IsReplayingGPUDump())
    return;

  // The address is read at the start of each line, so the current line uses the new address if it hasn't started yet.
  // Rows of the display area that the beam has passed are scanned out now, the remainder is sent at vblank.
  const u32 line = cs.current_scanline + BoolToUInt32(cs.current_tick_in_scanline >= cs.horizontal_display_start);
  const u32 first_line = std::max(cs.vertical_display_start, cs.vertical_visible_start);
  const u8 row_shift = BoolToUInt8(s_locals.force_progressive_scan && s_locals.GPUSTAT.InInterleaved480iMode());
  const u32 height = cs.display_vram_height >> BoolToUInt8(IsInterlacedDisplayEnabled());
  const u32 end_row = std::min((line > first_line) ? ((line - first_line) << row_shift) : 0u, height);
  if (end_row <= cs.scanout_start_row)
    return;

  DEV_LOG("Partial scanout of rows {}-{} at line {}", cs.scanout_start_row, end_row, cs.current_scanline);

  GPUBackendUpdateDisplayCommand* cmd = GPUBackend::NewUpdateDisplayCommand();
  FillUpdateDisplayCommand(cmd);
  cmd->scanout_end_row = Truncate16(end_row);
  cmd->gpu_busy_pct = s_locals.last_gpu_busy_pct;
  cmd->submit_frame = false;
  cmd->partial_scanout = true;
  VideoThread::PushCommand(cmd);

  cs.scanout_start_row = Truncate16(end_row);
}

void GPU::QueuePresentCurrentFrame()
{
  DebugAssert(g_settings.IsRunaheadEnabled());

  // NOTE: Must be split out, since this can push commands itself (e.g. media capture).
  GPUBackendFramePresentationParameters frame;
  const bool submit_frame = System::GetFramePresentationParameters(&frame);
  if (!submit_frame)
    return;

  // Submit can be skipped if it's a dupe frame and we're not dumping frames.
  GPUBackendSubmitFrameCommand* cmd = GPUBackend::NewSubmitFrameCommand();
  std::memcpy(&cmd->frame, &frame, sizeof(frame));

  const bool drain_one = cmd->frame.present_frame && GPUBackend::BeginQueueFrame();
  VideoThread::PushCommandAndWakeThread(cmd);
  if (drain_one)
    GPUBackend::WaitForOneQueuedFrame();
}

u8 GPU::CalculateAutomaticResolutionScale()
{
  // Auto scaling.
  // When the system is starting and all borders crop is enabled, the registers are zero, and
  // display_height therefore is also zero. Keep the existing resolution until it updates.
  u32 scale = 1;
  const WindowInfo& main_window_info = VideoThread::GetRenderWindowInfo();
  const GSVector2i crtc_video_size = GetCRTCVideoSize();
  if (!main_window_info.IsSurfaceless() && !crtc_video_size.eq(GSVector2i::zero()))
  {
    GSVector4i vram_active_rect, vram_source_rect;
    if (s_locals.crtc_state.display_vram_width > 0 && s_locals.crtc_state.display_vram_height > 0)
    {
      vram_active_rect = GetCRTCVideoActiveRect();
      vram_source_rect = GetCRTCVRAMSourceRect();
    }
    else
    {
      // No video yet -> assume full screen.
      vram_active_rect = vram_source_rect = GSVector4i::loadh(crtc_video_size);
    }

    GSVector4i source_rect, display_rect, draw_rect;
    CalculateDrawRect(GSVector2i(main_window_info.surface_width, main_window_info.surface_height), crtc_video_size,
                      vram_active_rect, vram_source_rect, g_settings.display_rotation, g_settings.display_alignment,
                      g_settings.gpu_show_vram ? 1.0f : ComputePixelAspectRatio(),
                      g_settings.IsUsingIntegerDisplayScaling(false), g_settings.display_fine_crop_mode,
                      g_settings.display_fine_crop_amount, &source_rect, &display_rect, &draw_rect);

    // We use the draw rect to determine scaling. This way we match the resolution as best we can, regardless of the
    // anamorphic aspect ratio.
    const GSVector2i draw_size = draw_rect.rsize();
    const GSVector2i vram_size = vram_source_rect.rsize();
    scale = GSVector2i((GSVector2(draw_size) / GSVector2(vram_size)).ceil()).maxv_s32();
    scale = std::min<u32>(scale, std::numeric_limits<decltype(g_settings.gpu_resolution_scale)>::max());
    VERBOSE_LOG("Draw Size = {}, VRAM Size = {}, Preferred Scale = {}", draw_size, vram_size, scale);
  }

  return Truncate8(scale);
}

bool GPU::DumpVRAMToFile(std::string path, Error* error)
{
  const u32 vram_height = GetVRAMHeight();
  ReadVRAM(0, 0, VRAM_WIDTH, Truncate16(vram_height));

  const std::string_view extension = Path::GetExtension(path);
  if (StringUtil::EqualNoCase(extension, "png"))
  {
    return DumpVRAMToFile(std::move(path), VRAM_WIDTH, vram_height, sizeof(u16) * VRAM_WIDTH, g_vram, true, error);
  }
  else if (StringUtil::EqualNoCase(extension, "bin"))
  {
    return FileSystem::WriteAtomicRenamedFile(std::move(path), g_vram, VRAM_WIDTH * vram_height * sizeof(u16), error);
  }
  else
  {
    Error::SetStringFmt(error, "Unknown extension: '{}'", extension);
    return false;
  }
}

bool GPU::DumpVRAMToFile(std::string path, u32 width, u32 height, u32 stride, const void* buffer, bool remove_alpha,
                         Error* error /* = nullptr */)
{
  Image image(width, height, ImageFormat::RGBA8);

  const char* ptr_in = static_cast<const char*>(buffer);
  for (u32 row = 0; row < height; row++)
  {
    const char* row_ptr_in = ptr_in;
    u8* ptr_out = image.GetRowPixels(row);

    for (u32 col = 0; col < width; col++)
    {
      u16 src_col;
      std::memcpy(&src_col, row_ptr_in, sizeof(u16));
      row_ptr_in += sizeof(u16);

      const u32 pixel32 = VRAMRGBA5551ToRGBA8888(remove_alpha ? (src_col | u16(0x8000)) : src_col);
      std::memcpy(ptr_out, &pixel32, sizeof(pixel32));
      ptr_out += sizeof(pixel32);
    }

    ptr_in += stride;
  }

  return image.SaveToFile(path.c_str(), Image::DEFAULT_SAVE_QUALITY, error);
}

static constexpr u32 ReplaceZero(u32 value, u32 value_for_zero)
{
  return value == 0 ? value_for_zero : value;
}

ALWAYS_INLINE u32 GPU::FifoPop()
{
  // Avoid the memcpy() call in debug builds.
  u32 ret;
#ifdef _DEBUG
  std::memcpy(&ret, &s_locals.fifo.Peek(), sizeof(u32));
#else
  ret = Truncate32(s_locals.fifo.Peek());
#endif
  s_locals.fifo.RemoveOne();
  return ret;
}

ALWAYS_INLINE u32 GPU::FifoPeek()
{
  u32 ret;
#ifdef _DEBUG
  std::memcpy(&ret, &s_locals.fifo.Peek(), sizeof(u32));
#else
  ret = Truncate32(s_locals.fifo.Peek());
#endif
  return ret;
}

ALWAYS_INLINE u32 GPU::FifoPeek(u32 i)
{
  u32 ret;
#ifdef _DEBUG
  std::memcpy(&ret, &s_locals.fifo.Peek(i), sizeof(u32));
#else
  ret = Truncate32(s_locals.fifo.Peek(i));
#endif
  return ret;
}

void GPU::ExecuteCommands()
{
  const bool was_executing_from_event = std::exchange(s_locals.executing_commands, true);

  TryExecuteCommands();
  UpdateDMARequest();
  UpdateGPUIdle();

  s_locals.executing_commands = was_executing_from_event;
  if (!was_executing_from_event)
    UpdateCommandTickEvent();
}

void GPU::TryExecuteCommands()
{
  while (s_locals.pending_command_ticks <= s_locals.max_run_ahead && !s_locals.fifo.IsEmpty())
  {
    switch (s_locals.blitter_state)
    {
      case BlitterState::Idle:
      {
        const GP0Command& command = s_GP0_command_table[FifoPeek(0) >> 24];
        if (s_locals.fifo.GetSize() < command.num_words)
        {
          s_locals.command_total_words = command.num_words;
          return;
        }

        command.handler();
        continue;
      }

      case BlitterState::WritingVRAM:
      {
        // TODO: Write complete rows as they arrive, keeping only the unfinished row buffered on v2 GPUs.
        DebugAssert(s_locals.blit_remaining_words > 0);
        const u32 words_to_copy = std::min(s_locals.blit_remaining_words, s_locals.fifo.GetSize());
        s_locals.blit_buffer.reserve(s_locals.blit_buffer.size() + words_to_copy);
        for (u32 i = 0; i < words_to_copy; i++)
          s_locals.blit_buffer.push_back(FifoPop());
        s_locals.blit_remaining_words -= words_to_copy;

        DEBUG_LOG("VRAM write burst of {} words, {} words remaining", words_to_copy, s_locals.blit_remaining_words);
        if (s_locals.blit_remaining_words == 0)
          FinishVRAMWrite();

        continue;
      }

      case BlitterState::ReadingVRAM:
      {
        return;
      }
      break;

      case BlitterState::DrawingPolyLine:
      {
        const u32 words_per_vertex = s_locals.render_command.shading_enable ? 2 : 1;
        u32 terminator_index =
          s_locals.render_command.shading_enable ? ((static_cast<u32>(s_locals.polyline_buffer.size()) & 1u) ^ 1u) : 0u;
        for (; terminator_index < s_locals.fifo.GetSize(); terminator_index += words_per_vertex)
        {
          // polyline must have at least two vertices, and the terminator is (word & 0xf000f000) == 0x50005000.
          // terminator is on the first word for the vertex
          if ((FifoPeek(terminator_index) & UINT32_C(0xF000F000)) == UINT32_C(0x50005000))
            break;
        }

        // TODO: get rid of this whole thing. polyline draws should consume ticks, and be drawn immediately and not
        // buffered there's some really trivial size checks here to avoid buggy MIPS code from overflowing the buffer.
        const bool found_terminator = (terminator_index < s_locals.fifo.GetSize());
        const u32 words_to_copy = std::min(terminator_index, s_locals.fifo.GetSize());
        if (words_to_copy > 0)
        {
          s_locals.polyline_buffer.reserve(
            std::min(s_locals.polyline_buffer.size() + words_to_copy, MAX_POLYLINE_BUFFER_SIZE));

          u32 i;
          for (i = 0; i < words_to_copy && s_locals.polyline_buffer.size() < MAX_POLYLINE_BUFFER_SIZE; i++)
            s_locals.polyline_buffer.push_back(s_locals.fifo.Pop());
          if (i < words_to_copy) [[unlikely]]
          {
            ERROR_LOG("Polyline buffer overflow by {} words", words_to_copy - i);
            s_locals.fifo.Remove(words_to_copy - i);
          }
        }

        DEBUG_LOG("Added {} words to polyline", words_to_copy);
        if (found_terminator)
        {
          // drop terminator
          s_locals.fifo.RemoveOne();
          DEBUG_LOG("Drawing poly-line with {} vertices", GetPolyLineVertexCount());
          FinishPolyline();
          s_locals.polyline_buffer.clear();
          EndCommand();
          continue;
        }
      }
      break;
    }
  }
}

void GPU::HandleFIFOOverflow()
{
  // While drawing, the GPU holds the start of the next command outside of the FIFO. How much depends on the command,
  // only those measured on hardware are handled here.
  const u32 command = FifoPeek(0) >> 24;
  const u32 command_type = command & 0xFCu;
  const u32 command_words = s_GP0_command_table[command].num_words;
  u32 held_words;
  if (command_type == 0x40)
    held_words = 3;
  else if (command == 0x02 || command_type == 0x60 || command_type == 0x68)
    held_words = 2;
  else if (command == 0xE2 || command_type == 0x20 || command_type == 0x28 || command_type == 0x50)
    held_words = 1;
  else
    return;

  const u32 sent_words = s_locals.fifo.GetSize() - held_words;
  if (sent_words <= FIFO_SIZE)
    return;

  // The FIFO is a ring, new words replace the oldest without moving the read position. The word count is 5 bits, so it
  // wraps at 32, and with more than 16 words counted, some are executed twice.
  u32 count = sent_words % 32;
  if ((held_words + count) < command_words)
  {
    // Quads would wait with the DMA request off, so leave them alone.
    if (command_type == 0x28)
    {
      WARNING_LOG("Ignoring GPU FIFO overflow via DMA, command=0x{:02X}, {} words sent, {} counted", command, sent_words,
                  count);
      return;
    }

    // Triangles and lines don't wait for the count, and it wraps below zero. Fills and rectangles take the next word
    // sent as their size.
    if (command_type == 0x20 || command_type == 0x50)
      count += 32;
  }

  WARNING_LOG("GPU FIFO overflow via DMA, command=0x{:02X}, {} words sent, {} counted", command, sent_words, count);

  // Move the held words behind the others, so that they're first once those are removed.
  for (u32 i = 0; i < held_words; i++)
    s_locals.fifo.Push(s_locals.fifo.Pop());

  std::array<u64, FIFO_SIZE> ring;
  for (u32 i = 0; i < sent_words; i++)
    ring[i % FIFO_SIZE] = s_locals.fifo.Pop();
  for (u32 i = 0; i < count; i++)
    s_locals.fifo.Push(ring[i % FIFO_SIZE]);

  // Can be empty enough for the next block now.
  UpdateDMARequest();
}

void GPU::EndCommand()
{
  s_locals.blitter_state = BlitterState::Idle;
  s_locals.command_total_words = 0;
}

void GPU::HandleUnknownGP0Command()
{
  const u32 command = FifoPeek() >> 24;
  ERROR_LOG("Unimplemented GP0 command 0x{:02X}", command);

  SmallString dump;
  for (u32 i = 0; i < s_locals.fifo.GetSize(); i++)
    dump.append_format("{}{:08X}", (i > 0) ? " " : "", FifoPeek(i));
  ERROR_LOG("FIFO: {}", dump);

  s_locals.fifo.RemoveOne();
  EndCommand();
}

void GPU::HandleNOPCommand()
{
  s_locals.fifo.RemoveOne();
  EndCommand();
}

void GPU::HandleClearCacheCommand()
{
  DEBUG_LOG("GP0 clear cache");
  InvalidateCLUT();

  GPUBackendClearCacheCommand* const cmd = GPUBackend::NewClearCacheCommand();
  cmd->software_only = false;
  GPUBackend::PushCommand(cmd);

  s_locals.fifo.RemoveOne();
  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleInterruptRequestCommand()
{
  DEBUG_LOG("GP0 interrupt request");

  s_locals.GPUSTAT.interrupt_request = true;
  InterruptController::SetLineState(InterruptController::IRQ::GPU, true);

  s_locals.fifo.RemoveOne();
  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleSetDrawModeCommand()
{
  const u32 param = FifoPop() & 0x00FFFFFFu;
  DEBUG_LOG("Set draw mode {:08X}", param);
  SetDrawMode(Truncate16(param));
  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleSetTextureWindowCommand()
{
  const u32 param = FifoPop() & 0x00FFFFFFu;
  SetTextureWindow(param);
  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleSetDrawingAreaTopLeftCommand()
{
  const u32 param = FifoPop() & 0x00FFFFFFu;
  const u32 left = param & DRAWING_AREA_COORD_MASK;
  const u32 top = (param >> 10) & DRAWING_AREA_COORD_MASK;
  DEBUG_LOG("Set drawing area top-left: ({}, {})", left, top);
  if (s_locals.drawing_area.left != left || s_locals.drawing_area.top != top)
  {
    s_locals.drawing_area.left = left;
    s_locals.drawing_area.top = top;
    s_locals.drawing_area_changed = true;
    SetClampedDrawingArea();
  }

  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleSetDrawingAreaBottomRightCommand()
{
  const u32 param = FifoPop() & 0x00FFFFFFu;

  const u32 right = param & DRAWING_AREA_COORD_MASK;
  const u32 bottom = (param >> 10) & DRAWING_AREA_COORD_MASK;
  DEBUG_LOG("Set drawing area bottom-right: ({}, {})", right, bottom);
  if (s_locals.drawing_area.right != right || s_locals.drawing_area.bottom != bottom)
  {
    s_locals.drawing_area.right = right;
    s_locals.drawing_area.bottom = bottom;
    s_locals.drawing_area_changed = true;
    SetClampedDrawingArea();
  }

  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleSetDrawingOffsetCommand()
{
  const u32 param = FifoPop() & 0x00FFFFFFu;
  const s32 x = SignExtendN<11, s32>(param & 0x7FFu);
  const s32 y = SignExtendN<11, s32>((param >> 11) & 0x7FFu);
  DEBUG_LOG("Set drawing offset ({}, {})", x, y);
  if (s_locals.drawing_offset.x != x || s_locals.drawing_offset.y != y)
  {
    s_locals.drawing_offset.x = x;
    s_locals.drawing_offset.y = y;
  }

  AddCommandTicks(1);
  EndCommand();
}

void GPU::HandleSetMaskBitCommand()
{
  const u32 param = FifoPop() & 0x00FFFFFFu;

  constexpr u32 gpustat_mask = (1 << 11) | (1 << 12);
  const u32 gpustat_bits = (param & 0x03) << 11;
  s_locals.GPUSTAT.bits = (s_locals.GPUSTAT.bits & ~gpustat_mask) | gpustat_bits;
  DEBUG_LOG("Set mask bit {} {}", BoolToUInt32(s_locals.GPUSTAT.set_mask_while_drawing),
            BoolToUInt32(s_locals.GPUSTAT.check_mask_before_draw));

  AddCommandTicks(1);
  EndCommand();
}

void GPU::PrepareForDraw()
{
  if (s_locals.drawing_area_changed)
  {
    s_locals.drawing_area_changed = false;
    GPUBackendSetDrawingAreaCommand* cmd = GPUBackend::NewSetDrawingAreaCommand();
    cmd->new_area = s_locals.drawing_area;
    cmd->vram_height = static_cast<u16>(GetAddressableVRAMHeight());
    GPUBackend::PushCommand(cmd);
  }
}

template<GPUPrimitive primitive>
ALWAYS_INLINE_RELEASE void GPU::FillDrawCommand(GPUBackendDrawCommand* RESTRICT cmd, GPURenderCommand rc)
{
  cmd->interlaced_rendering = IsInterlacedRenderingEnabled();
  cmd->active_line_lsb = ConvertToBoolUnchecked(s_locals.crtc_state.active_line_lsb);
  cmd->check_mask_before_draw = s_locals.GPUSTAT.check_mask_before_draw;
  cmd->set_mask_while_drawing = s_locals.GPUSTAT.set_mask_while_drawing;
  const bool texture_enable = (primitive != GPUPrimitive::Line && rc.texture_enable && s_locals.texture_enable_mask);
  const bool raw_texture_enable = (texture_enable && (rc.raw_texture_enable || s_locals.force_raw_texture));
  cmd->texture_enable = texture_enable;
  cmd->raw_texture_enable = raw_texture_enable;
  cmd->transparency_enable = rc.transparency_enable;
  const bool shading_enable = rc.shading_enable;
  cmd->shading_enable = shading_enable;
  cmd->quad_polygon = rc.quad_polygon;

  // Dithering is always enabled for lines, always disabled for sprites, and follows the dither enable bit for polygons.
  // Relying on inlining to do the heavy lifting here.
  const bool dither_enable = s_locals.draw_mode_reg.dither_enable;
  if constexpr (primitive == GPUPrimitive::Line)
    cmd->dither_enable = dither_enable;
  else if constexpr (primitive == GPUPrimitive::Rectangle)
    cmd->dither_enable = false;
  else
    cmd->dither_enable = (dither_enable && (shading_enable || (texture_enable && !raw_texture_enable)));

  // The upper bank bit of the texture page is ignored unless 2MB VRAM is present and enabled.
  cmd->draw_mode.bits =
    IsUpperVRAMAddressable() ? s_locals.draw_mode_reg.bits : (s_locals.draw_mode_reg.bits & ~(1u << 11));
  cmd->window = s_locals.texture_window;
}

ALWAYS_INLINE u32 GPU::GetPolyLineVertexCount()
{
  return (static_cast<u32>(s_locals.polyline_buffer.size()) + BoolToUInt32(s_locals.render_command.shading_enable)) >>
         BoolToUInt8(s_locals.render_command.shading_enable);
}

ALWAYS_INLINE_RELEASE bool GPU::IsPolygonTooLarge(const GSVector4i& rect)
{
  return (rect.rsize().gt32(GSVector2i::cxpr(MAX_PRIMITIVE_WIDTH, MAX_PRIMITIVE_HEIGHT)).anytrue() &&
          !s_locals.draw_oversized_polygons);
}

ALWAYS_INLINE_RELEASE void GPU::AddDrawTriangleTicks(GSVector2i v1, GSVector2i v2, GSVector2i v3, bool shaded,
                                                     bool textured, bool semitransparent)
{
  // This will not produce the correct results for triangles which are partially outside the clip area.
  // However, usually it'll undershoot not overshoot. If we wanted to make this more accurate, we'd need to intersect
  // the edges with the clip rectangle.
  // TODO: Coordinates are exclusive, so off by one here...
  const GSVector2i clamp_min = GSVector2i::load<true>(&s_locals.clamped_drawing_area.x);
  const GSVector2i clamp_max = GSVector2i::load<true>(&s_locals.clamped_drawing_area.z);
  v1 = v1.sat_s32(clamp_min, clamp_max);
  v2 = v2.sat_s32(clamp_min, clamp_max);
  v3 = v3.sat_s32(clamp_min, clamp_max);

  TickCount pixels = std::abs((v1.x * v2.y + v2.x * v3.y + v3.x * v1.y - v1.x * v3.y - v2.x * v1.y - v3.x * v2.y) / 2);
  TickCount rows = std::max({v1.y, v2.y, v3.y}) - std::min({v1.y, v2.y, v3.y});
  if (s_locals.GPUSTAT.SkipDrawingToActiveField())
  {
    pixels /= 2;
    rows /= 2;
  }

  // Measured v2 GPU costs, assuming textures are cached. Pixel costs are in quarter cycles: flat pixels are drawn two
  // per clock, or 0.75 cycles when semi-transparent, and shaded or textured pixels take a cycle.
  const bool semi = (semitransparent || s_locals.GPUSTAT.check_mask_before_draw);
  const bool flat = !shaded && !textured;
  const TickCount pixel_quarters = flat ? (semi ? 3 : 2) : 4;
  const TickCount row_ticks = 2 + (semi ? (flat ? 3 : 1) : 0);
  AddCommandTicks((pixels * pixel_quarters + 3) / 4 + rows * row_ticks);
}

TickCount GPU::GetQuadTextureCacheTicks(GSVector2i v0, GSVector2i v1, GSVector2i v2, GSVector2i v3, u16 t0, u16 t1,
                                        u16 t2, u16 t3, bool semitransparent)
{
  // Only sprites are modelled: axis-aligned quads whose texture coordinates follow the screen axes, flips and scaling
  // allowed. Either edge 0-1 is horizontal and 0-2 vertical, or the other way around.
  GSVector2i vx, vy;
  u16 tx, ty;
  if (v0.y == v1.y && v2.y == v3.y && v0.x == v2.x && v1.x == v3.x)
  {
    vx = v1, tx = t1;
    vy = v2, ty = t2;
  }
  else if (v0.x == v1.x && v2.x == v3.x && v0.y == v2.y && v1.y == v3.y)
  {
    vx = v2, tx = t2;
    vy = v1, ty = t1;
  }
  else
  {
    return 0;
  }
  if (((t0 ^ tx) & 0xFF00u) != 0 || ((t0 ^ ty) & 0x00FFu) != 0 || t3 != ((tx & 0x00FFu) | (ty & 0xFF00u)))
    return 0;

  const s32 dx = vx.x - v0.x, dy = vy.y - v0.y;
  const GSVector4i rect = s_locals.clamped_drawing_area.rintersect(GSVector4i::xyxy(v0.min_s32(v3), v0.max_s32(v3)));
  if (dx == 0 || dy == 0 || rect.rempty())
    return 0;

  // The 2KB cache has 256 direct-mapped entries of 8 bytes, which hold 16, 8 or 4 texels. They are arranged as
  // blocks of 4x64 entries (64x64 texels at 4bpp) or 8x32 entries (64x32 texels at 8bpp, 32x32 at 15bpp).
  const GPUTextureMode mode = s_locals.draw_mode_reg.texture_mode;
  const u32 texel_shift = (mode == GPUTextureMode::Palette4Bit) ? 4 : ((mode == GPUTextureMode::Palette8Bit) ? 3 : 2);
  const u32 block_columns = (texel_shift == 4) ? 4 : 8;
  const u32 block_rows = (texel_shift == 4) ? 64 : 32;

  // Texels sampled at the visible edges, interpolated from the vertices with the rasterizer's half-texel bias.
  const s32 u0 = t0 & 0xFF, du = static_cast<s32>(tx & 0xFF) - u0, tv0 = t0 >> 8, dv = static_cast<s32>(ty >> 8) - tv0;
  const s32 ua = ((2 * u0 + 1) * dx + 2 * (rect.left - v0.x) * du) / (2 * dx);
  const s32 ub = ((2 * u0 + 1) * dx + 2 * (rect.right - 1 - v0.x) * du) / (2 * dx);
  const s32 va = ((2 * tv0 + 1) * dy + 2 * (rect.top - v0.y) * dv) / (2 * dy);
  const s32 vb = ((2 * tv0 + 1) * dy + 2 * (rect.bottom - 1 - v0.y) * dv) / (2 * dy);
  const u32 u_min = static_cast<u32>(std::min(ua, ub)), u_max = static_cast<u32>(std::max(ua, ub));
  const u32 v_min = static_cast<u32>(std::min(va, vb)), v_max = static_cast<u32>(std::max(va, vb));

  // A texture window only keeps the unmasked bits that vary across the span. Those above the texel bits bound the
  // entries in a row, and their low bits the cache slots the entries map to, which are fewer when the mask is sparse.
  // At most one entry per pixel is sampled when the texture is shrunk, and only every other row when interlaced.
  const GPUTextureWindow& window = s_locals.texture_window;
  const u32 entry_bits = (window.and_x & ((1u << std::bit_width(u_min ^ u_max)) - 1)) >> texel_shift;
  const u32 row_bits = window.and_y & ((1u << std::bit_width(v_min ^ v_max)) - 1);
  const u32 drawn_width = static_cast<u32>(rect.width());
  u32 drawn_height = static_cast<u32>(rect.height());
  if (s_locals.GPUSTAT.SkipDrawingToActiveField())
    drawn_height = std::max<u32>(drawn_height / 2, 1u);
  const u32 span_x = (u_max >> texel_shift) - (u_min >> texel_shift) + 1;
  const u32 span_y = v_max - v_min + 1;
  const u32 entries_per_row = std::min({span_x, 1u << std::popcount(entry_bits), drawn_width});
  const u32 texels_y = std::min(span_y, 1u << std::popcount(row_bits));
  const u32 slot_columns =
    std::min({entries_per_row, block_columns, 1u << std::popcount(entry_bits & (block_columns - 1))});
  const u32 slot_rows = std::min({texels_y, block_rows, 1u << std::popcount(row_bits & (block_rows - 1))});

  // A repeating window visits the same entries and rows more than once, and they miss again if they were evicted.
  const u32 visited_per_row = std::max(
    std::min((span_x << std::popcount(entry_bits)) >> std::bit_width(entry_bits), drawn_width), entries_per_row);
  const u32 visited_y = std::max((span_y << std::popcount(row_bits)) >> std::bit_width(row_bits), texels_y);

  // Sprites that fit in a cache block are assumed to be cached, as their misses depend on earlier draws. A taller
  // sprite misses once per texture row, as repeated rows are consecutive and hit. A wider one also evicts its own
  // entries, so repeated rows miss again in all but a cache row's worth of entries. That undershoots a little for most
  // sprites, but the rows of each triangle are narrower than the sprite, and drawing too slowly is worse.
  const u32 new_rows = std::min((texels_y > slot_rows) ? visited_y : texels_y, drawn_height);
  u32 misses;
  if (entries_per_row > slot_columns)
    misses = visited_per_row * new_rows + (visited_per_row - slot_columns) * (drawn_height - new_rows);
  else if (texels_y > slot_rows)
    misses = entries_per_row * new_rows;
  else
    return 0;

  // Measured on the v2 GPU: each miss adds about 10 cycles to the cached cost. When the framebuffer is read, that rises
  // to 12 at 15bpp and 13 at 4bpp and 8bpp.
  const bool semi = (semitransparent || s_locals.GPUSTAT.check_mask_before_draw);
  const u32 semi_miss_ticks = (texel_shift == 2) ? 12 : 13;
  return static_cast<TickCount>(misses * (semi ? semi_miss_ticks : 10));
}

ALWAYS_INLINE_RELEASE void GPU::AddDrawRectangleTicks(const GSVector4i rect, bool textured, bool semitransparent)
{
  const GSVector4i clamped_rect = s_locals.clamped_drawing_area.rintersect(rect);

  u32 drawn_width = clamped_rect.width();
  u32 drawn_height = clamped_rect.height();

  // Measured v2 GPU costs, in eighths of a cycle. Opaque rectangles are drawn in pixel pairs at two pixels per clock,
  // so an odd width costs the same as the even width below it. Semi-transparency adds a quarter cycle per pixel.
  const bool semi = (semitransparent || s_locals.GPUSTAT.check_mask_before_draw);
  const u32 pixels_per_row = semi ? drawn_width : (drawn_width & ~1u);
  u32 eighths_per_row = (semi ? 64 : 16) + pixels_per_row * (semi ? 6 : 4);
  if (textured)
  {
    // Texels missing the cache cost 1.25, 1.875 and 3 cycles per pixel in total at 4, 8 and 15 bits, or 1.5, 2.25 and
    // 3.5 cycles when semi-transparent. Sprites that fit in a cache block are assumed to be cached, as they are often
    // repeated tiles. In larger sprites, texels a block apart evict each other, so all of them are charged as misses.
    switch (s_locals.draw_mode_reg.texture_mode)
    {
      case GPUTextureMode::Palette4Bit:
        // Texture cache reload every 16 pixels, reads in 8 bytes. Cache blocks are 64x64 texels.
        if (drawn_width > 64 || drawn_height > 64)
          eighths_per_row += drawn_width * 6;
        break;

      case GPUTextureMode::Palette8Bit:
        // Texture cache reload every 8 pixels, reads in 8 bytes. Cache blocks are 64x32 texels.
        if (drawn_width > 64 || drawn_height > 32)
          eighths_per_row += drawn_width * (semi ? 12 : 11);
        break;

      case GPUTextureMode::Direct16Bit:
      case GPUTextureMode::Reserved_Direct16Bit:
        // Same as above, except a reload every 4 pixels, and cache blocks are 32x32 texels.
        if (drawn_width > 32 || drawn_height > 32)
          eighths_per_row += drawn_width * (semi ? 22 : 20);
        break;

        DefaultCaseIsUnreachable()
    }
  }

  // Rectangles narrower than 8 pixels cost about 4.5 cycles per row.
  if (drawn_width < 8 && drawn_width > 0)
    eighths_per_row = std::max(eighths_per_row, 36u);
  if (s_locals.GPUSTAT.SkipDrawingToActiveField())
    drawn_height = std::max<u32>(drawn_height / 2, 1u);

  AddCommandTicks((eighths_per_row * drawn_height + 7) / 8);
}

ALWAYS_INLINE_RELEASE void GPU::AddDrawLineTicks(const GSVector4i rect, bool shaded, bool semitransparent)
{
  // Measured v2 GPU costs: a cycle per pixel along the major axis, plus 4 cycles (6.5 when semi-transparent) for each
  // row the line crosses. Gouraud shading adds about 40-90 cycles of setup.
  AddCommandTicks(shaded ? 124 : 60);

  const GSVector4i clamped_rect = rect.rintersect(s_locals.clamped_drawing_area);

  // Needed because we're not multiplying either dimension.
  if (clamped_rect.rempty())
    return;

  const u32 drawn_width = clamped_rect.width();
  u32 drawn_height = clamped_rect.height();
  u32 major = std::max(drawn_width, drawn_height);

  // Pixels on the skipped field's rows are not drawn either.
  if (s_locals.GPUSTAT.SkipDrawingToActiveField())
  {
    const u32 field_height = std::max<u32>(drawn_height / 2, 1u);
    major = major * field_height / drawn_height;
    drawn_height = field_height;
  }

  const bool semi = (semitransparent || s_locals.GPUSTAT.check_mask_before_draw);
  AddCommandTicks((major * 4 + drawn_height * (semi ? 26 : 16) + 3) / 4);
}

void GPU::HandleRenderPolygonCommand()
{
  const GPURenderCommand rc{FifoPeek(0)};
  const u32 num_vertices = rc.quad_polygon ? 4 : 3;

  if (IsInterlacedRenderingEnabled() && IsCRTCScanlinePending())
    SynchronizeCRTC();

  // setup time, measured on the v2 GPU with cached textures
  static constexpr u16 s_setup_time[2][2][2] = {{{50, 130}, {200, 295}}, {{50, 215}, {335, 495}}};
  const TickCount setup_ticks = static_cast<TickCount>(ZeroExtend32(
    s_setup_time[BoolToUInt8(rc.quad_polygon)][BoolToUInt8(rc.shading_enable)][BoolToUInt8(rc.texture_enable)]));

  // Polygons hold the DMA request through setup, and quads through their first triangle. Holds that fit in the
  // run-ahead window are ignored, otherwise the request is held until the release point.
  const TickCount hold_start_ticks = s_locals.pending_command_ticks;
  AddCommandTicks(setup_ticks);
  if ((s_locals.pending_command_ticks - hold_start_ticks) > s_locals.max_run_ahead)
    s_locals.dreq_hold_ticks = s_locals.pending_command_ticks;

  TRACE_LOG("Render {} {} {} {} polygon ({} verts), {} setup ticks", rc.quad_polygon ? "four-point" : "three-point",
            rc.transparency_enable ? "semi-transparent" : "opaque", rc.texture_enable ? "textured" : "non-textured",
            rc.shading_enable ? "shaded" : "monochrome", num_vertices, setup_ticks);

  // set draw state up
  GPUTexturePaletteReg palette = {};
  if (rc.texture_enable)
  {
    const u16 texpage_attribute = Truncate16((rc.shading_enable ? FifoPeek(5) : FifoPeek(4)) >> 16);
    SetDrawMode((texpage_attribute & GPUDrawModeReg::POLYGON_TEXPAGE_MASK) |
                (s_locals.draw_mode_reg.bits & ~GPUDrawModeReg::POLYGON_TEXPAGE_MASK));
    palette = DecodeTexturePalette(Truncate16(FifoPeek(2) >> 16));
    UpdateCLUTIfNeeded(s_locals.draw_mode_reg.texture_mode, palette);
  }

  s_locals.render_command.bits = rc.bits;
  s_locals.fifo.RemoveOne();

  PrepareForDraw();

  if (g_settings.gpu_pgxp_enable)
  {
    GPUBackendDrawPrecisePolygonCommand* RESTRICT cmd = GPUBackend::NewDrawPrecisePolygonCommand(num_vertices);
    FillDrawCommand<GPUPrimitive::Polygon>(cmd, rc);
    cmd->palette = palette;
    cmd->num_vertices = Truncate16(num_vertices);

    const u32 first_color = rc.color_for_first_vertex;
    const bool shaded = rc.shading_enable;
    const bool textured = rc.texture_enable;
    bool valid_w = g_settings.gpu_pgxp_texture_correction;
    for (u32 i = 0; i < num_vertices; i++)
    {
      GPUBackendDrawPrecisePolygonCommand::Vertex* RESTRICT vert = &cmd->vertices[i];
      vert->color = (shaded && i > 0) ? (FifoPop() & UINT32_C(0x00FFFFFF)) : first_color;
      const u64 maddr_and_pos = s_locals.fifo.Pop();
      const GPUVertexPosition vp{Truncate32(maddr_and_pos)};
      vert->native_x = s_locals.drawing_offset.x + vp.x;
      vert->native_y = s_locals.drawing_offset.y + vp.y;
      vert->texcoord = textured ? Truncate16(FifoPop()) : 0;

      valid_w &=
        CPU::PGXP::GetPreciseVertex(Truncate32(maddr_and_pos >> 32), vp.bits, vert->native_x, vert->native_y,
                                    s_locals.drawing_offset.x, s_locals.drawing_offset.y, &vert->x, &vert->y, &vert->w);
    }

    cmd->valid_w = valid_w;
    if (!valid_w)
    {
      if (g_settings.gpu_pgxp_disable_2d)
      {
        // NOTE: This reads uninitialized data, but it's okay, it doesn't get used.
        for (u32 i = 0; i < num_vertices; i++)
        {
          GPUBackendDrawPrecisePolygonCommand::Vertex& v = cmd->vertices[i];
          GSVector2::store<false>(&v.x, GSVector2(GSVector2i::load<false>(&v.native_x)));
          v.w = 1.0f;
        }
      }
      else
      {
        for (u32 i = 0; i < num_vertices; i++)
          cmd->vertices[i].w = 1.0f;
      }
    }

    // Cull polygons which are too large.
    const GSVector2i v0 = GSVector2i::load<false>(&cmd->vertices[0].native_x);
    const GSVector2i v1 = GSVector2i::load<false>(&cmd->vertices[1].native_x);
    const GSVector2i v2 = GSVector2i::load<false>(&cmd->vertices[2].native_x);
    const GSVector2i min_pos_12 = v1.min_s32(v2);
    const GSVector2i max_pos_12 = v1.max_s32(v2);
    const GSVector4i draw_rect_012 =
      GSVector4i::xyxy(min_pos_12.min_s32(v0), max_pos_12.max_s32(v0)).add32(GSVector4i::cxpr(0, 0, 1, 1));
    const bool first_tri_culled = IsPolygonTooLarge(draw_rect_012);
    if (first_tri_culled)
    {
      DEBUG_LOG("Culling too-large polygon: {},{} {},{} {},{}", cmd->vertices[0].native_x, cmd->vertices[0].native_y,
                cmd->vertices[1].native_x, cmd->vertices[1].native_y, cmd->vertices[2].native_x,
                cmd->vertices[2].native_y);

      if (!rc.quad_polygon)
      {
        EndCommand();
        return;
      }
    }
    else
    {
      AddDrawTriangleTicks(GSVector2i::load<false>(&cmd->vertices[0].native_x),
                           GSVector2i::load<false>(&cmd->vertices[1].native_x),
                           GSVector2i::load<false>(&cmd->vertices[2].native_x), rc.shading_enable, rc.texture_enable,
                           rc.transparency_enable);
    }

    // quads
    if (rc.quad_polygon)
    {
      const GSVector2i v3 = GSVector2i::load<false>(&cmd->vertices[3].native_x);

      // Texture cache misses of sprite quads, about half of which are in the first triangle.
      const TickCount cache_ticks =
        (textured && !first_tri_culled) ?
          GetQuadTextureCacheTicks(v0, v1, v2, v3, cmd->vertices[0].texcoord, cmd->vertices[1].texcoord,
                                   cmd->vertices[2].texcoord, cmd->vertices[3].texcoord, rc.transparency_enable) :
          0;
      AddCommandTicks(cache_ticks / 2);

      // The request is held until the first triangle is drawn, even if the second triangle is culled.
      if ((s_locals.pending_command_ticks - hold_start_ticks) > s_locals.max_run_ahead)
        s_locals.dreq_hold_ticks = s_locals.pending_command_ticks;

      const GSVector4i draw_rect_123 = GSVector4i(min_pos_12.min_s32(v3))
                                         .upl64(GSVector4i(max_pos_12.max_s32(v3)))
                                         .add32(GSVector4i::cxpr(0, 0, 1, 1));

      // Cull polygons which are too large.
      const bool second_tri_culled = IsPolygonTooLarge(draw_rect_123);
      if (second_tri_culled)
      {
        DEBUG_LOG("Culling too-large polygon (quad second half): {},{} {},{} {},{}", cmd->vertices[2].native_x,
                  cmd->vertices[2].native_y, cmd->vertices[1].native_x, cmd->vertices[1].native_y,
                  cmd->vertices[3].native_x, cmd->vertices[3].native_y);

        if (first_tri_culled)
        {
          EndCommand();
          return;
        }

        // Remove second part of quad.
        cmd->size = VideoThreadCommand::AlignCommandSize(sizeof(GPUBackendDrawPrecisePolygonCommand) +
                                                         3 * sizeof(GPUBackendDrawPrecisePolygonCommand::Vertex));
        cmd->num_vertices = 3;
      }
      else
      {
        AddDrawTriangleTicks(GSVector2i::load<false>(&cmd->vertices[2].native_x),
                             GSVector2i::load<false>(&cmd->vertices[1].native_x),
                             GSVector2i::load<false>(&cmd->vertices[3].native_x), rc.shading_enable, rc.texture_enable,
                             rc.transparency_enable);
        AddCommandTicks(cache_ticks - cache_ticks / 2);

        // If first part was culled, move the second part to the first.
        if (first_tri_culled)
        {
          std::memcpy(&cmd->vertices[0], &cmd->vertices[2], sizeof(GPUBackendDrawPrecisePolygonCommand::Vertex));
          std::memcpy(&cmd->vertices[2], &cmd->vertices[3], sizeof(GPUBackendDrawPrecisePolygonCommand::Vertex));
          cmd->size = VideoThreadCommand::AlignCommandSize(sizeof(GPUBackendDrawPrecisePolygonCommand) +
                                                           3 * sizeof(GPUBackendDrawPrecisePolygonCommand::Vertex));
          cmd->num_vertices = 3;
        }
      }
    }

    GPUBackend::PushCommand(cmd);
  }
  else
  {
    GPUBackendDrawPolygonCommand* RESTRICT cmd = GPUBackend::NewDrawPolygonCommand(num_vertices);
    FillDrawCommand<GPUPrimitive::Polygon>(cmd, rc);
    cmd->palette = palette;
    cmd->num_vertices = Truncate16(num_vertices);

    const u32 first_color = rc.color_for_first_vertex;
    const bool shaded = rc.shading_enable;
    const bool textured = rc.texture_enable;
    for (u32 i = 0; i < num_vertices; i++)
    {
      GPUBackendDrawPolygonCommand::Vertex* RESTRICT vert = &cmd->vertices[i];
      vert->color = (shaded && i > 0) ? (FifoPop() & UINT32_C(0x00FFFFFF)) : first_color;
      const u64 maddr_and_pos = s_locals.fifo.Pop();
      const GPUVertexPosition vp{Truncate32(maddr_and_pos)};
      vert->x = s_locals.drawing_offset.x + vp.x;
      vert->y = s_locals.drawing_offset.y + vp.y;
      vert->texcoord = textured ? Truncate16(FifoPop()) : 0;
    }

    // Cull polygons which are too large.
    const GSVector2i v0 = GSVector2i::load<false>(&cmd->vertices[0].x);
    const GSVector2i v1 = GSVector2i::load<false>(&cmd->vertices[1].x);
    const GSVector2i v2 = GSVector2i::load<false>(&cmd->vertices[2].x);
    const GSVector2i min_pos_12 = v1.min_s32(v2);
    const GSVector2i max_pos_12 = v1.max_s32(v2);
    const GSVector4i draw_rect_012 =
      GSVector4i::xyxy(min_pos_12.min_s32(v0), max_pos_12.max_s32(v0)).add32(GSVector4i::cxpr(0, 0, 1, 1));
    const bool first_tri_culled = IsPolygonTooLarge(draw_rect_012);
    if (first_tri_culled)
    {
      DEBUG_LOG("Culling too-large polygon: {},{} {},{} {},{}", cmd->vertices[0].x, cmd->vertices[0].y,
                cmd->vertices[1].x, cmd->vertices[1].y, cmd->vertices[2].x, cmd->vertices[2].y);

      if (!rc.quad_polygon)
      {
        EndCommand();
        return;
      }
    }
    else
    {
      AddDrawTriangleTicks(v0, v1, v2, rc.shading_enable, rc.texture_enable, rc.transparency_enable);
    }

    // quads
    if (rc.quad_polygon)
    {
      const GSVector2i v3 = GSVector2i::load<false>(&cmd->vertices[3].x);

      // Texture cache misses of sprite quads, about half of which are in the first triangle.
      const TickCount cache_ticks =
        (textured && !first_tri_culled) ?
          GetQuadTextureCacheTicks(v0, v1, v2, v3, cmd->vertices[0].texcoord, cmd->vertices[1].texcoord,
                                   cmd->vertices[2].texcoord, cmd->vertices[3].texcoord, rc.transparency_enable) :
          0;
      AddCommandTicks(cache_ticks / 2);

      // The request is held until the first triangle is drawn, even if the second triangle is culled.
      if ((s_locals.pending_command_ticks - hold_start_ticks) > s_locals.max_run_ahead)
        s_locals.dreq_hold_ticks = s_locals.pending_command_ticks;

      const GSVector4i draw_rect_123 = GSVector4i(min_pos_12.min_s32(v3))
                                         .upl64(GSVector4i(max_pos_12.max_s32(v3)))
                                         .add32(GSVector4i::cxpr(0, 0, 1, 1));

      // Cull polygons which are too large.
      const bool second_tri_culled = IsPolygonTooLarge(draw_rect_123);
      if (second_tri_culled)
      {
        DEBUG_LOG("Culling too-large polygon (quad second half): {},{} {},{} {},{}", cmd->vertices[2].x,
                  cmd->vertices[2].y, cmd->vertices[1].x, cmd->vertices[1].y, cmd->vertices[3].x, cmd->vertices[3].y);

        if (first_tri_culled)
        {
          EndCommand();
          return;
        }

        // Remove second part of quad.
        cmd->size = VideoThreadCommand::AlignCommandSize(sizeof(GPUBackendDrawPolygonCommand) +
                                                         3 * sizeof(GPUBackendDrawPolygonCommand::Vertex));
        cmd->num_vertices = 3;
      }
      else
      {
        AddDrawTriangleTicks(v2, v1, v3, rc.shading_enable, rc.texture_enable, rc.transparency_enable);
        AddCommandTicks(cache_ticks - cache_ticks / 2);

        // If first part was culled, move the second part to the first.
        if (first_tri_culled)
        {
          std::memcpy(&cmd->vertices[0], &cmd->vertices[2], sizeof(GPUBackendDrawPolygonCommand::Vertex));
          std::memcpy(&cmd->vertices[2], &cmd->vertices[3], sizeof(GPUBackendDrawPolygonCommand::Vertex));
          cmd->size = VideoThreadCommand::AlignCommandSize(sizeof(GPUBackendDrawPolygonCommand) +
                                                           3 * sizeof(GPUBackendDrawPolygonCommand::Vertex));
          cmd->num_vertices = 3;
        }
      }
    }

    GPUBackend::PushCommand(cmd);
  }

  EndCommand();
}

void GPU::HandleRenderRectangleCommand()
{
  const GPURenderCommand rc{FifoPeek(0)};

  if (IsInterlacedRenderingEnabled() && IsCRTCScanlinePending())
    SynchronizeCRTC();

  GPUTexturePaletteReg palette = {};
  if (rc.texture_enable)
  {
    palette = DecodeTexturePalette(Truncate16(FifoPeek(2) >> 16));
    UpdateCLUTIfNeeded(s_locals.draw_mode_reg.texture_mode, palette);
  }

  const TickCount setup_ticks = 50;
  AddCommandTicks(setup_ticks);

  TRACE_LOG("Render {} {} {} rectangle, {} setup ticks", rc.transparency_enable ? "semi-transparent" : "opaque",
            rc.texture_enable ? "textured" : "non-textured", rc.shading_enable ? "shaded" : "monochrome", setup_ticks);

  s_locals.render_command.bits = rc.bits;
  s_locals.fifo.RemoveOne();

  PrepareForDraw();
  GPUBackendDrawRectangleCommand* cmd = GPUBackend::NewDrawRectangleCommand();
  FillDrawCommand<GPUPrimitive::Rectangle>(cmd, rc);
  cmd->palette = palette;
  cmd->color = rc.color_for_first_vertex;

  const GPUVertexPosition vp{FifoPop()};
  cmd->x = TruncateGPUVertexPosition(s_locals.drawing_offset.x + vp.x);
  cmd->y = TruncateGPUVertexPosition(s_locals.drawing_offset.y + vp.y);

  cmd->texcoord = rc.texture_enable ? Truncate16(FifoPop()) : 0;

  switch (rc.rectangle_size)
  {
    case GPUDrawRectangleSize::R1x1:
      cmd->width = 1;
      cmd->height = 1;
      break;
    case GPUDrawRectangleSize::R8x8:
      cmd->width = 8;
      cmd->height = 8;
      break;
    case GPUDrawRectangleSize::R16x16:
      cmd->width = 16;
      cmd->height = 16;
      break;
    default:
    {
      const u32 width_and_height = FifoPop();
      cmd->width = static_cast<u16>(width_and_height & VRAM_WIDTH_MASK);
      cmd->height = static_cast<u16>((width_and_height >> 16) & VRAM_1MB_HEIGHT_MASK);
    }
    break;
  }

  const GSVector4i rect = GSVector4i(cmd->x, cmd->y, cmd->x + cmd->width, cmd->y + cmd->height);
  AddDrawRectangleTicks(rect, rc.texture_enable, rc.transparency_enable);

  GPUBackend::PushCommand(cmd);
  EndCommand();
}

void GPU::HandleRenderLineCommand()
{
  const GPURenderCommand rc{FifoPeek(0)};

  if (IsInterlacedRenderingEnabled() && IsCRTCScanlinePending())
    SynchronizeCRTC();

  TRACE_LOG("Render {} {} line", rc.transparency_enable ? "semi-transparent" : "opaque",
            rc.shading_enable ? "shaded" : "monochrome");

  s_locals.render_command.bits = rc.bits;
  s_locals.fifo.RemoveOne();

  PrepareForDraw();

  if (g_settings.gpu_pgxp_enable)
  {
    GPUBackendDrawPreciseLineCommand* RESTRICT cmd = GPUBackend::NewDrawPreciseLineCommand(2);
    FillDrawCommand<GPUPrimitive::Line>(cmd, rc);
    cmd->palette.bits = 0;

    bool valid_w = g_settings.gpu_pgxp_texture_correction;
    for (u32 i = 0; i < 2; i++)
    {
      const u32 color = ((i != 0 && rc.shading_enable) ? FifoPop() : rc.bits) & UINT32_C(0x00FFFFFF);
      const u64 maddr_and_pos = s_locals.fifo.Pop();
      const GPUVertexPosition vp{Truncate32(maddr_and_pos)};
      GPUBackendDrawPreciseLineCommand::Vertex* RESTRICT vert = &cmd->vertices[i];
      vert->native_x = s_locals.drawing_offset.x + vp.x;
      vert->native_y = s_locals.drawing_offset.y + vp.y;
      vert->color = color;

      valid_w &=
        CPU::PGXP::GetPreciseVertex(Truncate32(maddr_and_pos >> 32), vp.bits, vert->native_x, vert->native_y,
                                    s_locals.drawing_offset.x, s_locals.drawing_offset.y, &vert->x, &vert->y, &vert->w);
    }
    if (!(cmd->valid_w = valid_w))
    {
      for (u32 i = 0; i < 2; i++)
        cmd->vertices[i].w = 1.0f;
    }

    const GSVector2i v0 = GSVector2i::load<false>(&cmd->vertices[0].native_x);
    const GSVector2i v1 = GSVector2i::load<false>(&cmd->vertices[1].native_x);
    const GSVector4i rect = GSVector4i::xyxy(v0.min_s32(v1), v0.max_s32(v1)).add32(GSVector4i::cxpr(0, 0, 1, 1));
    if (rect.rsize().gt32(GSVector2i::cxpr(MAX_PRIMITIVE_WIDTH, MAX_PRIMITIVE_HEIGHT)).anytrue())
    {
      DEBUG_LOG("Culling too-large line: {} - {}", v0, v1);
      EndCommand();
      return;
    }

    AddDrawLineTicks(rect, rc.shading_enable, rc.transparency_enable);
    GPUBackend::PushCommand(cmd);
  }
  else
  {
    GPUBackendDrawLineCommand* RESTRICT cmd = GPUBackend::NewDrawLineCommand(2);
    FillDrawCommand<GPUPrimitive::Line>(cmd, rc);
    cmd->palette.bits = 0;

    if (rc.shading_enable)
    {
      cmd->vertices[0].color = rc.color_for_first_vertex;
      const GPUVertexPosition start_pos{FifoPop()};
      cmd->vertices[0].x = s_locals.drawing_offset.x + start_pos.x;
      cmd->vertices[0].y = s_locals.drawing_offset.y + start_pos.y;

      cmd->vertices[1].color = FifoPop() & UINT32_C(0x00FFFFFF);
      const GPUVertexPosition end_pos{FifoPop()};
      cmd->vertices[1].x = s_locals.drawing_offset.x + end_pos.x;
      cmd->vertices[1].y = s_locals.drawing_offset.y + end_pos.y;
    }
    else
    {
      cmd->vertices[0].color = rc.color_for_first_vertex;
      cmd->vertices[1].color = rc.color_for_first_vertex;

      const GPUVertexPosition start_pos{FifoPop()};
      cmd->vertices[0].x = s_locals.drawing_offset.x + start_pos.x;
      cmd->vertices[0].y = s_locals.drawing_offset.y + start_pos.y;

      const GPUVertexPosition end_pos{FifoPop()};
      cmd->vertices[1].x = s_locals.drawing_offset.x + end_pos.x;
      cmd->vertices[1].y = s_locals.drawing_offset.y + end_pos.y;
    }

    const GSVector2i v0 = GSVector2i::load<false>(&cmd->vertices[0].x);
    const GSVector2i v1 = GSVector2i::load<false>(&cmd->vertices[1].x);
    const GSVector4i rect = GSVector4i::xyxy(v0.min_s32(v1), v0.max_s32(v1)).add32(GSVector4i::cxpr(0, 0, 1, 1));
    if (rect.rsize().gt32(GSVector2i::cxpr(MAX_PRIMITIVE_WIDTH, MAX_PRIMITIVE_HEIGHT)).anytrue())
    {
      DEBUG_LOG("Culling too-large line: {} - {}", v0, v1);
      EndCommand();
      return;
    }

    AddDrawLineTicks(rect, rc.shading_enable, rc.transparency_enable);
    GPUBackend::PushCommand(cmd);
  }

  EndCommand();
}

void GPU::HandleRenderPolyLineCommand()
{
  // always read the first two vertices, we test for the terminator after that
  const GPURenderCommand rc{FifoPeek(0)};
  const u32 min_words = rc.shading_enable ? 4 : 3;

  if (IsInterlacedRenderingEnabled() && IsCRTCScanlinePending())
    SynchronizeCRTC();

  const TickCount setup_ticks = 16;
  AddCommandTicks(setup_ticks);

  TRACE_LOG("Render {} {} poly-line, {} setup ticks", rc.transparency_enable ? "semi-transparent" : "opaque",
            rc.shading_enable ? "shaded" : "monochrome", setup_ticks);

  s_locals.render_command.bits = rc.bits;
  s_locals.fifo.RemoveOne();

  const u32 words_to_pop = min_words - 1;
  s_locals.polyline_buffer.reserve(words_to_pop);
  for (u32 i = 0; i < words_to_pop; i++)
    s_locals.polyline_buffer.push_back(s_locals.fifo.Pop());

  // polyline goes via a different path through the blit buffer
  s_locals.blitter_state = BlitterState::DrawingPolyLine;
  s_locals.command_total_words = 0;
}

void GPU::FinishPolyline()
{
  PrepareForDraw();

  const u32 num_vertices = GetPolyLineVertexCount();
  DebugAssert(num_vertices >= 2);

  // Poly-lines hold the DMA request until the last segment starts, see HandleRenderPolygonCommand().
  const TickCount hold_start_ticks = s_locals.pending_command_ticks;

  // Keep expanded line vertices within the backend's index/depth limits and command queue capacity.
  static constexpr u32 MAX_SEGMENTS_PER_COMMAND = 1024;
  for (u32 first_vertex = 0; first_vertex < num_vertices - 1; first_vertex += MAX_SEGMENTS_PER_COMMAND)
  {
    const u32 batch_vertices = std::min(num_vertices - first_vertex, MAX_SEGMENTS_PER_COMMAND + 1);
    if (g_settings.gpu_pgxp_enable)
    {
      GPUBackendDrawPreciseLineCommand* RESTRICT cmd = GPUBackend::NewDrawPreciseLineCommand((batch_vertices - 1) * 2);
      FillDrawCommand<GPUPrimitive::Line>(cmd, s_locals.render_command);
      cmd->palette.bits = 0;

      u32 buffer_pos = first_vertex << BoolToUInt8(s_locals.render_command.shading_enable);
      u32 out_vertex_count = 0;
      const bool shaded = s_locals.render_command.shading_enable;
      bool valid_w = g_settings.gpu_pgxp_texture_correction;
      GPUBackendDrawPreciseLineCommand::Vertex start, end;

      const auto read_vertex = [&buffer_pos, &valid_w](GPUBackendDrawPreciseLineCommand::Vertex& RESTRICT dest,
                                                       u32 color) {
        const u64 maddr_and_pos = s_locals.polyline_buffer[buffer_pos++];
        const GPUVertexPosition vp{Truncate32(maddr_and_pos)};
        dest.native_x = s_locals.drawing_offset.x + vp.x;
        dest.native_y = s_locals.drawing_offset.y + vp.y;
        dest.color = color;
        valid_w &=
          CPU::PGXP::GetPreciseVertex(Truncate32(maddr_and_pos >> 32), vp.bits, dest.native_x, dest.native_y,
                                      s_locals.drawing_offset.x, s_locals.drawing_offset.y, &dest.x, &dest.y, &dest.w);
      };

      const u32 first_color = (shaded && first_vertex > 0) ?
                                (Truncate32(s_locals.polyline_buffer[buffer_pos - 1]) & 0x00FFFFFFu) :
                                s_locals.render_command.color_for_first_vertex.GetValue();
      read_vertex(start, first_color);

      for (u32 i = 1; i < batch_vertices; i++)
      {
        const u32 color = (shaded ? Truncate32(s_locals.polyline_buffer[buffer_pos++]) : s_locals.render_command.bits) &
                          UINT32_C(0x00FFFFFF);
        read_vertex(end, color);

        const GSVector2i start_pos = GSVector2i::load<false>(&start.native_x);
        const GSVector2i end_pos = GSVector2i::load<false>(&end.native_x);
        if ((first_vertex + i) == (num_vertices - 1) &&
            (s_locals.pending_command_ticks - hold_start_ticks) > s_locals.max_run_ahead)
          s_locals.dreq_hold_ticks = s_locals.pending_command_ticks;
        const GSVector4i rect =
          GSVector4i::xyxy(start_pos.min_s32(end_pos), start_pos.max_s32(end_pos)).add32(GSVector4i::cxpr(0, 0, 1, 1));
        if (rect.rsize().gt32(GSVector2i::cxpr(MAX_PRIMITIVE_WIDTH, MAX_PRIMITIVE_HEIGHT)).anytrue())
        {
          DEBUG_LOG("Culling too-large line: {} - {}", start_pos, end_pos);
        }
        else
        {
          AddDrawLineTicks(rect, s_locals.render_command.shading_enable, s_locals.render_command.transparency_enable);

          cmd->vertices[out_vertex_count++] = start;
          cmd->vertices[out_vertex_count++] = end;
        }

        start = end;
      }

      if (out_vertex_count > 0)
      {
        DebugAssert(out_vertex_count <= cmd->num_vertices);
        cmd->num_vertices = Truncate16(out_vertex_count);
        if (!(cmd->valid_w = valid_w))
        {
          for (u32 i = 0; i < out_vertex_count; i++)
            cmd->vertices[i].w = 1.0f;
        }
        GPUBackend::PushCommand(cmd);
      }
    }
    else
    {
      GPUBackendDrawLineCommand* RESTRICT cmd = GPUBackend::NewDrawLineCommand((batch_vertices - 1) * 2);
      FillDrawCommand<GPUPrimitive::Line>(cmd, s_locals.render_command);
      cmd->palette.bits = 0;

      u32 buffer_pos = first_vertex << BoolToUInt8(s_locals.render_command.shading_enable);
      const GPUVertexPosition start_vp{Truncate32(s_locals.polyline_buffer[buffer_pos++])};
      const GSVector2i draw_offset = GSVector2i::load<false>(&s_locals.drawing_offset.x);
      GSVector2i start_pos = GSVector2i(start_vp.x, start_vp.y).add32(draw_offset);
      u32 start_color = (s_locals.render_command.shading_enable && first_vertex > 0) ?
                          (Truncate32(s_locals.polyline_buffer[buffer_pos - 2]) & 0x00FFFFFFu) :
                          s_locals.render_command.color_for_first_vertex.GetValue();

      const bool shaded = s_locals.render_command.shading_enable;
      u32 out_vertex_count = 0;
      for (u32 i = 1; i < batch_vertices; i++)
      {
        const u32 end_color = shaded ? (Truncate32(s_locals.polyline_buffer[buffer_pos++] & UINT32_C(0x00FFFFFF))) :
                                       s_locals.render_command.color_for_first_vertex;
        const GPUVertexPosition vp{Truncate32(s_locals.polyline_buffer[buffer_pos++])};
        const GSVector2i end_pos = GSVector2i(vp.x, vp.y).add32(draw_offset);

        if ((first_vertex + i) == (num_vertices - 1) &&
            (s_locals.pending_command_ticks - hold_start_ticks) > s_locals.max_run_ahead)
          s_locals.dreq_hold_ticks = s_locals.pending_command_ticks;
        const GSVector4i rect =
          GSVector4i::xyxy(start_pos.min_s32(end_pos), start_pos.max_s32(end_pos)).add32(GSVector4i::cxpr(0, 0, 1, 1));
        if (rect.rsize().gt32(GSVector2i::cxpr(MAX_PRIMITIVE_WIDTH, MAX_PRIMITIVE_HEIGHT)).anytrue())
        {
          DEBUG_LOG("Culling too-large line: {},{} - {},{}", start_pos.x, start_pos.y, end_pos.x, end_pos.y);
        }
        else
        {
          AddDrawLineTicks(rect, s_locals.render_command.shading_enable, s_locals.render_command.transparency_enable);

          GPUBackendDrawLineCommand::Vertex* out_vertex = &cmd->vertices[out_vertex_count];
          out_vertex_count += 2;

          GSVector2i::store<false>(&out_vertex[0].x, start_pos);
          out_vertex[0].color = start_color;
          GSVector2i::store<false>(&out_vertex[1].x, end_pos);
          out_vertex[1].color = end_color;
        }

        start_pos = end_pos;
        start_color = end_color;
      }

      if (out_vertex_count > 0)
      {
        DebugAssert(out_vertex_count <= cmd->num_vertices);
        cmd->num_vertices = Truncate16(out_vertex_count);
        GPUBackend::PushCommand(cmd);
      }
    }
  }
}

void GPU::HandleFillRectangleCommand()
{

  if (IsInterlacedRenderingEnabled() && IsCRTCScanlinePending())
    SynchronizeCRTC();

  const u32 color = FifoPop() & 0x00FFFFFF;
  const u32 dst_x = FifoPeek() & 0x3F0;
  const u32 dst_y = (FifoPop() >> 16) & GetAddressableVRAMHeightMask();
  const u32 width = ((FifoPeek() & VRAM_WIDTH_MASK) + 0xF) & ~0xF;
  const u32 height = (FifoPop() >> 16) & VRAM_TRANSFER_HEIGHT_MASK;

  DEBUG_LOG("Fill VRAM rectangle offset=({},{}), size=({},{})", dst_x, dst_y, width, height);

  if (width > 0 && height > 0)
  {
    GPUBackendFillVRAMCommand* cmd = GPUBackend::NewFillVRAMCommand();
    cmd->x = static_cast<u16>(dst_x);
    cmd->y = static_cast<u16>(dst_y);
    cmd->width = static_cast<u16>(width);
    cmd->height = static_cast<u16>(height);
    cmd->color = color;
    cmd->interlaced_rendering = IsInterlacedRenderingEnabled();
    cmd->active_line_lsb = s_locals.crtc_state.active_line_lsb;
    GPUBackend::PushCommand(cmd);
  }

  // Measured v2 GPU cost.
  AddCommandTicks(10 + 5 * height + (width * height) / 12);
  EndCommand();
}

void GPU::HandleCopyRectangleCPUToVRAMCommand()
{
  s_locals.fifo.RemoveOne();

  const u32 coords = FifoPop();
  const u32 size = FifoPop();

  const u32 dst_x = coords & VRAM_WIDTH_MASK;
  const u32 dst_y = (coords >> 16) & GetAddressableVRAMHeightMask();
  const u32 copy_width = ReplaceZero(size & VRAM_WIDTH_MASK, 0x400);
  const u32 copy_height = ReplaceZero((size >> 16) & VRAM_TRANSFER_HEIGHT_MASK, 0x200);
  const u32 num_pixels = copy_width * copy_height;
  const u32 num_words = ((num_pixels + 1) / 2);

  DEBUG_LOG("Copy rectangle from CPU to VRAM offset=({},{}), size=({},{})", dst_x, dst_y, copy_width, copy_height);

  EndCommand();

  s_locals.blitter_state = BlitterState::WritingVRAM;
  s_locals.blit_buffer.reserve(num_words);
  s_locals.blit_remaining_words = num_words;
  s_locals.vram_transfer.x = Truncate16(dst_x);
  s_locals.vram_transfer.y = Truncate16(dst_y);
  s_locals.vram_transfer.width = Truncate16(copy_width);
  s_locals.vram_transfer.height = Truncate16(copy_height);
}

void GPU::FinishVRAMWrite(bool write_partial_row)
{
  if (IsInterlacedRenderingEnabled() && IsCRTCScanlinePending())
    SynchronizeCRTC();

  if (s_locals.blit_remaining_words == 0)
  {
    if (g_settings.gpu_dump_cpu_to_vram_copies) [[unlikely]]
    {
      DumpVRAMToFile(fmt::format("{}" FS_OSPATH_SEPARATOR_STR "cpu_to_vram_copy_{}.png", EmuFolders::DataRoot,
                                 ++s_locals.cpu_to_vram_dump_id),
                     s_locals.vram_transfer.width, s_locals.vram_transfer.height,
                     sizeof(u16) * s_locals.vram_transfer.width, s_locals.blit_buffer.data(), true);
    }

    UpdateVRAM(s_locals.vram_transfer.x, s_locals.vram_transfer.y, s_locals.vram_transfer.width,
               s_locals.vram_transfer.height, s_locals.blit_buffer.data(), s_locals.GPUSTAT.set_mask_while_drawing,
               s_locals.GPUSTAT.check_mask_before_draw);
  }
  else
  {
    const u32 num_pixels = ZeroExtend32(s_locals.vram_transfer.width) * ZeroExtend32(s_locals.vram_transfer.height);
    const u32 num_words = (num_pixels + 1) / 2;
    const u32 transferred_words = num_words - s_locals.blit_remaining_words;
    u32 transferred_pixels = transferred_words * 2;
    // The upper halfword starting a new row is held until another word arrives, even across GP1 resets.
    if (transferred_pixels > 0 && ((transferred_pixels - 1) % s_locals.vram_transfer.width) == 0)
      transferred_pixels--;
    const u32 transferred_full_rows = transferred_pixels / s_locals.vram_transfer.width;
    const u32 transferred_width_last_row = transferred_pixels % s_locals.vram_transfer.width;

    WARNING_LOG("Partial VRAM write - transfer finished with {} of {} words remaining ({} full rows, {} last row)",
                s_locals.blit_remaining_words, num_words, transferred_full_rows, transferred_width_last_row);

    const u8* blit_ptr = reinterpret_cast<const u8*>(s_locals.blit_buffer.data());
    if (transferred_full_rows > 0)
    {
      UpdateVRAM(s_locals.vram_transfer.x, s_locals.vram_transfer.y, s_locals.vram_transfer.width,
                 static_cast<u16>(transferred_full_rows), blit_ptr, s_locals.GPUSTAT.set_mask_while_drawing,
                 s_locals.GPUSTAT.check_mask_before_draw);
      blit_ptr += (ZeroExtend32(s_locals.vram_transfer.width) * transferred_full_rows) * sizeof(u16);
    }
    // GP1(00h) discards the unfinished row on v2 GPUs; GP1(01h) writes its held words.
    if (write_partial_row && transferred_width_last_row > 0)
    {
      UpdateVRAM(s_locals.vram_transfer.x, static_cast<u16>(s_locals.vram_transfer.y + transferred_full_rows),
                 static_cast<u16>(transferred_width_last_row), 1, blit_ptr, s_locals.GPUSTAT.set_mask_while_drawing,
                 s_locals.GPUSTAT.check_mask_before_draw);
    }
  }

  s_locals.blit_buffer.clear();
  s_locals.vram_transfer = {};
  s_locals.blitter_state = BlitterState::Idle;
}

void GPU::HandleCopyRectangleVRAMToCPUCommand()
{
  s_locals.fifo.RemoveOne();

  const u32 vram_height = GetAddressableVRAMHeight();
  const u32 vram_height_mask = GetAddressableVRAMHeightMask();
  s_locals.vram_transfer.x = Truncate16(FifoPeek() & VRAM_WIDTH_MASK);
  s_locals.vram_transfer.y = Truncate16((FifoPop() >> 16) & vram_height_mask);
  s_locals.vram_transfer.width = ((Truncate16(FifoPeek()) - 1) & VRAM_WIDTH_MASK) + 1;
  s_locals.vram_transfer.height = ((Truncate16(FifoPop() >> 16) - 1) & VRAM_TRANSFER_HEIGHT_MASK) + 1;

  DEBUG_LOG("Copy rectangle from VRAM to CPU offset=({},{}), size=({},{})", s_locals.vram_transfer.x,
            s_locals.vram_transfer.y, s_locals.vram_transfer.width, s_locals.vram_transfer.height);
  DebugAssert(s_locals.vram_transfer.col == 0 && s_locals.vram_transfer.row == 0);

  // Include the padding pixel for odd pixel counts, and sync the whole addressable height on Y wrap-around.
  const u16 read_width =
    s_locals.vram_transfer.width + (s_locals.vram_transfer.width & s_locals.vram_transfer.height & 1u);
  const bool wraps_y = (static_cast<u32>(s_locals.vram_transfer.y) + s_locals.vram_transfer.height) > vram_height;
  ReadVRAM(s_locals.vram_transfer.x, wraps_y ? 0 : s_locals.vram_transfer.y, read_width,
           wraps_y ? Truncate16(vram_height) : s_locals.vram_transfer.height);

  // Reads invalidate the texture cache like writes and copies do, but the backend doesn't always see them.
  ClearTextureCache();

  if (g_settings.gpu_dump_vram_to_cpu_copies) [[unlikely]]
  {
    // GPUREAD wraps each coordinate independently. Build a contiguous image for the dump helper.
    const u32 width = s_locals.vram_transfer.width;
    const u32 height = s_locals.vram_transfer.height;
    const u32 x = s_locals.vram_transfer.x;
    const u32 first_width = std::min(width, VRAM_WIDTH - x);
    std::vector<u16> pixels(width * height);
    for (u32 row = 0; row < height; row++)
    {
      const u16* src = &g_vram[((s_locals.vram_transfer.y + row) & vram_height_mask) * VRAM_WIDTH];
      u16* dst = &pixels[row * width];
      std::memcpy(dst, src + x, first_width * sizeof(u16));
      std::memcpy(dst + first_width, src, (width - first_width) * sizeof(u16));
    }

    DumpVRAMToFile(fmt::format("{}" FS_OSPATH_SEPARATOR_STR "vram_to_cpu_copy_{}.png", EmuFolders::DataRoot,
                               ++s_locals.vram_to_cpu_dump_id),
                   width, height, sizeof(u16) * width, pixels.data(), true);
  }

  // switch to pixel-by-pixel read state
  s_locals.blitter_state = BlitterState::ReadingVRAM;
  s_locals.command_total_words = 0;

  // toss the entire read in the recorded trace. we might want to change this to mirroring GPUREAD in the future..
  if (s_locals.gpu_dump) [[unlikely]]
    s_locals.gpu_dump->WriteDiscardVRAMRead(s_locals.vram_transfer.width, s_locals.vram_transfer.height);
}

void GPU::HandleCopyRectangleVRAMToVRAMCommand()
{
  s_locals.fifo.RemoveOne();

  const u32 vram_height_mask = GetAddressableVRAMHeightMask();
  const u32 src_x = FifoPeek() & VRAM_WIDTH_MASK;
  const u32 src_y = (FifoPop() >> 16) & vram_height_mask;
  const u32 dst_x = FifoPeek() & VRAM_WIDTH_MASK;
  const u32 dst_y = (FifoPop() >> 16) & vram_height_mask;
  const u32 width = ReplaceZero(FifoPeek() & VRAM_WIDTH_MASK, 0x400);
  const u32 height = ReplaceZero((FifoPop() >> 16) & VRAM_TRANSFER_HEIGHT_MASK, 0x200);

  DEBUG_LOG("Copy rectangle from VRAM to VRAM src=({},{}), dst=({},{}), size=({},{})", src_x, src_y, dst_x, dst_y,
            width, height);

  // Some VRAM copies aren't going to do anything. Most games seem to send a 2x2 VRAM copy at the end of a frame.
  const bool skip_copy =
    width == 0 || height == 0 || (src_x == dst_x && src_y == dst_y && !s_locals.GPUSTAT.set_mask_while_drawing);
  if (!skip_copy)
  {
    GPUBackendCopyVRAMCommand* cmd = GPUBackend::NewCopyVRAMCommand();
    cmd->src_x = static_cast<u16>(src_x);
    cmd->src_y = static_cast<u16>(src_y);
    cmd->dst_x = static_cast<u16>(dst_x);
    cmd->dst_y = static_cast<u16>(dst_y);
    cmd->width = static_cast<u16>(width);
    cmd->height = static_cast<u16>(height);
    cmd->check_mask_before_draw = s_locals.GPUSTAT.check_mask_before_draw;
    cmd->set_mask_while_drawing = s_locals.GPUSTAT.set_mask_while_drawing;
    GPUBackend::PushCommand(cmd);
  }
  else
  {
    // Copies which don't change anything still invalidate the texture cache.
    ClearTextureCache();
  }

  // Measured v2 GPU cost: 1.11 cycles per pixel, plus 24 cycles for each VRAM page opened, one per 128 pixels of a row.
  AddCommandTicks(80 + 24 * height * ((width + VRAM_COPY_PIECE_WIDTH - 1) / VRAM_COPY_PIECE_WIDTH) +
                  (width * height * 10) / 9);

  // Checking the mask bit reads the destination too, which adds a quarter cycle per pixel.
  if (s_locals.GPUSTAT.check_mask_before_draw)
    AddCommandTicks((width * height) / 4);

  EndCommand();
}

void GPU::DrawDebugStateWindow(float scale)
{
  static constexpr const CRTCState& cs = s_locals.crtc_state;
  // Horizontal timings are stored in CPU ticks, which scale with overclocking. Show them in GPU ticks like the
  // registers.
  static constexpr auto unscale = [](TickCount ticks) {
    TickCount remainder = 0;
    return System::UnscaleTicksToOverclock(ticks, &remainder);
  };
  // Unscaling the truncated horizontal total would lose the fractional tick, e.g. NTSC's 3412.5.
  static constexpr auto get_line_ticks = []() {
    const double ticks = static_cast<double>(GetCRTCLineSubTicks()) / static_cast<double>(CRTC_SUBTICKS_PER_TICK);
    return g_settings.cpu_overclock_active ?
             ((ticks * g_settings.cpu_overclock_denominator) / g_settings.cpu_overclock_numerator) :
             ticks;
  };
  static constexpr std::array<const char*, 4> state_strings = {
    {"Idle", "Reading VRAM", "Writing VRAM", "Drawing Polyline"}};
  const char* clock = s_locals.console_is_pal ? (s_locals.GPUSTAT.pal_mode ? "PAL-on-PAL" : "NTSC-on-PAL") :
                                                (s_locals.GPUSTAT.pal_mode ? "PAL-on-NTSC" : "NTSC-on-NTSC");

  const char* standard = s_locals.GPUSTAT.pal_mode ? "PAL" : "NTSC";
  const char* scan_mode = s_locals.GPUSTAT.vertical_interlace ? (s_locals.GPUSTAT.pal_mode ? "576i" : "480i") :
                                                                (s_locals.GPUSTAT.pal_mode ? "288p" : "240p");

  const float left = ImGui::GetCursorPosX();
  const float button_width =
    ImGui::CalcTextSize(ICON_FA_COPY " Copy State").x + ImGui::GetStyle().FramePadding.x * 2.0f;
  ImGui::SetCursorPosX(left + ImGui::GetContentRegionAvail().x - button_width);
  const bool copy_state = ImGui::Button(ICON_FA_COPY " Copy State");
  if (copy_state)
    ImGui::LogToClipboard();

  ImGui::SameLine(left);
  ImGui::PushFont(nullptr, std::ceil(18.0f * scale), 0.0f);
  ImGui::AlignTextToFramePadding();
  ImGui::TextWrapped("%s %s " ICON_EMOJI_MIDDLE_DOT " %u x %u " ICON_EMOJI_MIDDLE_DOT " %u-bit " ICON_EMOJI_MIDDLE_DOT
                     " %.3f Hz " ICON_EMOJI_MIDDLE_DOT " %u%% Usage",
                     standard, scan_mode, cs.display_width, cs.display_height,
                     s_locals.GPUSTAT.display_area_color_depth_24 ? 24 : 15, ComputeVerticalFrequency(),
                     s_locals.last_gpu_busy_pct);
  ImGui::PopFont();
  ImGui::Spacing();

  constexpr ImGuiTableFlags table_flags =
    ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_PadOuterX | ImGuiTableFlags_RowBg;
  static constexpr auto label = [](const char* text) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    color.w *= 0.7f;
    ImGui::TextColored(color, "%s", text);
    ImGui::TableNextColumn();
  };

  static constexpr auto flag = [](const char* text, bool value) {
    label(text);
    ImGui::TextUnformatted(value ? "Enabled" : "Disabled");
  };

  ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(10.0f * scale, ImGui::GetStyle().CellPadding.y));
  ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, ImVec4(1.0f, 1.0f, 1.0f, 0.035f));
  if (!ImGui::BeginTable("layout", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV))
  {
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (copy_state)
      ImGui::LogFinish();

    return;
  }

  ImGui::TableNextRow();
  ImGui::TableSetColumnIndex(0);
  ImGui::SeparatorText("Drawing");
  if (ImGui::BeginTable("drawing", 2, table_flags))
  {
    label("Blitter state");
    ImGui::TextUnformatted(state_strings[static_cast<u8>(s_locals.blitter_state)]);
    label("Drawing area (inclusive)");
    ImGui::Text("(%u, %u) - (%u, %u)", s_locals.drawing_area.left, s_locals.drawing_area.top,
                s_locals.drawing_area.right, s_locals.drawing_area.bottom);
    label("Drawing offset");
    ImGui::Text("(%d, %d)", s_locals.drawing_offset.x, s_locals.drawing_offset.y);
    label("Semi-transparency");
    static constexpr std::array<const char*, 4> transparency_modes = {{"B/2 + F/2", "B + F", "B - F", "B + F/4"}};
    ImGui::TextUnformatted(transparency_modes[static_cast<u8>(s_locals.draw_mode_reg.transparency_mode.GetValue())]);
    flag("Dithering", s_locals.GPUSTAT.dither_enable);
    flag("Draw to displayed field", s_locals.GPUSTAT.draw_to_displayed_field);
    flag("Set mask bit", s_locals.GPUSTAT.set_mask_while_drawing);
    flag("Check mask bit", s_locals.GPUSTAT.check_mask_before_draw);
    flag("Reverse flag", s_locals.GPUSTAT.reverse_flag);
    ImGui::Text("VRAM Size: %u MB, Upper Bank %s", s_locals.enable_2mb_vram ? 2u : 1u,
                s_locals.upper_vram_active ? "Enabled" : "Disabled");
    ImGui::EndTable();
  }

  ImGui::SeparatorText("Texture");
  if (ImGui::BeginTable("texture", 2, table_flags))
  {
    label("Texture page");
    ImGui::Text("(%u, %u)", s_locals.draw_mode_reg.GetTexturePageBaseX(), s_locals.draw_mode_reg.GetTexturePageBaseY());
    flag("Texture page upper bank", s_locals.GPUSTAT.texture_page_y_base_2);
    label("Texture format");
    static constexpr std::array<const char*, 4> texture_modes = {
      {"4-bit indexed", "8-bit indexed", "16-bit direct", "Reserved (16-bit)"}};
    ImGui::TextUnformatted(texture_modes[static_cast<u8>(s_locals.draw_mode_reg.texture_mode.GetValue())]);
    label("CLUT");
    if (s_locals.current_clut_reg_bits != std::numeric_limits<u32>::max())
    {
      const GPUTexturePaletteReg palette = DecodeTexturePalette(Truncate16(s_locals.current_clut_reg_bits));
      ImGui::Text("(%u, %u) %u-bit", palette.GetXBase(), palette.GetYBase(),
                  (s_locals.current_clut_upper_reg_bits == s_locals.current_clut_reg_bits) ? 8 : 4);
    }
    else
    {
      ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "Invalid");
    }
    label("Window AND (X / Y)");
    ImGui::Text("0x%02X / 0x%02X", s_locals.texture_window.and_x, s_locals.texture_window.and_y);
    label("Window OR (X / Y)");
    ImGui::Text("0x%02X / 0x%02X", s_locals.texture_window.or_x, s_locals.texture_window.or_y);
    ImGui::EndTable();
  }

  ImGui::SeparatorText("Timing");
  if (ImGui::BeginTable("timing", 2, table_flags))
  {
    label("Clock");
    ImGui::TextUnformatted(clock);
    flag("PAL mode", s_locals.GPUSTAT.pal_mode);
    label("Horizontal frequency");
    ImGui::Text("%.3f kHz", ComputeHorizontalFrequency() / 1000.0f);
    label("Vertical frequency");
    ImGui::Text("%.3f Hz", ComputeVerticalFrequency());
    label("Dot clock divider");
    ImGui::Text("%u", cs.dot_clock_divider);
    label("Horizontal total");
    ImGui::Text("%.1f ticks (%u dots)", get_line_ticks(), static_cast<u32>(get_line_ticks() / cs.dot_clock_divider));
    label("Vertical total");
    ImGui::Text("%u lines", cs.vertical_total);
    flag("Interlace", s_locals.GPUSTAT.vertical_interlace);
    label("Current field");
    ImGui::TextUnformatted(cs.interlaced_field ? "Odd" : "Even");
    label("Current scanline");
    ImGui::Text("%u (tick %u)", cs.current_scanline, unscale(cs.current_tick_in_scanline));
    label("Displaying odd lines");
    ImGui::TextUnformatted(cs.active_line_lsb ? "Yes" : "No");
    ImGui::EndTable();
  }

  ImGui::TableSetColumnIndex(1);
  ImGui::SeparatorText("Signals");
  if (ImGui::BeginTable("signals", 2, table_flags))
  {
    label("Interrupt request");
    ImGui::TextUnformatted(s_locals.GPUSTAT.interrupt_request ? "Asserted" : "Clear");
    label("DMA request");
    ImGui::TextUnformatted(s_locals.GPUSTAT.dma_data_request ? "Asserted" : "Clear");
    ImGui::EndTable();
  }

  ImGui::SeparatorText("Display");
  if (ImGui::BeginTable("display", 2, table_flags))
  {
    flag("Display output", !s_locals.GPUSTAT.display_disable);
    label("Color depth");
    ImGui::Text("%u-bit", s_locals.GPUSTAT.display_area_color_depth_24 ? 24 : 15);
    label("VRAM start");
    ImGui::Text("(%u, %u)", cs.regs.X.GetValue(), cs.regs.Y.GetValue());
    label("Resolution");
    ImGui::Text("%u x %u", cs.display_width, cs.display_height);
    label("Cropping");
    ImGui::TextUnformatted(Settings::GetDisplayCropModeName(g_settings.display_crop_mode));
    label("Display origin");
    ImGui::Text("(%u, %u)", cs.display_origin_left, cs.display_origin_top);
    label("Visible VRAM portion");
    ImGui::Text("%u x %u at (%u, %u)", cs.display_vram_width, cs.display_vram_height, cs.display_vram_left,
                cs.display_vram_top);
    label("Padding (L / T / R / B)");
    ImGui::Text("%u / %u / %d / %d", cs.display_origin_left, cs.display_origin_top,
                cs.display_width - cs.display_vram_width - cs.display_origin_left,
                cs.display_height - cs.display_vram_height - cs.display_origin_top);
    ImGui::EndTable();
  }

  const GSVector4i configured(cs.regs.X1.GetValue(), cs.regs.Y1.GetValue(), cs.regs.X2.GetValue(),
                              cs.regs.Y2.GetValue());
  const GSVector4i output(unscale(cs.horizontal_display_start), cs.vertical_display_start,
                          unscale(cs.horizontal_display_end), cs.vertical_display_end);
  const GSVector4i visible(cs.horizontal_visible_start, cs.vertical_visible_start, cs.horizontal_visible_end,
                           cs.vertical_visible_end);
  ImGui::SeparatorText("Display ranges");
  if (ImGui::BeginTable("ranges", 4, table_flags))
  {
    ImGui::TableSetupColumn("Range");
    ImGui::TableSetupColumn("H ticks");
    ImGui::TableSetupColumn("H dots");
    ImGui::TableSetupColumn("V lines");
    ImGui::TableHeadersRow();
    static constexpr auto range_row = [](const char* text, const GSVector4i& rect) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(text);
      ImGui::TableNextColumn();
      ImGui::Text("%d-%d", rect.x, rect.z);
      ImGui::TableNextColumn();
      ImGui::Text("%u-%u", rect.x / cs.dot_clock_divider, rect.z / cs.dot_clock_divider);
      ImGui::TableNextColumn();
      ImGui::Text("%d-%d", rect.y, rect.w);
    };
    range_row("Configured", configured);
    range_row("Output", output);
    range_row("Visible", visible);
    ImGui::EndTable();
  }
  if (copy_state)
    ImGui::LogFinish();

  {
    ImGui::Spacing();

    ImDrawList* const dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 size(ImGui::GetContentRegionAvail().x, 140.0f * scale);
    dl->AddRectFilled(origin, origin + size, ImGui::GetColorU32(ImGuiCol_FrameBg));
    static constexpr auto draw_range = [](ImDrawList* const dl, float scale, const ImVec2& origin, const ImVec2& size,
                                          const GSVector4i& rect, ImU32 color, float thickness) {
      const float horizontal_total = static_cast<float>(get_line_ticks());
      const ImVec2 start(origin.x + size.x * std::clamp(static_cast<float>(rect.x) / horizontal_total, 0.0f, 1.0f),
                         origin.y + size.y * std::clamp(static_cast<float>(rect.y) / cs.vertical_total, 0.0f, 1.0f));
      const ImVec2 end(origin.x + size.x * std::clamp(static_cast<float>(rect.z) / horizontal_total, 0.0f, 1.0f),
                       origin.y + size.y * std::clamp(static_cast<float>(rect.w) / cs.vertical_total, 0.0f, 1.0f));
      dl->AddRect(start, end, color, 0.0f, thickness * scale);
    };

    static constexpr ImU32 configured_color = IM_COL32(234, 190, 100, 255);
    static constexpr ImU32 output_color = IM_COL32(110, 175, 235, 255);
    static constexpr ImU32 visible_color = IM_COL32(120, 215, 165, 255);

    // Different outline widths keep coincident ranges visible.
    draw_range(dl, scale, origin, size, output, output_color, 5.0f);
    draw_range(dl, scale, origin, size, configured, configured_color, 3.0f);
    draw_range(dl, scale, origin, size, visible, visible_color, 1.0f);

    ImGui::Dummy(size);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(configured_color), "Configured");
    ImGui::SameLine();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(output_color), "Output");
    ImGui::SameLine();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(visible_color), "Visible");
  }
  ImGui::EndTable();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar();
}

GPUDump::Recorder* GPU::GetGPUDump()
{
  return s_locals.gpu_dump.get();
}

bool GPU::StartRecordingGPUDump(const char* path, u32 num_frames /* = 1 */)
{
  if (s_locals.gpu_dump)
    StopRecordingGPUDump();

  // if we're not dumping forever, compute the frame count based on the internal fps
  // +1 because we want to actually see the buffer swap...
  if (num_frames != 0)
  {
    num_frames =
      std::max(num_frames, static_cast<u32>(static_cast<float>(num_frames + 1) *
                                            std::ceil(PerformanceCounters::GetVPS() / PerformanceCounters::GetFPS())));
  }

  // ensure vram is up to date
  ReadVRAM(0, 0, VRAM_WIDTH, Truncate16(GetVRAMHeight()));

  std::string osd_key = fmt::format("GPUDump_{}", Path::GetFileName(path));
  Error error;
  s_locals.gpu_dump = GPUDump::Recorder::Create(path, System::GetGameSerial(), num_frames, &error);
  if (!s_locals.gpu_dump)
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Error, std::move(osd_key), ICON_EMOJI_CAMERA_WITH_FLASH,
      fmt::format("{}\n{}", TRANSLATE_SV("GPU", "Failed to start GPU trace:"), error.GetDescription()));
    return false;
  }

  Host::AddIconOSDMessage(
    OSDMessageType::Quick, std::move(osd_key), ICON_EMOJI_CAMERA_WITH_FLASH,
    (num_frames != 0) ?
      fmt::format(TRANSLATE_FS("GPU", "Saving {0} frame GPU trace to '{1}'."), num_frames, Path::GetFileName(path)) :
      fmt::format(TRANSLATE_FS("GPU", "Saving multi-frame frame GPU trace to '{1}'."), num_frames,
                  Path::GetFileName(path)));

  // save screenshot to same location to identify it
  GPUBackend::RenderScreenshotToFile(Path::ReplaceExtension(path, "png"), DisplayScreenshotMode::ScreenResolution, 85,
                                     false, nullptr, nullptr);
  return true;
}

void GPU::StopRecordingGPUDump()
{
  if (!s_locals.gpu_dump)
    return;

  Error error;
  if (!s_locals.gpu_dump->Close(&error))
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Error, "GPUDump", ICON_EMOJI_CAMERA_WITH_FLASH,
      fmt::format("{}\n{}", TRANSLATE_SV("GPU", "Failed to close GPU trace:"), error.GetDescription()));
    s_locals.gpu_dump.reset();
    return;
  }

  // Are we compressing the dump?
  const GPUDumpCompressionMode compress_mode =
    Settings::ParseGPUDumpCompressionMode(
      Core::GetTinyStringSettingValue(Settings::GPU_SECTION_NAME, "DumpCompressionMode"))
      .value_or(Settings::DEFAULT_GPU_DUMP_COMPRESSION_MODE);
  std::string osd_key = fmt::format("GPUDump_{}", Path::GetFileName(s_locals.gpu_dump->GetPath()));
  if (compress_mode == GPUDumpCompressionMode::Disabled)
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Info, "GPUDump", ICON_EMOJI_CAMERA_WITH_FLASH,
      fmt::format(TRANSLATE_FS("GPU", "Saved GPU trace to '{}'."), Path::GetFileName(s_locals.gpu_dump->GetPath())));
    s_locals.gpu_dump.reset();
    return;
  }

  std::string source_path = s_locals.gpu_dump->GetPath();
  s_locals.gpu_dump.reset();

  Host::AddIconOSDMessage(
    OSDMessageType::Persistent, osd_key, ICON_EMOJI_CAMERA_WITH_FLASH,
    fmt::format(TRANSLATE_FS("GPU", "Compressing GPU trace '{}'..."), Path::GetFileName(source_path)));
  Host::QueueAsyncTask([compress_mode, source_path = std::move(source_path), osd_key = std::move(osd_key)]() mutable {
    Error error;
    if (GPUDump::Recorder::Compress(source_path, compress_mode, &error))
    {
      Host::AddIconOSDMessage(
        OSDMessageType::Info, std::move(osd_key), ICON_EMOJI_CAMERA_WITH_FLASH,
        fmt::format(TRANSLATE_FS("GPU", "Saved GPU trace to '{}'."), Path::GetFileName(source_path)));
    }
    else
    {
      Host::AddIconOSDMessage(
        OSDMessageType::Error, std::move(osd_key), ICON_EMOJI_CAMERA_WITH_FLASH,
        fmt::format("{}\n{}",
                    SmallString::from_format(TRANSLATE_FS("GPU", "Failed to save GPU trace to '{}':"),
                                             Path::GetFileName(source_path)),
                    error.GetDescription()));
    }
  });
}

void GPU::WriteCurrentVideoModeToDump(GPUDump::Recorder* dump)
{
  dump->WriteGP1Command(GP1Command::SetDisplayDisable, BoolToUInt32(s_locals.GPUSTAT.display_disable));
  dump->WriteGP1Command(GP1Command::SetDisplayStartAddress, s_locals.crtc_state.regs.display_address_start);
  dump->WriteGP1Command(GP1Command::SetHorizontalDisplayRange, s_locals.crtc_state.regs.horizontal_display_range);
  dump->WriteGP1Command(GP1Command::SetVerticalDisplayRange, s_locals.crtc_state.regs.vertical_display_range);
  dump->WriteGP1Command(GP1Command::SetVRAMSize, BoolToUInt32(s_locals.upper_vram_active));

  // display mode
  GP1SetDisplayMode dispmode = {};
  dispmode.horizontal_resolution_1 = s_locals.GPUSTAT.horizontal_resolution_1.GetValue();
  dispmode.vertical_resolution = s_locals.GPUSTAT.vertical_resolution.GetValue();
  dispmode.pal_mode = s_locals.GPUSTAT.pal_mode.GetValue();
  dispmode.display_area_color_depth = s_locals.GPUSTAT.display_area_color_depth_24.GetValue();
  dispmode.vertical_interlace = s_locals.GPUSTAT.vertical_interlace.GetValue();
  dispmode.horizontal_resolution_2 = s_locals.GPUSTAT.horizontal_resolution_2.GetValue();
  dispmode.reverse_flag = s_locals.GPUSTAT.reverse_flag.GetValue();
  dump->WriteGP1Command(GP1Command::SetDisplayMode, dispmode.bits);

  // texture window/texture page
  dump->WriteGP0Packet((0xE1u << 24) | ZeroExtend32(s_locals.draw_mode_reg.bits));
  dump->WriteGP0Packet((0xE2u << 24) | s_locals.texture_window_reg);

  // drawing area
  dump->WriteGP0Packet((0xE3u << 24) | static_cast<u32>(s_locals.drawing_area.left) |
                       (static_cast<u32>(s_locals.drawing_area.top) << 10));
  dump->WriteGP0Packet((0xE4u << 24) | static_cast<u32>(s_locals.drawing_area.right) |
                       (static_cast<u32>(s_locals.drawing_area.bottom) << 10));

  // drawing offset
  dump->WriteGP0Packet((0xE5u << 24) | (static_cast<u32>(s_locals.drawing_offset.x) & 0x7FFu) |
                       ((static_cast<u32>(s_locals.drawing_offset.y) & 0x7FFu) << 11));

  // mask bit
  dump->WriteGP0Packet((0xE6u << 24) | BoolToUInt32(s_locals.GPUSTAT.set_mask_while_drawing) |
                       (BoolToUInt32(s_locals.GPUSTAT.check_mask_before_draw) << 1));
}

void GPU::ProcessGPUDumpPacket(GPUDump::PacketType type, const std::span<const u32> data)
{
  const auto execute_all_commands = []() {
    do
    {
      s_locals.pending_command_ticks = 0;
      s_locals.dreq_hold_ticks = 0;
      s_locals.command_tick_event.Deactivate();
      ExecuteCommands();
    } while (s_locals.pending_command_ticks > 0);
  };

  switch (type)
  {
    case GPUDump::PacketType::GPUPort0Data:
    {
      if (data.empty()) [[unlikely]]
      {
        WARNING_LOG("Empty GPU dump GP0 packet!");
        return;
      }

      if (data.size() == 1) [[unlikely]]
      {
        // direct GP0 write
        WriteRegister(0, data[0]);
        execute_all_commands();
      }
      else
      {
        // don't overflow the fifo...
        size_t current_word = 0;
        while (current_word < data.size())
        {
          // normally this would be constrained to the "real" fifo size, but VRAM updates also go through here
          // it's easier to just push everything in and execute
          const u32 block_size = std::min(s_locals.fifo.GetSpace(), static_cast<u32>(data.size() - current_word));
          if (block_size == 0)
          {
            ERROR_LOG("FIFO overflow while processing dump packet of {} words", data.size());
            break;
          }

          for (u32 i = 0; i < block_size; i++)
            s_locals.fifo.Push(ZeroExtend64(data[current_word++]));

          execute_all_commands();
          ;
        }
      }
    }
    break;

    case GPUDump::PacketType::GPUPort1Data:
    {
      if (data.size() != 1) [[unlikely]]
      {
        WARNING_LOG("Incorrectly-sized GPU dump GP1 packet: {} words", data.size());
        return;
      }

      WriteRegister(4, data[0]);
    }
    break;

    case GPUDump::PacketType::VSyncEvent:
    {
      // don't play silly buggers with events
      execute_all_commands();

      // we _should_ be using the tick count for the event, but it breaks with looping.
      // instead, just add a fixed amount. The line counter doesn't move, so it can't run on past the field.
      const TickCount system_ticks_per_frame = CRTCSubTicksToSystemTicks(
        GetCRTCLineSubTicks() * s_locals.crtc_state.vertical_total - u64(s_locals.crtc_state.fractional_ticks));
      s_locals.crtc_state.fractional_ticks =
        SystemTicksToCRTCTicks(system_ticks_per_frame, s_locals.crtc_state.fractional_ticks).second;
      TimingEvents::SetGlobalTickCounter(TimingEvents::GetGlobalTickCounter() +
                                         static_cast<GlobalTicks>(system_ticks_per_frame));

      // consume the ticks without running the CRTC, otherwise the next sync would raise another vblank
      s_locals.crtc_tick_event.m_last_run_time = TimingEvents::GetGlobalTickCounter();
      System::IncrementFrameNumber();
      UpdateDisplay(true);
      System::FrameDone();
    }
    break;

    default:
      break;
  }
}
