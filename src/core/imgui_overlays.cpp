// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "imgui_overlays.h"
#include "cdrom.h"
#include "controller.h"
#include "core.h"
#include "cpu_core_private.h"
#include "dma.h"
#include "fullscreenui.h"
#include "fullscreenui_widgets.h"
#include "gpu.h"
#include "gpu_backend.h"
#include "gte.h"
#include "host.h"
#include "mdec.h"
#include "performance_counters.h"
#include "settings.h"
#include "sio.h"
#include "spu.h"
#include "system.h"
#include "timers.h"
#include "video_presenter.h"
#include "video_thread.h"

#include "util/gpu_device.h"
#include "util/imgui_animated.h"
#include "util/imgui_manager.h"
#include "util/input_manager.h"
#include "util/media_capture.h"
#include "util/translation.h"

#include "common/align.h"
#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/gsvector.h"
#include "common/log.h"
#include "common/string_util.h"
#include "common/thirdparty/SmallVector.h"
#include "common/time_helpers.h"
#include "common/timer.h"

#include "IconsEmoji.h"
#include "IconsPromptFont.h"
#include "fmt/chrono.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <ranges>
#include <span>

LOG_CHANNEL(ImGuiManager);

namespace ImGuiManager {

static constexpr float FIXED_BOLD_WEIGHT = 700.0f;
static constexpr ImU32 PANEL_VALUE_COLOR = IM_COL32(255, 255, 255, 255);
static constexpr ImU32 PANEL_LABEL_COLOR = IM_COL32(190, 199, 210, 255);
static constexpr ImU32 OUTLINED_LABEL_COLOR = IM_COL32(215, 221, 229, 255);
static constexpr ImU32 PANEL_BACKGROUND_COLOR = IM_COL32(10, 14, 20, 180);

namespace {

struct InputOverlayState
{
  static constexpr u32 MAX_BINDS = 32;

  struct PadState
  {
    ControllerType ctype;
    u8 port;
    u8 slot;
    bool multitap;
    u32 icon_color;
    float bind_state[MAX_BINDS];
  };

  std::array<PadState, NUM_CONTROLLER_AND_CARD_PORTS> pads;
  u32 num_active_pads = 0;
};

struct InputOverlayStateUpdateBuffer
{
  u32 num_active_pads = 0;
  InputOverlayState::PadState pads[0];
};

struct DebugWindowInfo
{
  const char* name;
  const char* window_title;
  const char* icon_name;
  void (*draw_func)(float);
  u32 default_width;
  u32 default_height;
};

struct PerformancePanel
{
  ImDrawList* dl;
  ImFont* font;
  FullscreenUI::TextStyle label_style;
  FullscreenUI::TextStyle value_style;
  float char_width;
  float row_height;
  float left;
  float right;
  float top;
  float position_y;
};

} // namespace

static void BeginPanelGroup(PerformancePanel& panel);
static void DrawPanelRow(PerformancePanel& panel, FullscreenUI::InlineRun& run, float height);
static void DrawPanelStats(PerformancePanel& panel, const PerformanceStatList& stats, u32 num_columns = 2);
static void DrawPanelProcessors(PerformancePanel& panel);
static int GetFPSPrecision(float vps);
static void DrawPanelFrameTimes(PerformancePanel& panel);
static void DrawPanelGraph(PerformancePanel& panel, const char* label, std::string_view current, ImU32 color,
                           const PerformanceCounters::FrameTimeHistory& history, int range_precision, float target,
                           float min_extent);
static void DrawStatusIndicators(ImDrawList* dl, float& position_y, ImFont* font, float size, float rbounds,
                                 SmallStringBase& text, bool paused);
static void DrawPerformanceOverlay(const GPUBackend* gpu, float& position_y, float scale, float margin, float spacing);
static void DrawMediaCaptureOverlay(float& position_y, float margin, float spacing);
static void DrawEnhancementsOverlay(const GPUBackend* gpu);
static void DrawInputsOverlay();
static void DrawRewindOverlay();
static void UpdateInputOverlay(void* buffer);

static constexpr size_t NUM_DEBUG_WINDOWS = 8;
static constexpr const std::array<DebugWindowInfo, NUM_DEBUG_WINDOWS> s_debug_window_info = {{
  {"Freecam", "Free Camera", ":icons/applications-system.png", &GTE::DrawFreecamWindow, 510, 500},
  {"SPU", "SPU State", ":icons/applications-system.png", &SPU::DrawDebugStateWindow, 1100, 745},
  {"CDROM", "CD-ROM State", ":icons/applications-system.png", &CDROM::DrawDebugWindow, 1050, 650},
  {"GPU", "GPU State", ":icons/applications-system.png", &GPU::DrawDebugStateWindow, 1000, 650},
  {"DMA", "DMA State", ":icons/applications-system.png", &DMA::DrawDebugStateWindow, 1160, 215},
  {"MDEC", "MDEC State", ":icons/applications-system.png", &MDEC::DrawDebugStateWindow, 900, 370},
  {"Timers", "Timers State", ":icons/applications-system.png", &Timers::DrawDebugStateWindow, 800, 315},
  {"SIO", "SIO State", ":icons/applications-system.png", &SIO::DrawDebugStateWindow, 800, 480},
}};
static std::array<ImGuiManager::AuxiliaryRenderWindowState, NUM_DEBUG_WINDOWS> s_debug_window_state = {};

static InputOverlayState s_input_overlay_state = {};

} // namespace ImGuiManager

u8 ImGuiManager::SerializeDebugWindowVisibility(SettingsAccessor& intf, u8 debug_window_visibility)
{
  for (size_t i = 0; i < NUM_DEBUG_WINDOWS; i++)
  {
    const DebugWindowInfo& info = s_debug_window_info[i];
    const u8 bit = static_cast<u8>(1u << i);
    const bool enabled = intf.Bool((debug_window_visibility & bit) != 0, Settings::DEBUG_WINDOWS_SECTION_NAME,
                                   info.name, false, SettingFlags::NoCopy);
    debug_window_visibility = enabled ? (debug_window_visibility | bit) : (debug_window_visibility & ~bit);
  }

  return debug_window_visibility;
}

bool ImGuiManager::IsCDROMDebugWindowVisible(u8 debug_window_visibility)
{
  return ((debug_window_visibility & (1u << 2)) != 0);
}

bool ImGuiManager::IsSPUDebugWindowVisible(u8 debug_window_visibility)
{
  return ((debug_window_visibility & (1u << 1)) != 0);
}

bool ImGuiManager::IsGPUDebugWindowVisible(u8 debug_window_visibility)
{
  return ((debug_window_visibility & (1u << 3)) != 0);
}

bool ImGuiManager::UpdateDebugWindowConfig(u8 debug_window_visibility)
{
  bool was_changed = false;

  for (size_t i = 0; i < NUM_DEBUG_WINDOWS; i++)
  {
    AuxiliaryRenderWindowState& state = s_debug_window_state[i];
    const DebugWindowInfo& info = s_debug_window_info[i];

    const bool current = (state.window_handle != nullptr);
    const bool enabled = ((debug_window_visibility & (1u << i)) != 0);
    if (enabled == current)
      continue;

    if (!enabled)
    {
      DestroyAuxiliaryRenderWindow(&state, Settings::DEBUG_WINDOWS_SECTION_NAME, info.name);
    }
    else
    {
      Error error;
      if (!CreateAuxiliaryRenderWindow(&state, info.window_title, info.icon_name, Settings::DEBUG_WINDOWS_SECTION_NAME,
                                       info.name, info.default_width, info.default_height, &error))
      {
        ERROR_LOG("Failed to create aux render window for {}: {}", info.name, error.GetDescription());
      }
      else
      {
        was_changed = true;
      }
    }
  }

  return was_changed;
}

void ImGuiManager::RenderDebugWindows()
{
  for (size_t i = 0; i < NUM_DEBUG_WINDOWS; i++)
  {
    AuxiliaryRenderWindowState& state = s_debug_window_state[i];
    if (!state.window_handle)
      continue;

    if (!RenderAuxiliaryRenderWindow(&state, s_debug_window_info[i].draw_func))
    {
      // window was closed, destroy it and update the configuration
      const DebugWindowInfo& info = s_debug_window_info[i];
      DestroyAuxiliaryRenderWindow(&state, Settings::DEBUG_WINDOWS_SECTION_NAME, info.name);
      Core::SetBaseBoolSettingValue(Settings::DEBUG_WINDOWS_SECTION_NAME, info.name, false);
      Host::CommitBaseSettingChanges();
    }
  }
}

void ImGuiManager::DestroyAllDebugWindows()
{
  for (size_t i = 0; i < NUM_DEBUG_WINDOWS; i++)
  {
    AuxiliaryRenderWindowState& state = s_debug_window_state[i];
    if (!state.window_handle)
      continue;

    ImGuiManager::DestroyAuxiliaryRenderWindow(&state, Settings::DEBUG_WINDOWS_SECTION_NAME,
                                               s_debug_window_info[i].name);
  }
}

void ImGuiManager::RenderTextOverlays(const GPUBackend* gpu)
{
  // Don't draw anything with loading screen or FSUI open, it'll be nonsensical.
  if (FullscreenUI::IsLoadingScreenOpen() || FullscreenUI::HasActiveOrPendingWindow())
    return;

  const bool paused = VideoThread::IsSystemPaused();

  const float scale = ImGuiManager::GetGlobalScale();
  const float margin = ImGuiManager::GetScreenMargin();
  const float spacing = ImCeil(5.0f * scale);
  float position_y = margin;
  DrawPerformanceOverlay(gpu, position_y, scale, margin, spacing);
  DrawMediaCaptureOverlay(position_y, margin, spacing);

  if (g_gpu_settings.display_show_enhancements && !paused)
    DrawEnhancementsOverlay(gpu);

  // Inputs aren't updated while rewinding, and would be underneath the panel.
  if (System::IsRewinding())
    DrawRewindOverlay();
  else if (g_gpu_settings.display_show_inputs && !paused)
    DrawInputsOverlay();
}

void ImGuiManager::DrawStatusIndicators(ImDrawList* dl, float& position_y, ImFont* font, float size, float rbounds,
                                        SmallStringBase& text, bool paused)
{
  text.clear();
  if (GTE::IsFreecamEnabled())
    text.append(ICON_EMOJI_MAGNIFIYING_GLASS_TILTED_LEFT " ");

  if (paused)
  {
    text.append(ICON_EMOJI_PAUSE);
  }
  else
  {
    const bool rewinding = System::IsRewinding();
    if (rewinding || System::IsFastForwardEnabled() || System::IsTurboEnabled())
      text.append(rewinding ? ICON_EMOJI_FAST_REVERSE : ICON_EMOJI_FAST_FORWARD);
  }

  if (!text.empty() && text.back() == ' ')
    text.pop_back();

  if (text.empty())
    return;

  constexpr ImU32 color = IM_COL32(255, 255, 255, 255);
  constexpr float default_weight = 0.0f;
  const ImVec2 text_size = font->CalcTextSizeA(size, default_weight, FLT_MAX, 0.0f, IMSTR_START_END(text));

  const ImVec2 position = ImVec2(rbounds - text_size.x, position_y);
  dl->AddText(font, size, default_weight, position, color, IMSTR_START_END(text), 0.0f, nullptr);

  position_y += text_size.y;
}

void ImGuiManager::BeginPanelGroup(PerformancePanel& panel)
{
  if (panel.position_y != panel.top)
    panel.position_y += OSDScale(5.0f);
}

void ImGuiManager::DrawPanelRow(PerformancePanel& panel, FullscreenUI::InlineRun& run, float height)
{
  run.Draw(panel.dl, ImRect(panel.left, panel.position_y, panel.right, panel.position_y + height));
  panel.position_y += height;
}

void ImGuiManager::DrawPanelStats(PerformancePanel& panel, const PerformanceStatList& stats, u32 num_columns)
{
  const float column_spacing = panel.char_width * 2.0f;
  const float column_stride = (panel.right - panel.left + column_spacing) / static_cast<float>(num_columns);
  for (u32 i = 0; i < stats.size(); i++)
  {
    const u32 column = i % num_columns;
    const float x = panel.left + static_cast<float>(column) * column_stride;

    FullscreenUI::InlineRun run(panel.char_width, panel.font);
    run.Text(panel.label_style, stats[i].label);
    run.Fill();
    run.Text(panel.value_style, stats[i].value);
    run.Draw(panel.dl,
             ImRect(x, panel.position_y, x + column_stride - column_spacing, panel.position_y + panel.row_height));

    if (column == (num_columns - 1) || i == (stats.size() - 1))
      panel.position_y += panel.row_height;
  }
}

void ImGuiManager::DrawPanelProcessors(PerformancePanel& panel)
{
  struct Processor
  {
    const char* label;
    float usage;
    float time;
  };
  llvm::SmallVector<Processor, 4> processors;

  if (g_gpu_settings.display_show_cpu_usage)
  {
    processors.emplace_back("Core", PerformanceCounters::GetCoreThreadUsage(),
                            PerformanceCounters::GetCoreThreadAverageTime());
    if (g_gpu_settings.gpu_use_thread)
    {
      processors.emplace_back("Video", PerformanceCounters::GetVideoThreadUsage(),
                              PerformanceCounters::GetVideoThreadAverageTime());
    }
    if (const MediaCapture* cap = System::GetMediaCapture())
      processors.emplace_back("Capture", cap->GetCaptureThreadUsage(), cap->GetCaptureThreadTime());
  }
  if (g_gpu_settings.display_show_gpu_usage && g_gpu_device->IsGPUTimingEnabled())
    processors.emplace_back("GPU", PerformanceCounters::GetGPUUsage(), PerformanceCounters::GetGPUAverageTime());

  if (processors.empty())
    return;

  BeginPanelGroup(panel);

  size_t label_length = 0;
  for (const Processor& processor : processors)
    label_length = std::max(label_length, std::strlen(processor.label));

  const float bar_height = OSDScale(4.0f);
  for (const Processor& processor : processors)
  {
    ImU32 usage_color = PANEL_VALUE_COLOR;
    ImU32 bar_color = PANEL_LABEL_COLOR;
    if (processor.usage >= 95.0f)
      usage_color = bar_color = IM_COL32(255, 100, 100, 255);
    else if (processor.usage >= 80.0f)
      usage_color = bar_color = IM_COL32(255, 220, 100, 255);

    // The bar takes up the space between the label and usage.
    FullscreenUI::InlineRun run(panel.char_width, panel.font);
    run.TextFmt(panel.label_style, "{:<{}} ", processor.label, label_length);
    const u32 bar_index = run.Fill();

    // Some values, such as GPU (and even CPU to some extent) can be out of phase with the wall clock,
    // which the processor time is divided by to get a utilization percentage. Let's clamp it at 100%,
    // so that people don't get confused, and remove the decimal places when it's there while we're at it.
    if (processor.usage >= 99.95f)
      run.Text(panel.value_style.WithColor(usage_color), " 100%");
    else
      run.TextFmt(panel.value_style.WithColor(usage_color), "{:>4.1f}%", processor.usage);

    run.TextFmt(panel.label_style, "{:>5.2f} ms", processor.time);
    DrawPanelRow(panel, run, panel.row_height);

    const ImRect& bar_rect = run.GetItemRect(bar_index);
    const float bar_top = bar_rect.Min.y + std::floor((bar_rect.GetHeight() - bar_height) * 0.5f);
    const float bar_fill = bar_rect.GetWidth() * std::clamp(processor.usage / 100.0f, 0.0f, 1.0f);
    const float bar_rounding = bar_height * 0.5f;
    panel.dl->AddRectFilled(ImVec2(bar_rect.Min.x, bar_top), ImVec2(bar_rect.Max.x, bar_top + bar_height),
                            IM_COL32(255, 255, 255, 40), bar_rounding);
    panel.dl->AddRectFilled(ImVec2(bar_rect.Min.x, bar_top), ImVec2(bar_rect.Min.x + bar_fill, bar_top + bar_height),
                            bar_color, bar_rounding);
  }
}

int ImGuiManager::GetFPSPrecision(float vps)
{
  return (vps < 100.0f) ? 2 : ((vps < 1000.0f) ? 1 : 0);
}

void ImGuiManager::DrawPanelFrameTimes(PerformancePanel& panel)
{
  // There's only one sample per game frame when skipping duplicates, which won't match the video frame rate.
  // Duplicates aren't skipped with subframes.
  const bool skipping_duplicates =
    g_settings.display_skip_presenting_duplicate_frames && VideoPresenter::GetRequestedSubframeCount() == 0;
  const float target_vps = System::GetVideoFrameRate() * System::GetTargetSpeed(); // NOTE: Racey read.
  const bool has_target = (target_vps > 0.0f && !skipping_duplicates);

  BeginPanelGroup(panel);
  DrawPanelGraph(panel, "Frame time", TinyString::from_format("{:.2f} ms", PerformanceCounters::GetAverageFrameTime()),
                 IM_COL32(126, 216, 255, 255), PerformanceCounters::GetFrameTimeHistory(), 1,
                 has_target ? (1000.0f / target_vps) : 0.0f, 0.0f);

  // Don't zoom in on the FPS dropping to zero when the game stops drawing new frames.
  const int fps_precision = GetFPSPrecision(PerformanceCounters::GetVPS());
  DrawPanelGraph(
    panel, "Frame rate", TinyString::from_format("{:.{}f} FPS", PerformanceCounters::GetFPS(), fps_precision),
    IM_COL32(128, 235, 177, 255), PerformanceCounters::GetGameFPSHistory(), std::max(fps_precision - 1, 0), 0.0f, 5.0f);

  // The line is usually in the middle of the graph, which makes the space below it look larger than the padding.
  panel.position_y -= OSDScale(4.0f);
}

void ImGuiManager::DrawPanelGraph(PerformancePanel& panel, const char* label, std::string_view current, ImU32 color,
                                  const PerformanceCounters::FrameTimeHistory& history, int range_precision,
                                  float target, float min_extent)
{
  const float x_step = (panel.right - panel.left) / static_cast<float>(history.size() - 1);
  const u32 pos = PerformanceCounters::GetFrameTimeHistoryPos();

  std::array<ImVec2, PerformanceCounters::NUM_FRAME_TIME_SAMPLES> points;
  u32 num_points = 0;
  float min = std::numeric_limits<float>::max();
  float max = 0.0f;
  float sum = 0.0f;
  for (u32 i = 0; i < history.size(); i++)
  {
    const float value = history[(pos + i) % history.size()];
    if (value == 0.0f)
      continue;

    points[num_points++] = ImVec2(panel.left + static_cast<float>(i) * x_step, value);
    min = std::min(min, value);
    max = std::max(max, value);
    sum += value;
  }
  if (num_points == 0)
    return;

  FullscreenUI::InlineRun run(panel.char_width * 2.0f, panel.font);
  run.Text(panel.label_style, label);
  run.Fill();
  run.Text(panel.value_style, current);
  run.TextFmt(panel.label_style, "{:.{}f}-{:.{}f}", min, range_precision, max, range_precision);
  DrawPanelRow(panel, run, panel.row_height);

  // Keep small variations small, while leaving room for spikes on either side of the center.
  const float height = OSDScale(24.0f);
  const float mid_y = panel.position_y + height * 0.5f;
  const float center = (target > 0.0f) ? target : (sum / static_cast<float>(num_points));
  const float extent = std::max({center * 0.25f, min_extent, center - min, max - center});
  const float y_scale = (height * 0.5f - OSDScale(2.0f)) / extent;
  for (u32 i = 0; i < num_points; i++)
    points[i].y = mid_y - (points[i].y - center) * y_scale;

  panel.dl->AddLine(ImVec2(panel.left, mid_y), ImVec2(panel.right, mid_y), IM_COL32(255, 255, 255, 60), OSDScale(1.0f));
  panel.dl->AddPolyline(points.data(), static_cast<int>(num_points), color, 1.35f * GetGlobalScale());
  panel.position_y += height;
}

void ImGuiManager::DrawPerformanceOverlay(const GPUBackend* gpu, float& position_y, float scale, float margin,
                                          float spacing)
{
  if (!(g_gpu_settings.display_show_fps || g_gpu_settings.display_show_speed || g_gpu_settings.display_show_gpu_stats ||
        g_gpu_settings.display_show_resolution || g_gpu_settings.display_show_latency_stats ||
        g_gpu_settings.display_show_sio_stats || g_gpu_settings.display_show_cpu_usage ||
        g_gpu_settings.display_show_gpu_usage || g_gpu_settings.display_show_frame_times ||
        g_gpu_settings.display_show_frame_number ||
        (g_gpu_settings.display_show_status_indicators &&
         (VideoThread::IsSystemPaused() || System::IsRewinding() || System::IsFastForwardEnabled() ||
          System::IsTurboEnabled()))))
  {
    return;
  }

  static constexpr float PANEL_WIDTH_IN_CHARS = 37.0f;

  const float rbound = ImGui::GetIO().DisplaySize.x - margin;

  // The background looks out of place around a single line, use outlined text instead.
  const bool only_line = !(g_gpu_settings.display_show_frame_number || g_gpu_settings.display_show_resolution ||
                           g_gpu_settings.display_show_cpu_usage || g_gpu_settings.display_show_gpu_usage ||
                           g_gpu_settings.display_show_latency_stats || g_gpu_settings.display_show_sio_stats ||
                           g_gpu_settings.display_show_gpu_stats || g_gpu_settings.display_show_frame_times);
  const ImVec2 padding = only_line ? ImVec2() : ImVec2(OSDScale(12.0f), OSDScale(10.0f));
  ImDrawList* const dl = ImGui::GetBackgroundDrawList();
  const bool paused = VideoThread::IsSystemPaused();

  PerformancePanel panel;
  panel.dl = dl;
  panel.font = ImGuiManager::GetFixedFont();
  panel.label_style = {OSDScale(14.0f), 0.0f, only_line ? OUTLINED_LABEL_COLOR : PANEL_LABEL_COLOR};
  panel.value_style = {OSDScale(14.0f), FIXED_BOLD_WEIGHT, PANEL_VALUE_COLOR};
  panel.char_width = panel.font->CalcTextSizeA(OSDScale(14.0f), 0.0f, FLT_MAX, 0.0f, "0").x;
  panel.row_height = OSDScale(16.0f);
  panel.right = rbound - padding.x;
  panel.left = panel.right - std::ceil(panel.char_width * PANEL_WIDTH_IN_CHARS);
  panel.top = position_y + padding.y;
  panel.position_y = panel.top;

  // The background has to be drawn behind the text, but we don't know its height until the end.
  dl->ChannelsSplit(2);
  dl->ChannelsSetCurrent(1);

  if (!paused && (g_gpu_settings.display_show_fps || g_gpu_settings.display_show_speed))
  {
    const float speed = PerformanceCounters::GetEmulationSpeed();
    ImU32 color = PANEL_VALUE_COLOR;
    if (speed < 95.0f)
      color = IM_COL32(255, 100, 100, 255);
    else if (speed > 105.0f)
      color = IM_COL32(100, 255, 100, 255);

    const float item_spacing = only_line ? (panel.char_width * 2.0f) : 0.0f;
    const u8 text_flags = only_line ? FullscreenUI::InlineRun::Outline : 0;

    const float font_size = OSDScale(16.0f);
    const FullscreenUI::TextStyle label_style = panel.label_style.WithSize(font_size);
    const FullscreenUI::TextStyle value_style = panel.value_style.WithSize(font_size).WithColor(color);
    FullscreenUI::InlineRun run(panel.char_width, panel.font);
    if (g_gpu_settings.display_show_fps)
    {
      const float fps = PerformanceCounters::GetFPS();
      const float vps = PerformanceCounters::GetVPS();
      const int precision = GetFPSPrecision(vps);
      run.Text(value_style, TinyString::from_format("{:.{}f}", fps, precision), text_flags);
      run.Text(label_style, "FPS", text_flags);
      run.Fill();
      run.Spacing(item_spacing);
      run.Text(value_style, TinyString::from_format("{:.{}f}", vps, precision), text_flags);
      run.Text(label_style, "VPS", text_flags);
    }
    if (g_gpu_settings.display_show_speed)
    {
      if (g_gpu_settings.display_show_fps)
      {
        run.Fill();
        run.Spacing(item_spacing);
      }

      const float target_speed = System::GetTargetSpeed();
      run.Text(value_style, TinyString::from_format("{:.0f}%", speed), text_flags);
      if (target_speed <= 0.0f)
        run.Text(label_style, "(Max)", text_flags);
      else
        run.Text(label_style, TinyString::from_format("({:.0f}%)", target_speed * 100.0f), text_flags);
    }
    if (only_line)
      panel.left = panel.right - std::ceil(run.GetWidth());
    DrawPanelRow(panel, run, OSDScale(18.0f));
  }

  if (g_gpu_settings.display_show_frame_number || g_gpu_settings.display_show_resolution)
    BeginPanelGroup(panel);

  if (g_gpu_settings.display_show_resolution)
  {
    const u32 resolution_scale = gpu->GetResolutionScale();
    const auto [display_width, display_height] = GPU::GetFullDisplayResolution(); // NOTE: Racey read.
    const bool pal = GPU::IsInPALMode();
    const char* scan_mode;
    if (GPU::IsInterlacedDisplayEnabled())
      scan_mode = pal ? "PAL 576i" : "NTSC 480i";
    else if (GPU::IsProgressiveDisplayScanForced())
      scan_mode = pal ? "PAL 576p" : "NTSC 480p";
    else
      scan_mode = pal ? "PAL 288p" : "NTSC 240p";

    FullscreenUI::InlineRun run(panel.char_width, panel.font);
    run.TextFmt(panel.label_style, "{}{} {}", GPUDevice::RenderAPIToString(g_gpu_device->GetRenderAPI()),
                g_gpu_settings.gpu_use_thread ? "-MT" : "", gpu->IsUsingHardwareBackend() ? "HW" : "SW");
    run.Fill();
    run.TextFmt(panel.value_style, "{}x", resolution_scale);
    run.Fill();
    run.Text(panel.label_style, scan_mode);
    run.Fill();
    run.TextFmt(panel.value_style, "{}x{}", display_width * resolution_scale, display_height * resolution_scale);
    DrawPanelRow(panel, run, panel.row_height);
  }

  if (g_gpu_settings.display_show_frame_number)
  {
    PerformanceStatList stats;
    gpu->GetFrameNumberStats(stats);
    DrawPanelStats(panel, stats);
  }

  if (!paused)
  {
    DrawPanelProcessors(panel);

    if (g_gpu_settings.display_show_latency_stats)
    {
      PerformanceStatList stats;
      System::GetLatencyStats(stats);
      BeginPanelGroup(panel);
      DrawPanelStats(panel, stats);
    }

    if (g_gpu_settings.display_show_sio_stats && SIO::IsLinkConnected())
    {
      PerformanceStatList stats;
      SIO::GetLinkStats(stats);
      BeginPanelGroup(panel);
      DrawPanelStats(panel, stats);
    }

    if (g_gpu_settings.display_show_gpu_stats)
    {
      PerformanceStatList stats;
      gpu->GetStats(stats);
      BeginPanelGroup(panel);
      DrawPanelStats(panel, stats, 3);
    }

    if (g_gpu_settings.display_show_frame_times)
      DrawPanelFrameTimes(panel);
  }

  if (panel.position_y != panel.top)
  {
    const float bottom = panel.position_y + padding.y;
    if (!only_line)
    {
      dl->ChannelsSetCurrent(0);
      dl->AddRectFilled(ImVec2(panel.left - padding.x, position_y), ImVec2(rbound, bottom), PANEL_BACKGROUND_COLOR,
                        OSDScale(10.0f));
    }
    position_y = bottom + spacing;
  }
  dl->ChannelsMerge();

  if (g_gpu_settings.display_show_status_indicators)
  {
    SmallString text;
    DrawStatusIndicators(dl, position_y, ImGuiManager::GetTextFont(), std::ceil(50.0f * scale), rbound, text, paused);
  }
}

void ImGuiManager::DrawEnhancementsOverlay(const GPUBackend* gpu)
{
  PerformanceStatList stats;
  stats.emplace_back("", TinyString(Settings::GetConsoleRegionName(System::GetRegion())));
  stats.emplace_back("", TinyString::from_format("{}-{}", GPUDevice::RenderAPIToString(g_gpu_device->GetRenderAPI()),
                                                 GPUBackend::IsUsingHardwareBackend() ? "HW" : "SW"));

  if (g_settings.rewind_enable)
  {
    stats.emplace_back(
      "RW", TinyString::from_format("{}/{}MB", g_settings.rewind_save_frequency, g_settings.rewind_buffer_size_mb));
  }
  if (g_settings.IsRunaheadEnabled())
  {
    stats.emplace_back("RA", TinyString::from_format("{}{}", g_settings.runahead_frames,
                                                     g_settings.runahead_for_analog_input ? "+A" : ""));
  }

  if (g_settings.cpu_overclock_active)
    stats.emplace_back("CPU", TinyString::from_format("{}%", g_settings.GetCPUOverclockPercent()));
  if (g_settings.cpu_ram_size != Settings::DEFAULT_CPU_RAM_SIZE)
    stats.emplace_back("", TinyString(Settings::GetCPURAMSizeName(g_settings.cpu_ram_size)));
  if (g_settings.gpu_vram_size != Settings::DEFAULT_GPU_VRAM_SIZE)
    stats.emplace_back("VRAM", TinyString(Settings::GetGPUVRAMSizeName(g_settings.gpu_vram_size)));
  if (g_settings.cdrom_read_speedup != 1)
    stats.emplace_back("CDR", TinyString::from_format("{}x", g_settings.cdrom_read_speedup));
  if (g_settings.cdrom_seek_speedup != 1)
    stats.emplace_back("CDS", TinyString::from_format("{}x", g_settings.cdrom_seek_speedup));
  if (g_gpu_settings.gpu_resolution_scale != 1)
    stats.emplace_back("IR", TinyString::from_format("{}x", g_gpu_settings.gpu_resolution_scale));
  if (g_gpu_settings.gpu_multisamples != 1)
  {
    stats.emplace_back("", TinyString::from_format("{}x{}", g_gpu_settings.gpu_multisamples,
                                                   g_gpu_settings.gpu_per_sample_shading ? "SSAA" : "MSAA"));
  }
  if (g_gpu_settings.gpu_dithering_mode != GPUDitheringMode::Unscaled)
    stats.emplace_back("DT", TinyString(Settings::GetGPUDitheringModeName(g_gpu_settings.gpu_dithering_mode)));
  stats.emplace_back("DI",
                     TinyString(Settings::GetDisplayDeinterlacingModeName(g_gpu_settings.display_deinterlacing_mode)));
  if (g_settings.gpu_force_video_timing == ForceVideoTimingMode::NTSC && System::GetRegion() == ConsoleRegion::PAL)
    stats.emplace_back("", TinyString("PAL60"));
  if (g_settings.gpu_force_video_timing == ForceVideoTimingMode::PAL && System::GetRegion() != ConsoleRegion::PAL)
    stats.emplace_back("", TinyString("NTSC50"));
  if (g_settings.gpu_force_video_timing == ForceVideoTimingMode::NTSC120)
    stats.emplace_back("", TinyString("NTSC120"));
  if (g_settings.gpu_force_video_timing == ForceVideoTimingMode::PAL100)
    stats.emplace_back("", TinyString("PAL100"));
  if (g_gpu_settings.gpu_texture_filter != GPUTextureFilter::Nearest ||
      g_gpu_settings.gpu_sprite_texture_filter != GPUTextureFilter::Nearest)
  {
    TinyString& value =
      stats.emplace_back("", TinyString(Settings::GetTextureFilterName(g_gpu_settings.gpu_texture_filter))).value;
    if (g_gpu_settings.gpu_sprite_texture_filter != g_gpu_settings.gpu_texture_filter)
      value.append_format("/{}", Settings::GetTextureFilterName(g_gpu_settings.gpu_sprite_texture_filter));
  }
  if (g_settings.gpu_widescreen_hack && g_settings.display_aspect_ratio != DisplayAspectRatio::Auto() &&
      g_settings.display_aspect_ratio != DisplayAspectRatio{4, 3})
  {
    stats.emplace_back("", TinyString("WSHack"));
  }
  if (g_gpu_settings.gpu_line_detect_mode != GPULineDetectMode::Disabled)
    stats.emplace_back("LD", TinyString(Settings::GetLineDetectModeName(g_gpu_settings.gpu_line_detect_mode)));
  if (g_settings.gpu_pgxp_enable)
  {
    TinyString value;
    if (g_settings.gpu_pgxp_culling)
      value.append("/Cull");
    if (g_settings.gpu_pgxp_texture_correction)
      value.append("/Tex");
    if (g_settings.gpu_pgxp_color_correction)
      value.append("/Col");
    if (g_settings.gpu_pgxp_vertex_cache)
      value.append("/VC");
    if (g_settings.gpu_pgxp_cpu)
      value.append("/CPU");
    if (g_settings.gpu_pgxp_depth_buffer)
      value.append("/Depth");

    if (value.empty())
      stats.emplace_back("", TinyString("PGXP"));
    else
      stats.emplace_back("PGXP", TinyString(value.view().substr(1)));
  }

  const float margin = ImGuiManager::GetScreenMargin();
  ImFont* const font = ImGuiManager::GetFixedFont();
  const float font_size = OSDScale(14.0f);
  const float char_width = font->CalcTextSizeA(font_size, 0.0f, FLT_MAX, 0.0f, "0").x;
  const FullscreenUI::TextStyle label_style = {font_size, 0.0f, OUTLINED_LABEL_COLOR};
  const FullscreenUI::TextStyle value_style = {font_size, 500.0f, PANEL_VALUE_COLOR};

  // Right-aligned, so start from the last entry. Same row height as the inputs, so that the text lines up.
  const float row_height = ImGuiManager::GetOSDFontSize();
  const float bottom = ImGui::GetIO().DisplaySize.y - margin;
  float right = ImGui::GetIO().DisplaySize.x - margin;
  for (const PerformanceStat& stat : stats | std::views::reverse)
  {
    FullscreenUI::InlineRun run(char_width, font);
    if (stat.label[0] != '\0')
      run.Text(label_style, stat.label, FullscreenUI::InlineRun::Outline);
    run.Text(value_style, stat.value, FullscreenUI::InlineRun::Outline);

    const float left = right - run.GetWidth();
    run.Draw(ImGui::GetBackgroundDrawList(), ImRect(left, bottom - row_height, right, bottom));
    right = left - char_width * 2.0f;
  }
}

void ImGuiManager::DrawMediaCaptureOverlay(float& position_y, float margin, float spacing)
{
  MediaCapture* const cap = System::GetMediaCapture();
  if (!cap)
    return;

  ImDrawList* const dl = ImGui::GetBackgroundDrawList();
  ImFont* const font = ImGuiManager::GetFixedFont();
  const float font_size = OSDScale(14.0f);
  const float char_width = font->CalcTextSizeA(font_size, 0.0f, FLT_MAX, 0.0f, "0").x;
  const float icon_size = OSDScale(8.0f);
  const time_t elapsed_time = cap->GetElapsedTime();

  FullscreenUI::InlineRun run(char_width, font);
  const u32 icon_index = run.Space(icon_size, icon_size);
  run.TextFmt({font_size, 500.0f, PANEL_VALUE_COLOR}, "{:02d}:{:02d}:{:02d}", elapsed_time / 3600,
              (elapsed_time % 3600) / 60, (elapsed_time % 3600) % 60);
  run.TextFmt({font_size, 0.0f, PANEL_LABEL_COLOR}, "{}", Host::FormatByteSize(cap->GetOutputSize()));

  const ImVec2 padding = ImVec2(OSDScale(10.0f), OSDScale(6.0f));
  const ImVec2 box_size = ImVec2(std::ceil(run.GetWidth()), OSDScale(16.0f)) + padding * 2.0f;
  const ImVec2 box_pos = ImVec2(ImGui::GetIO().DisplaySize.x - margin - box_size.x, position_y);
  dl->AddRectFilled(box_pos, box_pos + box_size, PANEL_BACKGROUND_COLOR, OSDScale(10.0f));
  run.Draw(dl, ImRect(box_pos + padding, box_pos + box_size - padding));
  dl->AddCircleFilled(run.GetItemRect(icon_index).GetCenter(), icon_size * 0.5f, IM_COL32(255, 0, 0, 255));

  position_y += box_size.y + spacing;
}

void ImGuiManager::UpdateInputOverlay()
{
  static constexpr u32 NORMAL_ICON_COLOR = 0xFFCCCCCCu;
  static constexpr u32 ALTERNATE_ICON_COLOR = 0xFF2534F0u;

  u32 num_active_pads = 0;
  for (u32 port = 0; port < NUM_CONTROLLER_AND_CARD_PORTS; port++)
  {
    if (g_settings.controller_types[port] != ControllerType::None)
      num_active_pads++;
  }

  const u32 buffer_size =
    sizeof(InputOverlayStateUpdateBuffer) + (static_cast<u32>(sizeof(InputOverlayState::PadState)) * num_active_pads);
  const auto& [cmd, buffer] = VideoThread::BeginASyncBufferCall(&ImGuiManager::UpdateInputOverlay, buffer_size);

  InputOverlayStateUpdateBuffer* const ubuffer = static_cast<InputOverlayStateUpdateBuffer*>(buffer);
  ubuffer->num_active_pads = num_active_pads;

  size_t out_index = 0;
  const std::array<bool, 2> multitap_ports = Controller::GetMultitapEnabledPorts(g_settings.multitap_mode);
  for (const u32 pad : Controller::PortDisplayOrder)
  {
    const Controller* controller = System::GetController(pad);
    if (!controller)
      continue;

    const ControllerType ctype = controller->GetType();
    const auto& [port, slot] = Controller::ConvertPadToPortAndSlot(pad);
    InputOverlayState::PadState& pstate = ubuffer->pads[out_index++];
    pstate.port = Truncate8(port);
    pstate.slot = Truncate8(slot);
    pstate.multitap = multitap_ports[port];
    pstate.ctype = ctype;
    pstate.icon_color = NORMAL_ICON_COLOR;

    const ControllerInfo& cinfo = Controller::GetControllerInfo(ctype);
    for (const ControllerBindingInfo& bi : cinfo.bindings)
    {
      const u32 bidx = bi.bind_index;

      // this will leave some uninitalized, but who cares, it won't be read on the other side
      if (bi.type >= InputBindingType::Button && bi.type <= InputBindingType::Motor)
      {
        DebugAssert(bidx < InputOverlayState::MAX_BINDS);
        pstate.bind_state[bidx] = controller->GetBindState(bidx);
      }
      else if (bi.type == InputBindingType::LED)
      {
        const float intensity = controller->GetBindState(bidx);
        pstate.icon_color = (GSVector4::cxpr_rgba32(NORMAL_ICON_COLOR) + (GSVector4::cxpr_rgba32(ALTERNATE_ICON_COLOR) -
                                                                          GSVector4::cxpr_rgba32(NORMAL_ICON_COLOR)) *
                                                                           GSVector4(intensity))
                              .rgba32();
      }
    }
  }

  VideoThread::EndASyncBufferCall(cmd);
}

void ImGuiManager::UpdateInputOverlay(void* buffer)
{
  InputOverlayStateUpdateBuffer* const RESTRICT ubuffer = static_cast<InputOverlayStateUpdateBuffer*>(buffer);
  DebugAssert(ubuffer->num_active_pads <= NUM_CONTROLLER_AND_CARD_PORTS);
  s_input_overlay_state.num_active_pads = ubuffer->num_active_pads;
  for (u32 i = 0; i < ubuffer->num_active_pads; i++)
    s_input_overlay_state.pads[i] = ubuffer->pads[i];
}

void ImGuiManager::DrawInputsOverlay()
{
  const float scale = ImGuiManager::GetGlobalScale();
  const float margin = ImGuiManager::GetScreenMargin();
  const float spacing = ImCeil(5.0f * scale);

  // The fixed-width font doesn't have icons.
  ImFont* const icon_font = ImGuiManager::GetTextFont();
  ImFont* const font = ImGuiManager::GetFixedFont();
  const float icon_font_size = ImGuiManager::GetOSDFontSize();
  const float font_size = OSDScale(14.0f);
  const float text_offset_y = ImFloor((icon_font_size - font_size) * 0.5f);
  const float char_width = font->CalcTextSizeA(font_size, 0.0f, FLT_MAX, 0.0f, "0").x;

  const ImVec2& display_size = ImGui::GetIO().DisplaySize;
  ImDrawList* dl = ImGui::GetBackgroundDrawList();

  float current_x;
  float current_y =
    ImFloor(display_size.y - margin -
            ((static_cast<float>(s_input_overlay_state.num_active_pads) * (icon_font_size + spacing)) - spacing));

  const auto draw_icon = [&dl, &icon_font, &icon_font_size, &current_x, &current_y](u32 color, const char* icon) {
    current_x +=
      FullscreenUI::RenderOutlinedText(dl, icon_font, icon_font_size, 0.0f, ImVec2(current_x, current_y), color, icon)
        .x;
  };
  const auto draw_text = [&dl, &font, &font_size, &current_x, &current_y, &text_offset_y](float weight, u32 color,
                                                                                          std::string_view text) {
    current_x += FullscreenUI::RenderOutlinedText(dl, font, font_size, weight,
                                                  ImVec2(current_x, current_y + text_offset_y), color, text)
                   .x;
  };

  SmallString text;

  for (u32 i = 0; i < s_input_overlay_state.num_active_pads; i++)
  {
    const InputOverlayState::PadState& pstate = s_input_overlay_state.pads[i];
    const ControllerInfo& cinfo = Controller::GetControllerInfo(pstate.ctype);
    const char* port_label = Controller::GetPortDisplayName(pstate.port, pstate.slot, pstate.multitap);

    current_x = ImFloor(margin);
    if (cinfo.icon_name)
    {
      draw_icon(pstate.icon_color, cinfo.icon_name);
      current_x += char_width;
    }
    draw_text(FIXED_BOLD_WEIGHT, OUTLINED_LABEL_COLOR, port_label);

    for (const ControllerBindingInfo& bi : cinfo.bindings)
    {
      text.clear();
      if (bi.type >= InputBindingType::Button && bi.type <= InputBindingType::HalfAxis)
      {
        // axes are always shown when not near resting, buttons only shown when active
        const float value = pstate.bind_state[bi.bind_index];
        const float threshold = (bi.type == InputBindingType::Button) ? 0.5f : (254.0f / 255.0f);
        if (value <= (1.0f / 255.0f))
          continue;
        if (value < threshold)
          text.format(": {:.2f}", value);
      }
      else if (bi.type == InputBindingType::Motor)
      {
        const float value = pstate.bind_state[bi.bind_index];
        if (value <= 0.0f)
          continue;
        if (value < 1.0f)
          text.format(": {:.0f}%", std::ceil(value * 100.0f));
      }
      else
      {
        continue;
      }

      current_x += char_width;
      if (bi.icon_name)
        draw_icon(PANEL_VALUE_COLOR, bi.icon_name);
      else
        draw_text(500.0f, PANEL_VALUE_COLOR, bi.name);
      draw_text(500.0f, PANEL_VALUE_COLOR, text);
    }

    current_y += icon_font_size + spacing;
  }
}

void ImGuiManager::DrawRewindOverlay()
{
  using FullscreenUI::DarkerColor;
  using FullscreenUI::LayoutScale;
  using FullscreenUI::ModAlpha;
  using FullscreenUI::RenderShadowedTextClipped;
  using FullscreenUI::UIStyle;

  float seconds_behind, max_seconds_behind;
  if (!System::GetRewindProgress(&seconds_behind, &max_seconds_behind))
    return;

  const ImVec2& display_size = ImGui::GetIO().DisplaySize;
  const float margin = std::max(ImGuiManager::GetScreenMargin(), LayoutScale(20.0f));
  const float padding = LayoutScale(20.0f);
  const float spacing = LayoutScale(12.0f);
  const float bar_height = LayoutScale(36.0f);
  const ImVec2 window_size(std::min(LayoutScale(880.0f), display_size.x - margin * 2.0f),
                           padding * 2.0f + UIStyle.MediumLargeFontSize + spacing + bar_height);

  // Same appearance as the save state selector.
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, LayoutScale(18.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, DarkerColor(UIStyle.PopupBackgroundColor));
  ImGui::SetNextWindowSize(window_size, ImGuiCond_Always);
  ImGui::SetNextWindowPos(ImVec2(display_size.x * 0.5f, display_size.y - margin), ImGuiCond_Always, ImVec2(0.5f, 1.0f));

  if (FullscreenUI::BeginBlurWindow("##rewind_overlay", nullptr,
                                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs |
                                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar,
                                    UIStyle.BlurMenuBackground))
  {
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    const ImVec2 content_min = ImGui::GetCursorScreenPos();
    const float content_width = ImGui::GetContentRegionAvail().x;

    // oldest state on the left, current position in the center, where we started on the right
    const ImVec2 text_max(content_min.x + content_width, content_min.y + UIStyle.MediumLargeFontSize);
    const FullscreenUI::TextStyle current_style =
      UIStyle.BodyText.WithSizeAndWeight(UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight);
    RenderShadowedTextClipped(dl, content_min, text_max, UIStyle.MutedText,
                              FullscreenUI::GetRewindTimeString(max_seconds_behind, false), ImVec2(0.0f, 0.5f));
    RenderShadowedTextClipped(dl, content_min, text_max, current_style,
                              FullscreenUI::GetRewindTimeString(seconds_behind, false), ImVec2(0.5f, 0.5f));
    RenderShadowedTextClipped(dl, content_min, text_max, UIStyle.MutedText,
                              FullscreenUI::GetRewindTimeString(0.0f, false), ImVec2(1.0f, 0.5f));

    const float fraction =
      (max_seconds_behind > 0.0f) ? std::clamp(1.0f - (seconds_behind / max_seconds_behind), 0.0f, 1.0f) : 1.0f;
    FullscreenUI::DrawTimelineBar(dl, ImVec2(content_min.x, text_max.y + spacing), ImVec2(content_width, bar_height),
                                  LayoutScale(16.0f), fraction, ImGui::GetColorU32(UIStyle.AccentColor),
                                  ImGui::GetColorU32(ModAlpha(UIStyle.MutedTextColor, 0.25f)));
  }

  ImGui::End();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
}

namespace SaveStateSelectorUI {
namespace {
struct ListEntry
{
  std::string summary;
  std::string game_details; // only in global slots
  std::string date;         // empty for empty slots
  std::unique_ptr<GPUTexture> preview_texture;
  s32 slot;
  bool global;
};
} // namespace

static void InitializePlaceholderListEntry(ListEntry* li, const std::string& path, s32 slot, bool global, bool exists,
                                           Error&& error);
static void InitializeListEntry(ListEntry* li, ExtendedSaveStateInfo* ssi, const std::string& path, s32 slot,
                                bool global);

static void DestroyTextures();
static void RefreshHotkeyLegend();
static void CloseImmediately();
static void Draw();
static void ShowSlotOSDMessage();

static constexpr float OPEN_ANIMATION_TIME = 0.2f;
static constexpr float CLOSE_ANIMATION_TIME = 0.1f;

namespace {

struct State
{
  std::string load_legend;
  std::string save_legend;
  std::string prev_legend;
  std::string next_legend;

  llvm::SmallVector<ListEntry, System::PER_GAME_SAVE_STATE_SLOTS + System::GLOBAL_SAVE_STATE_SLOTS> slots;
  s32 current_slot = 0;
  bool current_slot_global = false;
  bool global_slots_enabled = false;

  float open_time = 0.0f;
  float close_time = 0.0f;
  float animation_time_remaining = 0.0f;

  ImAnimatedFloat scroll_animated;
  ImAnimatedFloat background_animated;
  float preview_fade = 1.0f;
  size_t preview_index = std::numeric_limits<size_t>::max();
  size_t preview_prev_index = std::numeric_limits<size_t>::max();

  bool is_open = false;
  bool is_closing = false;
};

} // namespace

ALIGN_TO_CACHE_LINE static State s_state;

} // namespace SaveStateSelectorUI

bool SaveStateSelectorUI::IsOpen()
{
  return s_state.is_open;
}

void SaveStateSelectorUI::Open(float open_time /* = DEFAULT_OPEN_TIME */)
{
  s_state.open_time = 0.0f;
  s_state.close_time = open_time;

  if (s_state.is_open)
  {
    // Abort close.
    if (s_state.is_closing)
    {
      s_state.animation_time_remaining = 0.0f;
      s_state.is_closing = false;
    }

    return;
  }

  s_state.is_open = true;
  s_state.is_closing = false;
  s_state.animation_time_remaining = FullscreenUI::UIStyle.Animations ? OPEN_ANIMATION_TIME : 0.0f;
  s_state.global_slots_enabled = System::AreGlobalSaveStatesEnabled();
  RefreshList();
  RefreshHotkeyLegend();

  if (s_state.slots.empty())
  {
    FullscreenUI::ShowToast(OSDMessageType::Info, {},
                            TRANSLATE_STR("SaveStateSelectorUI", "No save state slots available."));
    CloseImmediately();
  }
  else
  {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::SaveStateSelectorActive, true);
  }
}

void SaveStateSelectorUI::Close()
{
  if (!s_state.is_open || s_state.is_closing)
    return;

  s_state.animation_time_remaining = FullscreenUI::UIStyle.Animations ? CLOSE_ANIMATION_TIME : 0.0f;
  s_state.is_closing = true;
  if (s_state.animation_time_remaining <= 0.0f)
    CloseImmediately();
}

void SaveStateSelectorUI::CloseImmediately()
{
  ClearList();
  s_state.is_open = false;
  s_state.is_closing = false;
  s_state.animation_time_remaining = 0.0f;
  s_state.preview_index = std::numeric_limits<size_t>::max();
  s_state.load_legend = {};
  s_state.save_legend = {};
  s_state.prev_legend = {};
  s_state.next_legend = {};
  VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::SaveStateSelectorActive, false);
}

void SaveStateSelectorUI::RefreshList()
{
  for (ListEntry& entry : s_state.slots)
  {
    if (entry.preview_texture)
      g_gpu_device->RecycleTexture(std::move(entry.preview_texture));
  }
  s_state.slots.clear();

  const std::string& serial = VideoThread::GetGameSerial();
  if (!serial.empty())
  {
    for (s32 i = 1; i <= System::PER_GAME_SAVE_STATE_SLOTS; i++)
    {
      Error error;
      bool exists;
      std::string path = System::GetGameSaveStatePath(serial, i);
      std::optional<ExtendedSaveStateInfo> ssi = System::GetExtendedSaveStateInfo(path.c_str(), &error, &exists);

      ListEntry li;
      if (ssi)
        InitializeListEntry(&li, &ssi.value(), std::move(path), i, false);
      else
        InitializePlaceholderListEntry(&li, std::move(path), i, false, exists, std::move(error));

      s_state.slots.push_back(std::move(li));
    }
  }

  if (s_state.global_slots_enabled)
  {
    // reset slot if it's not global
    if (serial.empty() && !s_state.current_slot_global)
    {
      s_state.current_slot = 0;
      s_state.current_slot_global = true;
    }

    for (s32 i = 1; i <= System::GLOBAL_SAVE_STATE_SLOTS; i++)
    {
      Error error;
      bool exists;
      std::string path = System::GetGlobalSaveStatePath(i);
      std::optional<ExtendedSaveStateInfo> ssi = System::GetExtendedSaveStateInfo(path.c_str(), &error, &exists);

      ListEntry li;
      if (ssi)
        InitializeListEntry(&li, &ssi.value(), std::move(path), i, true);
      else
        InitializePlaceholderListEntry(&li, std::move(path), i, true, exists, std::move(error));

      s_state.slots.push_back(std::move(li));
    }
  }
}

void SaveStateSelectorUI::Clear()
{
  // called on CPU thread at shutdown, textures should already be deleted, unless running
  // big picture UI, in which case we have to delete them here...
  ClearList();

  s_state.current_slot = 0;
  s_state.current_slot_global = false;
  s_state.scroll_animated.Reset(0.0f);
  s_state.background_animated.Reset(0.0f);
}

void SaveStateSelectorUI::ClearList()
{
  DebugAssert(VideoThread::IsOnThread());
  for (ListEntry& li : s_state.slots)
  {
    if (li.preview_texture)
      g_gpu_device->RecycleTexture(std::move(li.preview_texture));
  }
  s_state.slots.clear();
}

void SaveStateSelectorUI::DestroyTextures()
{
  // We don't cache the screenshots in memory, so just close completely and let it repopulate on open.
  CloseImmediately();
}

void SaveStateSelectorUI::RefreshHotkeyLegend()
{
  static constexpr auto format_legend_entry = [](SmallString binding, std::string_view caption) {
    InputManager::PrettifyInputBinding(binding, true, &FullscreenUI::GetControllerIconMapping);
    return fmt::format("{}  {}", binding, caption);
  };

  s_state.load_legend =
    format_legend_entry(Core::GetSmallStringSettingValue(Settings::HOTKEYS_SECTION_NAME, "LoadSelectedSaveState"),
                        TRANSLATE_SV("SaveStateSelectorUI", "Load"));
  s_state.save_legend =
    format_legend_entry(Core::GetSmallStringSettingValue(Settings::HOTKEYS_SECTION_NAME, "SaveSelectedSaveState"),
                        TRANSLATE_SV("SaveStateSelectorUI", "Save"));
  s_state.prev_legend =
    format_legend_entry(Core::GetSmallStringSettingValue(Settings::HOTKEYS_SECTION_NAME, "SelectPreviousSaveStateSlot"),
                        TRANSLATE_SV("SaveStateSelectorUI", "Select Previous"));
  s_state.next_legend =
    format_legend_entry(Core::GetSmallStringSettingValue(Settings::HOTKEYS_SECTION_NAME, "SelectNextSaveStateSlot"),
                        TRANSLATE_SV("SaveStateSelectorUI", "Select Next"));
}

void SaveStateSelectorUI::SelectNextSlot(bool open_selector)
{
  const s32 total_slots =
    s_state.current_slot_global ? System::GLOBAL_SAVE_STATE_SLOTS : System::PER_GAME_SAVE_STATE_SLOTS;
  s_state.current_slot++;
  if (s_state.current_slot >= total_slots)
  {
    if (s_state.global_slots_enabled && !VideoThread::GetGameSerial().empty())
      s_state.current_slot_global ^= true;
    s_state.current_slot -= total_slots;
  }

  if (open_selector)
  {
    if (!s_state.is_open)
      Open();
    else
    {
      s_state.open_time = 0.0f; // stay open for the full duration
      if (s_state.is_closing)
      {
        s_state.animation_time_remaining = 0.0f;
        s_state.is_closing = false;
      }
    }
  }
  else
  {
    ShowSlotOSDMessage();
  }
}

void SaveStateSelectorUI::SelectPreviousSlot(bool open_selector)
{
  s_state.current_slot--;
  if (s_state.current_slot < 0)
  {
    if (s_state.global_slots_enabled && !VideoThread::GetGameSerial().empty())
      s_state.current_slot_global ^= true;
    s_state.current_slot +=
      s_state.current_slot_global ? System::GLOBAL_SAVE_STATE_SLOTS : System::PER_GAME_SAVE_STATE_SLOTS;
  }

  if (open_selector)
  {
    if (!s_state.is_open)
      Open();
    else
    {
      s_state.open_time = 0.0f; // stay open for the full duration
      if (s_state.is_closing)
      {
        s_state.animation_time_remaining = 0.0f;
        s_state.is_closing = false;
      }
    }
  }
  else
  {
    ShowSlotOSDMessage();
  }
}

void SaveStateSelectorUI::InitializeListEntry(ListEntry* li, ExtendedSaveStateInfo* ssi, const std::string& path,
                                              s32 slot, bool global)
{
  if (global)
    li->game_details = fmt::format(TRANSLATE_FS("SaveStateSelectorUI", "{} ({})"), ssi->title, ssi->serial);

  li->summary = Host::FormatRelativeDateTime(ssi->timestamp, false, true);
  li->date = Host::FormatDateTime(ssi->timestamp, false);
  li->slot = slot;
  li->global = global;

  // Might not have a display yet, we're called at startup..
  if (g_gpu_device)
  {
    g_gpu_device->RecycleTexture(std::move(li->preview_texture));

    if (ssi->screenshot.IsValid())
    {
      li->preview_texture = g_gpu_device->FetchTexture(
        ssi->screenshot.GetWidth(), ssi->screenshot.GetHeight(), 1, 1, 1, GPUTexture::Type::Texture,
        GPUTextureFormat::RGBA8, GPUTexture::Flags::None, ssi->screenshot.GetPixels(), ssi->screenshot.GetPitch());
      if (!li->preview_texture) [[unlikely]]
        ERROR_LOG("Failed to upload save state image to GPU");
    }
  }
}

void SaveStateSelectorUI::InitializePlaceholderListEntry(ListEntry* li, const std::string& path, s32 slot, bool global,
                                                         bool exists, Error&& error)
{
  if (!exists)
    li->summary = TRANSLATE_STR("SaveStateSelectorUI", "Empty");
  else if (error.IsValid())
    li->summary = error.TakeDescription();
  else
    li->summary = TRANSLATE_STR("SaveStateSelectorUI", "Unknown error.");
  li->slot = slot;
  li->global = global;
}

void SaveStateSelectorUI::Draw()
{
  using FullscreenUI::DarkerColor;
  using FullscreenUI::LayoutScale;
  using FullscreenUI::ModAlpha;
  using FullscreenUI::RenderShadowedTextClipped;
  using FullscreenUI::UIStyle;

  static constexpr float SCROLL_ANIMATION_TIME = 0.25f;
  static constexpr float BG_ANIMATION_TIME = 0.15f;
  static constexpr float PREVIEW_FADE_TIME = 0.25f;

  const auto& io = ImGui::GetIO();
  const float width = LayoutScale(880.0f);
  const float height = LayoutScale(500.0f);

  float alpha = 1.0f;
  float position_offset = 0.0f;
  if (s_state.animation_time_remaining > 0.0f)
  {
    s_state.animation_time_remaining -= io.DeltaTime;
    if (s_state.animation_time_remaining <= 0.0f)
    {
      s_state.animation_time_remaining = 0.0f;
      if (s_state.is_closing)
      {
        CloseImmediately();
        return;
      }
    }
    else if (s_state.is_closing)
    {
      const float fract = s_state.animation_time_remaining / CLOSE_ANIMATION_TIME;
      alpha = fract;
      position_offset = ImCeil(LayoutScale(20.0f) * (1.0f - fract));
    }
    else
    {
      const float fract = Easing::InExpo(s_state.animation_time_remaining / OPEN_ANIMATION_TIME);
      alpha = 1.0f - fract;
      position_offset = ImCeil(LayoutScale(50.0f) * fract);
    }
  }

  const float padding = LayoutScale(20.0f);
  const float window_rounding = LayoutScale(18.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, window_rounding);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, DarkerColor(UIStyle.PopupBackgroundColor));
  ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Always);
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f + position_offset), ImGuiCond_Always,
                          ImVec2(0.5f, 0.5f));

  if (FullscreenUI::BeginBlurWindow("##save_state_selector", nullptr,
                                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs |
                                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar,
                                    UIStyle.BlurMenuBackground))
  {
    ImFont* const font = UIStyle.Font;
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    const ImVec2 content_min = ImGui::GetCursorScreenPos();
    const ImRect content(content_min, content_min + ImGui::GetContentRegionAvail());
    const float spacing = LayoutScale(4.0f);
    const u32 text_color = ImGui::GetColorU32(UIStyle.BackgroundTextColor);
    const u32 muted_color = ImGui::GetColorU32(UIStyle.MutedTextColor);
    const u32 accent_color = ImGui::GetColorU32(UIStyle.AccentColor);

    const s32 current_slot = GetCurrentSlot();
    const bool current_slot_global = IsCurrentSlotGlobal();
    size_t selected_index = 0;
    u32 slots_in_use = 0;
    for (size_t i = 0; i < s_state.slots.size(); i++)
    {
      const ListEntry& entry = s_state.slots[i];
      slots_in_use += BoolToUInt32(!entry.date.empty());
      if (entry.slot == current_slot && entry.global == current_slot_global)
        selected_index = i;
    }

    static constexpr auto slot_title = [](SmallString& str, const ListEntry& entry) -> SmallString& {
      str.format(entry.global ? TRANSLATE_FS("SaveStateSelectorUI", "Global Slot {}") :
                                TRANSLATE_FS("SaveStateSelectorUI", "Game Slot {}"),
                 entry.slot);
      return str;
    };
    static constexpr auto draw_thumbnail = [](ImDrawList* dl, const ListEntry& entry, const ImRect& bb, float rounding,
                                              bool backing, float alpha) {
      if (!entry.preview_texture)
      {
        FullscreenUI::DrawEmptySlotTile(dl, bb, rounding, alpha);
        return;
      }

      if (backing)
        dl->AddRectFilled(bb.Min, bb.Max, ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, alpha)), rounding);

      const ImRect image_bb = FullscreenUI::CenterImage(bb, entry.preview_texture.get());
      dl->AddImageRounded(entry.preview_texture.get(), image_bb.Min, image_bb.Max, ImVec2(0.0f, 0.0f),
                          ImVec2(1.0f, 1.0f), ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha)), rounding);
    };

    // Header: title and slot usage.
    SmallString str;
    str.format(ICON_FA_FLOPPY_DISK "  {}", TRANSLATE_SV("SaveStateSelectorUI", "Save States"));
    const ImRect header_bb(content.Min, ImVec2(content.Max.x, content.Min.y + UIStyle.MediumLargeFontSize));
    const ImVec2 title_size =
      font->CalcTextSizeA(UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f, IMSTR_START_END(str));
    RenderShadowedTextClipped(dl, font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight, header_bb.Min,
                              header_bb.Max, text_color, str, &title_size);
    RenderShadowedTextClipped(dl, font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight,
                              ImVec2(header_bb.Min.x + title_size.x + padding, header_bb.Min.y), header_bb.Max,
                              muted_color,
                              SmallString::from_format(TRANSLATE_FS("SaveStateSelectorUI", "{} of {} slots in use"),
                                                       slots_in_use, s_state.slots.size()),
                              nullptr, ImVec2(1.0f, 0.5f));

    // Footer: hotkey legend, with the auto-close countdown above it.
    const ImRect footer_bb(ImVec2(content.Min.x, content.Max.y - UIStyle.MediumFontSize), content.Max);
    const std::array<const std::string*, 4> legends = {&s_state.load_legend, &s_state.save_legend, &s_state.prev_legend,
                                                       &s_state.next_legend};
    std::array<ImVec2, 4> legend_sizes;
    float legend_gap = footer_bb.GetWidth();
    for (size_t i = 0; i < legends.size(); i++)
    {
      legend_sizes[i] = font->CalcTextSizeA(UIStyle.MediumFontSize, UIStyle.BoldFontWeight, FLT_MAX, 0.0f,
                                            IMSTR_START_END(*legends[i]));
      legend_gap -= legend_sizes[i].x;
    }
    legend_gap = std::max(legend_gap / static_cast<float>(legends.size() - 1), padding);
    float legend_x = footer_bb.Min.x;
    for (size_t i = 0; i < legends.size(); i++)
    {
      RenderShadowedTextClipped(dl, font, UIStyle.MediumFontSize, UIStyle.BoldFontWeight,
                                ImVec2(legend_x, footer_bb.Min.y), footer_bb.Max, muted_color, *legends[i],
                                &legend_sizes[i]);
      legend_x += legend_sizes[i].x + legend_gap;
    }

    const float bar_height = LayoutScale(3.0f);
    const ImRect bar_bb(ImVec2(content.Min.x, footer_bb.Min.y - padding - bar_height),
                        ImVec2(content.Max.x, footer_bb.Min.y - padding));
    const float remaining =
      s_state.is_closing ? 0.0f : std::clamp(1.0f - (s_state.open_time / s_state.close_time), 0.0f, 1.0f);
    dl->AddRectFilled(bar_bb.Min, bar_bb.Max, ImGui::GetColorU32(ModAlpha(UIStyle.BackgroundLineColor, 0.1f)),
                      bar_height);
    dl->AddRectFilled(bar_bb.Min, ImVec2(bar_bb.Min.x + bar_bb.GetWidth() * remaining, bar_bb.Max.y),
                      ImGui::GetColorU32(ModAlpha(UIStyle.AccentColor, 0.8f)), bar_height);

    // Body: large preview of the selected slot on the left, slot list on the right.
    const ImRect body_bb(ImVec2(content.Min.x, header_bb.Max.y + padding),
                         ImVec2(content.Max.x, bar_bb.Min.y - padding));
    const float preview_width = LayoutScale(420.0f);
    if (!s_state.slots.empty())
    {
      const ListEntry& entry = s_state.slots[selected_index];
      const bool show_game = (entry.global && !entry.game_details.empty());
      const float details_height = UIStyle.MediumLargeFontSize + spacing + UIStyle.MediumFontSize +
                                   (show_game ? (spacing + UIStyle.MediumFontSize) : 0.0f);
      const float image_height =
        std::min(std::floor(preview_width * 0.75f), body_bb.GetHeight() - details_height - padding * 0.5f);
      const ImRect image_bb(body_bb.Min, ImVec2(body_bb.Min.x + preview_width, body_bb.Min.y + image_height));

      // Crossfade from the previously selected slot's preview.
      if (selected_index != s_state.preview_index)
      {
        s_state.preview_prev_index = s_state.preview_index;
        s_state.preview_index = selected_index;
        s_state.preview_fade = (UIStyle.Animations && s_state.preview_prev_index < s_state.slots.size()) ? 0.0f : 1.0f;
      }
      s_state.preview_fade = std::min(s_state.preview_fade + io.DeltaTime / PREVIEW_FADE_TIME, 1.0f);

      const float fade = s_state.preview_fade;
      const float rounding = LayoutScale(10.0f);
      const ListEntry* const prev_entry = (fade < 1.0f && s_state.preview_prev_index < s_state.slots.size()) ?
                                            &s_state.slots[s_state.preview_prev_index] :
                                            nullptr;
      const bool new_has_image = static_cast<bool>(entry.preview_texture);
      const bool old_has_image = (prev_entry && prev_entry->preview_texture);

      // The letterbox backing is drawn once under both, and the old screenshot stays opaque under the new one, so
      // two screenshots blend linearly. Anything outside the new screenshot has to fade out by itself, as the aspect
      // ratios can differ. The empty tile is translucent, so fading to or from one fades both sides.
      const float backing =
        (new_has_image ? (prev_entry ? fade : 1.0f) : 0.0f) + (old_has_image ? (1.0f - fade) : 0.0f);
      if (backing > 0.0f)
        dl->AddRectFilled(image_bb.Min, image_bb.Max, ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, backing)), rounding);
      if (prev_entry)
      {
        draw_thumbnail(dl, *prev_entry, image_bb, rounding, false, 1.0f - fade);
        if (old_has_image && new_has_image)
        {
          const ImRect new_bb = FullscreenUI::CenterImage(image_bb, entry.preview_texture.get());
          dl->PushClipRect(new_bb.Min, new_bb.Max, true);
          draw_thumbnail(dl, *prev_entry, image_bb, rounding, false, 1.0f);
          dl->PopClipRect();
        }
      }
      draw_thumbnail(dl, entry, image_bb, rounding, false, prev_entry ? fade : 1.0f);

      float text_y = image_bb.Max.y + padding * 0.5f;
      RenderShadowedTextClipped(dl, font, UIStyle.MediumLargeFontSize, UIStyle.BoldFontWeight,
                                ImVec2(image_bb.Min.x, text_y), ImVec2(image_bb.Max.x, body_bb.Max.y), text_color,
                                slot_title(str, entry));
      text_y += UIStyle.MediumLargeFontSize + spacing;
      if (show_game)
      {
        RenderShadowedTextClipped(dl, font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight,
                                  ImVec2(image_bb.Min.x, text_y), ImVec2(image_bb.Max.x, body_bb.Max.y), text_color,
                                  entry.game_details);
        text_y += UIStyle.MediumFontSize + spacing;
      }
      if (entry.date.empty() || entry.date == entry.summary)
        str = entry.summary;
      else
        str.format("{} " ICON_EMOJI_MIDDLE_DOT " {}", entry.summary, entry.date);
      RenderShadowedTextClipped(dl, font, UIStyle.MediumFontSize, UIStyle.NormalFontWeight,
                                ImVec2(image_bb.Min.x, text_y), ImVec2(image_bb.Max.x, body_bb.Max.y), muted_color,
                                str);
    }

    const ImRect list_bb(ImVec2(body_bb.Min.x + preview_width + padding, body_bb.Min.y), body_bb.Max);
    ImGui::SetCursorScreenPos(list_bb.Min);
    ImGui::BeginChild("##item_list", list_bb.GetSize(), false,
                      ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoTitleBar |
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
    {
      ImGuiWindow* const window = ImGui::GetCurrentWindow();
      ImDrawList* const list_dl = window->DrawList;
      const float row_padding = LayoutScale(8.0f);
      const float row_rounding = LayoutScale(10.0f);
      const ImVec2 thumb_size = LayoutScale(64.0f, 48.0f);
      const float row_width = list_bb.GetWidth();
      const float row_height = thumb_size.y + row_padding * 2.0f;
      const ImVec2 origin = window->DC.CursorPos;

      // Keep the selected row in view and clear of the edge fade. Positions are relative to the list origin so
      // scrolling doesn't restart the highlight animation.
      const float selected_y = row_height * static_cast<float>(selected_index);
      const float fade_margin = LayoutScale(FullscreenUI::LAYOUT_SCROLL_FADE_HEIGHT);
      const ImRect selected_bb(ImVec2(origin.x, origin.y + selected_y - fade_margin),
                               ImVec2(origin.x + row_width, origin.y + selected_y + row_height + fade_margin));
      const ImRect& clip_rect = window->ClipRect;
      if (!clip_rect.Contains(selected_bb))
      {
        float scroll_target = ImGui::GetScrollY();
        if (selected_bb.Min.y < clip_rect.Min.y)
          scroll_target = (ImGui::GetScrollY() - (clip_rect.Min.y - selected_bb.Min.y));
        else if (selected_bb.Max.y > clip_rect.Max.y)
          scroll_target = (ImGui::GetScrollY() + (selected_bb.Max.y - clip_rect.Max.y));
        scroll_target = std::clamp(scroll_target, 0.0f, window->ScrollMax.y);

        if (scroll_target != s_state.scroll_animated.GetEndValue())
          s_state.scroll_animated.Start(ImGui::GetScrollY(), scroll_target, SCROLL_ANIMATION_TIME);
      }
      if (s_state.scroll_animated.IsActive())
        ImGui::SetScrollY(s_state.scroll_animated.UpdateAndGetValue());

      if (s_state.background_animated.GetEndValue() != selected_y)
        s_state.background_animated.Start(s_state.background_animated.UpdateAndGetValue(), selected_y,
                                          BG_ANIMATION_TIME);
      FullscreenUI::BeginScrollFade();
      const float highlight_y =
        origin.y +
        (s_state.background_animated.IsActive() ? s_state.background_animated.UpdateAndGetValue() : selected_y);
      list_dl->AddRectFilled(ImVec2(origin.x, highlight_y), ImVec2(origin.x + row_width, highlight_y + row_height),
                             ImGui::GetColorU32(UIStyle.PopupHighlight), row_rounding);
      list_dl->AddRect(ImVec2(origin.x, highlight_y), ImVec2(origin.x + row_width, highlight_y + row_height),
                       accent_color, row_rounding, LayoutScale(2.0f));

      const float text_height = UIStyle.MediumFontSize + spacing + UIStyle.MediumSmallFontSize;
      for (size_t i = 0; i < s_state.slots.size(); i++)
      {
        const ListEntry& entry = s_state.slots[i];
        const ImVec2 row_min(origin.x, origin.y + row_height * static_cast<float>(i));
        if (row_min.y > clip_rect.Max.y || (row_min.y + row_height) < clip_rect.Min.y)
          continue;

        const ImRect thumb_bb(row_min + ImVec2(row_padding, row_padding),
                              row_min + ImVec2(row_padding, row_padding) + thumb_size);
        draw_thumbnail(list_dl, entry, thumb_bb, LayoutScale(6.0f), true, 1.0f);

        const ImVec2 text_min(thumb_bb.Max.x + row_padding * 1.5f, row_min.y + (row_height - text_height) * 0.5f);
        const ImVec2 text_max(row_min.x + row_width - row_padding, row_min.y + row_height);
        RenderShadowedTextClipped(list_dl, font, UIStyle.MediumFontSize, UIStyle.BoldFontWeight, text_min, text_max,
                                  text_color, slot_title(str, entry));
        RenderShadowedTextClipped(list_dl, font, UIStyle.MediumSmallFontSize, UIStyle.NormalFontWeight,
                                  ImVec2(text_min.x, text_min.y + UIStyle.MediumFontSize + spacing), text_max,
                                  muted_color, entry.summary);
      }

      FullscreenUI::EndScrollFade();
      ImGui::ItemSize(ImVec2(row_width, row_height * static_cast<float>(s_state.slots.size())));
    }
    ImGui::EndChild();
  }
  ImGui::End();

  ImGui::PopStyleVar(4);
  ImGui::PopStyleColor(1);

  // auto-close
  if (!s_state.is_closing)
  {
    s_state.open_time += io.DeltaTime;
    if (s_state.open_time >= s_state.close_time)
    {
      Close();
    }
    else if (ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
      // Need to cancel the hotkey bindings, otherwise the pause menu will open.
      // This is a bit janky because if the key is released before the core thread picks it up,
      // it'll be too late. Chances of that are pretty slim.
      Host::RunOnCoreThread([]() { InputManager::ClearBindStateFromSource(InputManager::MakeHostKeyboardKey(0)); });
      Close();
    }
  }
}

s32 SaveStateSelectorUI::GetCurrentSlot()
{
  return s_state.current_slot + 1;
}

bool SaveStateSelectorUI::IsCurrentSlotGlobal()
{
  return s_state.current_slot_global;
}

void SaveStateSelectorUI::LoadCurrentSlot()
{
  DebugAssert(VideoThread::IsOnThread());

  Host::RunOnCoreThread(
    [global = IsCurrentSlotGlobal(), slot = GetCurrentSlot()]() { System::LoadStateFromSlot(global, slot); });

  Close();
}

void SaveStateSelectorUI::SaveCurrentSlot()
{
  Host::RunOnCoreThread(
    [global = IsCurrentSlotGlobal(), slot = GetCurrentSlot()]() { System::SaveStateToSlot(global, slot); });

  Close();
}

void SaveStateSelectorUI::ShowSlotOSDMessage()
{
  const std::string path = IsCurrentSlotGlobal() ?
                             System::GetGlobalSaveStatePath(GetCurrentSlot()) :
                             System::GetGameSaveStatePath(VideoThread::GetGameSerial(), GetCurrentSlot());
  FILESYSTEM_STAT_DATA sd;
  std::string date;
  if (!path.empty() && FileSystem::StatFile(path.c_str(), &sd))
  {
    date = fmt::format(TRANSLATE_FS("SaveStateSelectorUI", "Saved {}"),
                       Host::FormatRelativeDateTime(sd.ModificationTime, false, false));
  }
  else
  {
    date = TRANSLATE_STR("SaveStateSelectorUI", "No save in this slot.");
  }

  Host::AddIconOSDMessage(
    OSDMessageType::Quick, "ShowSlotOSDMessage", ICON_EMOJI_MAGNIFIYING_GLASS_TILTED_LEFT,
    IsCurrentSlotGlobal() ?
      fmt::format(TRANSLATE_FS("SaveStateSelectorUI", "Global Save Slot {} selected."), GetCurrentSlot()) :
      fmt::format(TRANSLATE_FS("SaveStateSelectorUI", "Save Slot {0} selected."), GetCurrentSlot()),
    std::move(date));
}

void ImGuiManager::RenderOverlayWindows()
{
  const System::State state = System::GetState();
  if (state == System::State::Paused || state == System::State::Running)
  {
    if (SaveStateSelectorUI::s_state.is_open)
      SaveStateSelectorUI::Draw();
  }
}

void ImGuiManager::DestroyOverlayTextures()
{
  SaveStateSelectorUI::DestroyTextures();
}
