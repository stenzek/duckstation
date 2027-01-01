// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "imgui_manager.h"
#include "gpu_device.h"
#include "image.h"
#include "input_manager.h"
#include "shadergen.h"
#include "translation.h"

// TODO: Remove me when GPUDevice config is also cleaned up.
#include "core/core.h"
#include "core/fullscreenui.h"
#include "core/fullscreenui_widgets.h"
#include "core/host.h"
#include "core/settings.h"
#include "core/system_private.h"
#include "core/video_thread.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/easing.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"
#include "common/thirdparty/usb_key_code_data.h"
#include "common/threading.h"
#include "common/timer.h"

#include <IconsEmoji.h>
#include <IconsFontAwesome.h>
#include <dyn_freetype.h>
#include <dyn_plutosvg.h>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_freetype.h>
#include <imgui_internal.h>

#include <atomic>
#include <cmath>
#include <deque>
#include <limits>
#include <mutex>
#include <type_traits>

LOG_CHANNEL(ImGuiManager);

namespace ImGuiManager {
namespace {

struct SoftwareCursor
{
  std::string image_path;
  std::unique_ptr<GPUTexture> texture;
  u32 color;
  float scale;
  float extent_x;
  float extent_y;
  std::pair<float, float> pos;
};

struct PostedOSDMessage
{
  std::string key;
  std::string icon;
  std::string title;
  std::string text;
  OSDMessageType type;
  OSDMessageIconType icon_type;
};

struct OSDMessage
{
  std::string key;
  std::string icon;
  std::string title;
  std::string text;
  Timer::Value start_time;
  Timer::Value move_time;
  float duration;
  float target_y;
  float last_y;
  OSDMessageType type;
  OSDMessageIconType icon_type;
};

} // namespace

static_assert(std::is_same_v<WCharType, ImWchar>);
static_assert(std::extent_v<decltype(ImGuiIO::MouseDown)> == ImGuiMouseButton_COUNT);

static float GetGlobalPrescale();
static float GetFixedFontWeight();
static void UpdateScale();
static void SetStyle(ImGuiStyle& style, float scale);
static u32 GetTextFontIndex();
static u32 GetFixedFontIndex();
static bool LoadFontFile(DynamicHeapArray<u8>& font_data, const char* font_name, Error* error);
static bool LoadFontData(Error* error);
static bool DeferredFontDataCallback(ImFontConfig* src);
static void ReloadFontDataIfActive();
static bool CreateFontAtlas(Error* error);
static bool CompilePipelines(Error* error);
static void UpdateTextures(const ImDrawData* draw_data);
static void DrawWithNearestSampler(const ImDrawList* parent_list, const ImDrawCmd* cmd, u32 base_vertex,
                                   u32 base_index);
static void DestroyTextures(bool recycle);
static void SetCommonIOOptions(ImGuiIO& io, ImGuiPlatformIO& pio);
static void SetImKeyState(ImGuiIO& io, ImGuiKey imkey, bool pressed);
static ImGuiMouseSource GetPointerMouseSource();
static const char* GetClipboardTextImpl(ImGuiContext* ctx);
static void SetClipboardTextImpl(ImGuiContext* ctx, const char* text);
static OSDMessageIconType GetOSDMessageIconType(std::string_view icon);
static void AddOSDMessage(OSDMessageType type, std::string key, OSDMessageIconType icon_type, std::string icon,
                          std::string title, std::string message);
static void RemoveKeyedOSDMessage(std::string key);
static void ClearOSDMessages();
static void UpdateOSDMessageRunIdle(const std::unique_lock<Threading::Mutex>& lock);
static void AcquirePendingOSDMessages(Timer::Value current_time);
static void DrawOSDMessages(Timer::Value current_time);
static void CreateSoftwareCursorTextures();
static void UpdateSoftwareCursorTexture(SoftwareCursor& cursor, const std::string& image_path);
static void DestroySoftwareCursorTextures();
static void DrawSoftwareCursor(const SoftwareCursor& sc, const std::pair<float, float>& pos);
static std::optional<ImGuiKey> MapHostKeyEventToImGuiKey(u32 key);

static constexpr float OSD_FADE_IN_TIME = 0.2f;
static constexpr float OSD_FADE_OUT_TIME = 0.4f;

static constexpr std::array<const char*, static_cast<size_t>(LanguageFont::MaxCount)> LANGUAGE_FONT_NAMES = {{
  nullptr,                                     // Default
  "NotoSansSC-VariableFont_wght.ttf",          // Chinese
  "NotoSansJP-VariableFont_wght.ttf",          // Japanese
  "NotoSansKR-VariableFont_wght.ttf",          // Korean
  "NotoSansHebrew-VariableFont_wdth,wght.ttf", // Hebrew
}};

#define ENUMERATE_TEXT_FONT_NAMES(X)                                                                                   \
  X("Roboto", "Roboto", "Roboto-VariableFont_wdth,wght.ttf")                                                           \
  X("Bitcount", "Bitcount", "BitcountPropSingle-VariableFont_CRSV,ELSH,ELXP,slnt,wght.ttf")                            \
  X("PixelifySans", "Pixelify Sans", "PixelifySans-VariableFont_wght.ttf")                                             \
  X("Handjet", "Handjet", "Handjet-VariableFont_ELGR,ELSH,wght.ttf")                                                   \
  X("Orbitron", "Orbitron", "Orbitron-VariableFont_wght.ttf")                                                          \
  X("Tektur", "Tektur", "Tektur-VariableFont_wdth,wght.ttf")                                                           \
  X("PlusJakartaSans", "Plus Jakarta Sans", "PlusJakartaSans-VariableFont_wght.ttf")                                   \
  X("Manrope", "Manrope", "Manrope-VariableFont_wght.ttf")                                                             \
  X("Jersey25", "Jersey 25", "Jersey25-Regular.ttf")                                                                   \
  X("VT323", "VT323", "VT323-Regular.ttf")                                                                             \
  X("GoogleSansCode", "Google Sans Code", "GoogleSansCode-VariableFont_wght.ttf")                                      \
  X("KodeMono", "Kode Mono", "KodeMono-VariableFont_wght.ttf")                                                         \
  X("RobotoMono", "Roboto Mono", "RobotoMono-VariableFont_wght.ttf")

static constexpr const std::array TEXT_FONT_NAMES = {
#define ADD_TEXT_FONT(name, display_name, filename) name,
  ENUMERATE_TEXT_FONT_NAMES(ADD_TEXT_FONT)
#undef ADD_TEXT_FONT
};

static constexpr const std::array TEXT_FONT_DISPLAY_NAMES = {
#define ADD_TEXT_FONT(name, display_name, filename) display_name,
  ENUMERATE_TEXT_FONT_NAMES(ADD_TEXT_FONT)
#undef ADD_TEXT_FONT
};

static constexpr const std::array TEXT_FONT_FILENAMES = {
#define ADD_TEXT_FONT(name, display_name, filename) filename,
  ENUMERATE_TEXT_FONT_NAMES(ADD_TEXT_FONT)
#undef ADD_TEXT_FONT
};

#undef ENUMERATE_TEXT_FONT_NAMES

static constexpr const char* DEFAULT_TEXT_FONT_NAME = TEXT_FONT_NAMES[0];

#define ENUMERATE_FIXED_FONT_NAMES(X)                                                                                  \
  X("RobotoMono", "Roboto Mono", "RobotoMono-VariableFont_wght.ttf")                                                   \
  X("GoogleSansCode", "Google Sans Code", "GoogleSansCode-VariableFont_wght.ttf")                                      \
  X("KodeMono", "Kode Mono", "KodeMono-VariableFont_wght.ttf")                                                         \
  X("Bitcount", "Bitcount", "BitcountPropSingle-VariableFont_CRSV,ELSH,ELXP,slnt,wght.ttf")

static constexpr const std::array FIXED_FONT_NAMES = {
#define ADD_FIXED_FONT(name, display_name, filename) name,
  ENUMERATE_FIXED_FONT_NAMES(ADD_FIXED_FONT)
#undef ADD_FIXED_FONT
};

static constexpr const std::array FIXED_FONT_DISPLAY_NAMES = {
#define ADD_FIXED_FONT(name, display_name, filename) display_name,
  ENUMERATE_FIXED_FONT_NAMES(ADD_FIXED_FONT)
#undef ADD_FIXED_FONT
};

static constexpr const std::array FIXED_FONT_FILENAMES = {
#define ADD_FIXED_FONT(name, display_name, filename) filename,
  ENUMERATE_FIXED_FONT_NAMES(ADD_FIXED_FONT)
#undef ADD_FIXED_FONT
};

#undef ENUMERATE_FIXED_FONT_NAMES

static constexpr const char* DEFAULT_FIXED_FONT_NAME = FIXED_FONT_NAMES[0];
static constexpr const char* FA_FONT_NAME = FONT_ICON_FILE_NAME_FAS;
static constexpr const char* PF_FONT_NAME = "promptfont.otf";
static constexpr const char* EMOJI_FONT_NAME = "TwitterColorEmoji-SVGinOT.ttf";

static constexpr float DEFAULT_TEXT_FONT_WEIGHT = 400.0f;
static constexpr float DEFAULT_FIXED_FONT_WEIGHT_LODPI = 500.0f;
static constexpr float DEFAULT_FIXED_FONT_WEIGHT_HIDPI = 400.0f;

namespace {

struct ALIGN_TO_CACHE_LINE State
{
  // Shared between both threads

  // These are only read as flags and don't publish any other data, so relaxed ordering is enough. The CPU thread never
  // touches the context, and the work it posts to the GPU thread checks imgui_context itself.

  // Mirror of context != nullptr that can be read atomically by core thread.
  std::atomic_bool imgui_has_context{false};

  // Cached ImGui input requests, used to know when to dispatch events.
  std::atomic_bool imgui_wants_keyboard{false};
  std::atomic_bool imgui_wants_mouse{false};
  std::atomic_bool imgui_wants_text_input{false};

  // Whether pointer 0 is a touchscreen rather than a mouse. Relaxed, because it doesn't publish any other data: button
  // events read it on the CPU thread that writes it, and NewFrame() only uses it for that frame's source.
  std::atomic_bool pointer_is_touchscreen{false};

  std::array<ImGuiManager::SoftwareCursor, InputManager::MAX_SOFTWARE_CURSORS> software_cursors = {};

  std::deque<PostedOSDMessage> osd_posted_messages;
  Threading::Mutex osd_messages_lock;

  // Owned by GPU thread
  ALIGN_TO_CACHE_LINE ImGuiContext* imgui_context = nullptr;
  Timer::Value last_render_time = 0;

  float global_scale = 0.0f;
  GPUTextureFormat window_format = GPUTextureFormat::Unknown;
  bool scale_changed = false;

  // we maintain a second copy of the stick state here so we can map it to the dpad
  std::array<s8, 2> left_stick_axis_state = {};
  InputManager::GamepadButtonType gamepad_button_type = InputManager::GamepadButtonType::Unknown;
  bool swap_gamepad_face_buttons = false;
  bool notification_draw_list_used = false;

  std::unique_ptr<GPUPipeline> imgui_pipeline;
  GSMatrix4x4 projection_matrix = GSMatrix4x4::Identity();

  ImFont* text_font = nullptr;
  ImFont* fixed_font = nullptr;

  ImDrawList notification_draw_list{nullptr};
  ImDrawData notification_draw_data;

  std::deque<OSDMessage> osd_active_messages;
  float osd_messages_end_y = 0.0f;

  LanguageFontOrder text_font_order = ImGuiManager::GetLanguageTextFontOrder();
  u32 text_font_index = 0;
  u32 fixed_font_index = 0;

  std::array<DynamicHeapArray<u8>, static_cast<size_t>(LanguageFont::MaxCount)> text_fonts_data;
  DynamicHeapArray<u8> fixed_font_data;
  DynamicHeapArray<u8> icon_fa_font_data;
  DynamicHeapArray<u8> icon_pf_font_data;
  DynamicHeapArray<u8> emoji_font_data;
};

} // namespace

static State s_state;

} // namespace ImGuiManager

ImGuiManager::LanguageFontOrder ImGuiManager::GetLanguageTextFontOrder()
{
  return {LanguageFont::Default, LanguageFont::Japanese, LanguageFont::Chinese, LanguageFont::Korean,
          LanguageFont::Default};
}

void ImGuiManager::SetLanguageFontOrder(const LanguageFontOrder& order)
{
  if (s_state.text_font_order == order)
    return;

  s_state.text_font_order = order;
  ReloadFontDataIfActive();
}

std::span<const char* const> ImGuiManager::GetTextFontNames()
{
  return TEXT_FONT_NAMES;
}

std::span<const char* const> ImGuiManager::GetTextFontDisplayNames()
{
  return TEXT_FONT_DISPLAY_NAMES;
}

const char* ImGuiManager::GetDefaultTextFontName()
{
  return DEFAULT_TEXT_FONT_NAME;
}

u32 ImGuiManager::GetTextFontIndex()
{
  const TinyString name =
    Core::GetBaseTinyStringSettingValue(Settings::INTERFACE_SECTION_NAME, "ImGuiTextFont", DEFAULT_TEXT_FONT_NAME);

  // must be a valid name
  const auto it = std::ranges::find_if(TEXT_FONT_NAMES, [&name](const char* n) { return (name == n); });
  if (it == TEXT_FONT_NAMES.end()) [[unlikely]]
  {
    ERROR_LOG("Invalid text font name: {}", name);
    return 0;
  }

  return static_cast<u32>(std::distance(TEXT_FONT_NAMES.begin(), it));
}

void ImGuiManager::UpdateTextFont()
{
  if (!IsInitialized())
    return;

  const u32 new_index = GetTextFontIndex();
  if (new_index == s_state.text_font_index)
    return;

  s_state.text_font_index = new_index;

  // Force the actual font data to reload.
  s_state.text_fonts_data[static_cast<size_t>(LanguageFont::Default)].deallocate();

  ReloadFontDataIfActive();
}

std::span<const char* const> ImGuiManager::GetFixedFontNames()
{
  return FIXED_FONT_NAMES;
}

std::span<const char* const> ImGuiManager::GetFixedFontDisplayNames()
{
  return FIXED_FONT_DISPLAY_NAMES;
}

const char* ImGuiManager::GetDefaultFixedFontName()
{
  return DEFAULT_FIXED_FONT_NAME;
}

u32 ImGuiManager::GetFixedFontIndex()
{
  const TinyString name =
    Core::GetBaseTinyStringSettingValue(Settings::INTERFACE_SECTION_NAME, "ImGuiFixedFont", DEFAULT_FIXED_FONT_NAME);

  // must be a valid name
  const auto it = std::ranges::find_if(FIXED_FONT_NAMES, [&name](const char* n) { return (name == n); });
  if (it == FIXED_FONT_NAMES.end()) [[unlikely]]
  {
    ERROR_LOG("Invalid fixed font name: {}", name);
    return 0;
  }

  return static_cast<u32>(std::distance(FIXED_FONT_NAMES.begin(), it));
}

void ImGuiManager::UpdateFixedFont()
{
  if (!IsInitialized())
    return;

  const u32 new_index = GetFixedFontIndex();
  if (new_index == s_state.fixed_font_index)
    return;

  s_state.fixed_font_index = new_index;

  // Force the actual font data to reload.
  s_state.fixed_font_data.deallocate();

  ReloadFontDataIfActive();
}

bool ImGuiManager::Initialize(Error* error)
{
  // Requires both freetype and plutosvg.
  if (!g_dyn_freetype.Open(error) || !g_dyn_plutosvg.Open(error)) [[unlikely]]
    return false;

  s_state.text_font_index = GetTextFontIndex();
  s_state.fixed_font_index = GetFixedFontIndex();

  if (!LoadFontData(error))
  {
    Error::AddPrefix(error, "Failed to load font data: ");
    return false;
  }

  GPUSwapChain* const main_swap_chain = g_gpu_device->GetMainSwapChain();

  s_state.global_scale = std::max((main_swap_chain ? main_swap_chain->GetScale() : 1.0f) * GetGlobalPrescale(), 1.0f);
  s_state.scale_changed = false;
  s_state.gamepad_button_type = InputManager::GetLastGamepadButtonType();

  s_state.imgui_context = ImGui::CreateContext();
  s_state.notification_draw_list._SetDrawListSharedData(ImGui::GetDrawListSharedData());
  s_state.notification_draw_list._OwnerName = "##Notifications";

  ImGuiIO& io = s_state.imgui_context->IO;
  io.IniFilename = nullptr;
  io.BackendFlags |=
    ImGuiBackendFlags_HasGamepad | ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
  io.ConfigFlags |=
    ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NoMouseCursorChange;
  SetCommonIOOptions(io, s_state.imgui_context->PlatformIO);

  s_state.last_render_time = Timer::GetCurrentValue();
  s_state.window_format = main_swap_chain ? main_swap_chain->GetFormat() : GPUTextureFormat::RGBA8;
  io.DisplaySize = main_swap_chain ? ImVec2(static_cast<float>(main_swap_chain->GetWidth()),
                                            static_cast<float>(main_swap_chain->GetHeight())) :
                                     ImVec2();
  io.DisplayFramebufferScale = ImVec2(1, 1); // We already scale things ourselves, this would double-apply scaling

  SetStyle(s_state.imgui_context->Style, s_state.global_scale);
  FullscreenUI::UpdateTheme();
  FullscreenUI::UpdateLayoutScale();

  if (!CreateFontAtlas(error) || !CompilePipelines(error) || !FullscreenUI::InitializeWidgets(error))
    return false;

  NewFrame(Timer::GetCurrentValue());

  CreateSoftwareCursorTextures();

  s_state.imgui_has_context.store(true, std::memory_order_relaxed);
  return true;
}

void ImGuiManager::Shutdown()
{
  s_state.imgui_has_context.store(false, std::memory_order_relaxed);

  DestroySoftwareCursorTextures();

  FullscreenUI::Shutdown();
  FullscreenUI::ShutdownWidgets();

  s_state.text_font = nullptr;
  s_state.fixed_font = nullptr;
  FullscreenUI::SetFont(nullptr);

  s_state.imgui_pipeline.reset();
  s_state.notification_draw_data.Clear();
  s_state.notification_draw_list._SetDrawListSharedData(nullptr);
  s_state.notification_draw_list_used = false;

  if (s_state.imgui_context)
  {
    for (ImTextureData* tex : s_state.imgui_context->IO.Fonts->TexList)
    {
      if (tex->Status == ImTextureStatus_Destroyed)
        continue;

      delete std::exchange(tex->TexID, nullptr);
      tex->Status = ImTextureStatus_Destroyed;
    }

    ImGui::DestroyContext(s_state.imgui_context);
    s_state.imgui_context = nullptr;
  }

  // Don't keep fonts in memory while nothing is running, they're reloaded on the next initialize.
  for (DynamicHeapArray<u8>& font_data : s_state.text_fonts_data)
    font_data.deallocate();
  s_state.fixed_font_data.deallocate();
  s_state.icon_fa_font_data.deallocate();
  s_state.icon_pf_font_data.deallocate();
  s_state.emoji_font_data.deallocate();

  s_state.imgui_wants_keyboard.store(false, std::memory_order_relaxed);
  s_state.imgui_wants_text_input.store(false, std::memory_order_relaxed);
  s_state.imgui_wants_mouse.store(false, std::memory_order_relaxed);
}

bool ImGuiManager::CreateGPUResources(Error* error)
{
  if (!CompilePipelines(error))
    return false;

  if (!FullscreenUI::CreateWidgetsGPUResources(error))
    return false;

  CreateSoftwareCursorTextures();

  // Font textures get created on render.
  return true;
}

void ImGuiManager::DestroyGPUResources()
{
  DestroySoftwareCursorTextures();

  FullscreenUI::DestroyGPUResources();
  FullscreenUI::DestroyWidgetsGPUResources();

  s_state.imgui_pipeline.reset();

  if (s_state.imgui_context)
    DestroyTextures(false);
}

bool ImGuiManager::IsInitialized()
{
  return (s_state.imgui_context != nullptr);
}

void ImGuiManager::WindowResized(GPUTextureFormat format, float width, float height)
{
  if (s_state.window_format != format) [[unlikely]]
  {
    Error error;
    s_state.window_format = format;
    if (!CompilePipelines(&error))
    {
      error.AddPrefix("Failed to compile pipelines after window format change:\n");
      VideoThread::ReportFatalErrorAndShutdown(error.GetDescription());
      return;
    }
  }

  ImGui::GetMainViewport()->Size = ImGui::GetIO().DisplaySize = ImVec2(width, height);

  // Rotating with prerotation keeps the framebuffer size the same, so the blur texture won't be reallocated.
  FullscreenUI::InvalidateBlurBackground();

  // Scale might have changed as a result of window resize.
  RequestScaleUpdate();
}

void ImGuiManager::RequestScaleUpdate()
{
  // Might need to update the scale.
  s_state.scale_changed = true;
}

float ImGuiManager::GetGlobalPrescale()
{
  return g_gpu_settings.display_osd_scale / 100.0f;
}

float ImGuiManager::GetFixedFontWeight()
{
  return (s_state.global_scale >= 1.5f) ? DEFAULT_FIXED_FONT_WEIGHT_HIDPI : DEFAULT_FIXED_FONT_WEIGHT_LODPI;
}

void ImGuiManager::UpdateScale()
{
  const float window_scale =
    (g_gpu_device && g_gpu_device->HasMainSwapChain()) ? g_gpu_device->GetMainSwapChain()->GetScale() : 1.0f;
  const float scale = std::max(window_scale * GetGlobalPrescale(), 1.0f);
  const bool scale_changed = (scale != s_state.global_scale);

  if (!FullscreenUI::UpdateLayoutScale() && !scale_changed)
    return;

  if (scale_changed)
  {
    s_state.global_scale = scale;
    SetStyle(s_state.imgui_context->Style, s_state.global_scale);
  }

  // update default fixed font weight
  s_state.fixed_font->DefaultWeight = GetFixedFontWeight();

  // force font GC
  ImGui::GetIO().Fonts->CompactCache();
}

void ImGuiManager::NewFrame(u64 current_time)
{
  ImGuiIO& io = ImGui::GetIO();
  io.DeltaTime =
    std::max(static_cast<float>(Timer::ConvertValueToSeconds(current_time - s_state.last_render_time)), 0.0f);
  std::tie(s_state.imgui_context->IO.MousePos.x, s_state.imgui_context->IO.MousePos.y) =
    InputManager::GetPointerAbsolutePosition(0);

  // the position isn't queued, so its source isn't either
  io.MouseSource = GetPointerMouseSource();
  s_state.last_render_time = current_time;

  if (s_state.scale_changed)
  {
    s_state.scale_changed = false;
    UpdateScale();
  }

  ImGui::NewFrame();
  s_state.notification_draw_list_used = false;

  // Disable nav input on the implicit (Debug##Default) window. Otherwise we end up requesting keyboard
  // focus when there's nothing there. We use GetCurrentWindowRead() because otherwise it'll make it visible.
  ImGui::GetCurrentWindowRead()->Flags |= ImGuiWindowFlags_NoNavInputs;
  s_state.imgui_wants_keyboard.store(io.WantCaptureKeyboard, std::memory_order_relaxed);
  s_state.imgui_wants_text_input.store(io.WantTextInput, std::memory_order_relaxed);
  s_state.imgui_wants_mouse.store(io.WantCaptureMouse, std::memory_order_relaxed);
}

bool ImGuiManager::CompilePipelines(Error* error)
{
  const RenderAPI render_api = g_gpu_device->GetRenderAPI();
  const GPUDevice::Features features = g_gpu_device->GetFeatures();
  const ShaderGen shadergen(render_api, ShaderGen::GetShaderLanguageForAPI(render_api), features.dual_source_blend,
                            features.framebuffer_fetch);

  std::unique_ptr<GPUShader> imgui_vs = g_gpu_device->CreateShader(GPUShaderStage::Vertex, shadergen.GetLanguage(),
                                                                   shadergen.GenerateImGuiVertexShader(), error);
  std::unique_ptr<GPUShader> imgui_fs = g_gpu_device->CreateShader(GPUShaderStage::Fragment, shadergen.GetLanguage(),
                                                                   shadergen.GenerateImGuiFragmentShader(), error);
  if (!imgui_vs || !imgui_fs)
  {
    Error::AddPrefix(error, "Failed to compile ImGui shaders: ");
    return false;
  }
  GL_OBJECT_NAME(imgui_vs, "ImGui Vertex Shader");
  GL_OBJECT_NAME(imgui_fs, "ImGui Fragment Shader");

  static constexpr GPUPipeline::VertexAttribute imgui_attributes[] = {
    GPUPipeline::VertexAttribute::Make(0, GPUPipeline::VertexAttribute::Semantic::Position, 0,
                                       GPUPipeline::VertexAttribute::Type::Float, 2, OFFSETOF(ImDrawVert, pos)),
    GPUPipeline::VertexAttribute::Make(1, GPUPipeline::VertexAttribute::Semantic::TexCoord, 0,
                                       GPUPipeline::VertexAttribute::Type::Float, 2, OFFSETOF(ImDrawVert, uv)),
    GPUPipeline::VertexAttribute::Make(2, GPUPipeline::VertexAttribute::Semantic::Color, 0,
                                       GPUPipeline::VertexAttribute::Type::UNorm8, 4, OFFSETOF(ImDrawVert, col)),
  };

  GPUPipeline::GraphicsConfig plconfig;
  plconfig.layout = GPUPipeline::Layout::SingleTextureAndUBO;
  plconfig.input_layout.vertex_attributes = imgui_attributes;
  plconfig.input_layout.vertex_stride = sizeof(ImDrawVert);
  plconfig.primitive = GPUPipeline::Primitive::Triangles;
  plconfig.rasterization = GPUPipeline::RasterizationState::GetNoCullState();
  plconfig.depth = GPUPipeline::DepthState::GetNoTestsState();
  plconfig.blend = GPUPipeline::BlendState::GetAlphaBlendingState();
  plconfig.blend.write_mask = 0x7;
  plconfig.SetTargetFormats(s_state.window_format);
  plconfig.render_pass_flags = GPUPipeline::NoRenderPassFlags;
  plconfig.vertex_shader = imgui_vs.get();
  plconfig.geometry_shader = nullptr;
  plconfig.fragment_shader = imgui_fs.get();

  s_state.imgui_pipeline = g_gpu_device->CreatePipeline(plconfig, error);
  if (!s_state.imgui_pipeline)
  {
    Error::AddPrefix(error, "Failed to compile ImGui pipeline: ");
    return false;
  }

  GL_OBJECT_NAME(s_state.imgui_pipeline, "ImGui Pipeline");
  return true;
}

void ImGuiManager::CreateDrawLists()
{
  ImGui::EndFrame();
  ImGui::Render();
  UpdateTextures(ImGui::GetDrawData());
}

ImDrawList* ImGuiManager::GetOverlayDrawList()
{
  if (!FullscreenUI::IsTransitionActive())
    return ImGui::GetForegroundDrawList();

  ImDrawList* const dl = &s_state.notification_draw_list;
  if (!s_state.notification_draw_list_used)
  {
    const ImGuiIO& io = ImGui::GetIO();
    dl->_ResetForNewFrame();
    dl->PushTexture(io.Fonts->TexRef);
    dl->PushClipRect(ImVec2(), io.DisplaySize, false);
    s_state.notification_draw_list_used = true;
  }

  return dl;
}

const ImDrawData* ImGuiManager::GetOverlayDrawData()
{
  if (!s_state.notification_draw_list_used || s_state.notification_draw_list.IdxBuffer.empty())
    return nullptr;

  const ImGuiIO& io = ImGui::GetIO();
  ImDrawData& draw_data = s_state.notification_draw_data;
  draw_data.Clear();
  draw_data.Valid = true;
  draw_data.DisplaySize = io.DisplaySize;
  draw_data.FramebufferScale = io.DisplayFramebufferScale;
  draw_data.OwnerViewport = ImGui::GetMainViewport();
  draw_data.Textures = &io.Fonts->TexList;
  draw_data.AddDrawList(&s_state.notification_draw_list);
  return &draw_data;
}

void ImGuiManager::RenderDrawLists(const ImDrawData* draw_data, u32 window_width, u32 window_height,
                                   WindowInfoPrerotation prerotation)
{
  struct alignas(VECTOR_ALIGNMENT) ImGuiUniforms
  {
    GSMatrix4x4 mproj;
    float blur_texture_scale[2];
    float blur_background_weight;
    float inv_blur_background_weight;
  };

  UpdateTextures(draw_data);

  if (draw_data->CmdLists.empty())
    return;

  const GSVector2i window_size = GSVector2i(static_cast<s32>(window_width), static_cast<s32>(window_height));
  const u32 post_rotated_width =
    WindowInfo::ShouldSwapDimensionsForPreRotation(prerotation) ? window_height : window_width;
  const u32 post_rotated_height =
    WindowInfo::ShouldSwapDimensionsForPreRotation(prerotation) ? window_width : window_height;

  g_gpu_device->SetViewport(0, 0, static_cast<s32>(post_rotated_width), static_cast<s32>(post_rotated_height));
  g_gpu_device->SetPipeline(s_state.imgui_pipeline.get());

  const bool prerotated = (prerotation != WindowInfoPrerotation::Identity);

  // Include the blur in the uniforms so we don't need a second buffer. The texture scale might be invalid if
  // blur isn't active, but it won't be used in that case. We use a UBO rather than push constants in case
  // the command buffer needs to be flushed mid-render.
  ImGuiUniforms uniforms;
  uniforms.mproj = GSMatrix4x4::OffCenterOrthographicProjection(0.0f, 0.0f, static_cast<float>(window_width),
                                                                static_cast<float>(window_height), 0.0f, 1.0f);
  if (prerotation >= WindowInfoPrerotation::HorizontalMirror)
  {
    // Mirrored horizontally, then rotated.
    uniforms.mproj = GSMatrix4x4::OffCenterOrthographicProjection(static_cast<float>(window_width), 0.0f, 0.0f,
                                                                  static_cast<float>(window_height), 0.0f, 1.0f);
  }
  if (prerotated)
    uniforms.mproj = GSMatrix4x4::RotationZ(WindowInfo::GetZRotationForPreRotation(prerotation)) * uniforms.mproj;
  s_state.projection_matrix = uniforms.mproj;
  GSVector2::store<true>(uniforms.blur_texture_scale, FullscreenUI::GetBlurTextureScale());
  uniforms.blur_background_weight = FullscreenUI::UIStyle.BlurBackgroundWeight;
  uniforms.inv_blur_background_weight = 1.0f - FullscreenUI::UIStyle.BlurBackgroundWeight;
  g_gpu_device->UploadUniformBuffer(&uniforms, sizeof(uniforms));

  // Render command lists
  const bool flip = g_gpu_device->UsesLowerLeftOrigin();
  for (int n = 0; n < draw_data->CmdLists.Size; n++)
  {
    const ImDrawList* cmd_list = draw_data->CmdLists[n];
    static_assert(sizeof(ImDrawIdx) == sizeof(GPUDevice::DrawIndex));

    u32 base_vertex = 0, base_index = 0;
    if (!cmd_list->IdxBuffer.empty())
    {
      g_gpu_device->UploadVertexBuffer(cmd_list->VtxBuffer.Data, sizeof(ImDrawVert), cmd_list->VtxBuffer.Size,
                                       &base_vertex);
      g_gpu_device->UploadIndexBuffer(cmd_list->IdxBuffer.Data, cmd_list->IdxBuffer.Size, &base_index);
    }

    for (int cmd_i = 0; cmd_i < cmd_list->CmdBuffer.Size; cmd_i++)
    {
      const ImDrawCmd* pcmd = &cmd_list->CmdBuffer[cmd_i];

      if ((pcmd->ElemCount == 0 && !pcmd->UserCallback) || pcmd->ClipRect.z <= pcmd->ClipRect.x ||
          pcmd->ClipRect.w <= pcmd->ClipRect.y)
      {
        continue;
      }

      GSVector4i clip = GSVector4i(GSVector4::load<false>(&pcmd->ClipRect.x));

      if (prerotated)
        clip = GPUSwapChain::PreRotateClipRect(prerotation, window_size, clip);
      if (flip)
        clip = g_gpu_device->FlipToLowerLeft(clip, post_rotated_height);

      g_gpu_device->SetScissor(clip);

      if (pcmd->UserCallback) [[unlikely]]
      {
        pcmd->UserCallback(cmd_list, pcmd, base_vertex, base_index);
        g_gpu_device->SetPipeline(s_state.imgui_pipeline.get());
      }
      else
      {
        g_gpu_device->SetTextureSampler(0, pcmd->GetTexID(), g_gpu_device->GetLinearSampler());
        g_gpu_device->DrawIndexed(pcmd->ElemCount, base_index + pcmd->IdxOffset, base_vertex + pcmd->VtxOffset);
      }
    }
  }
}

void ImGuiManager::PushNearestSampler(ImDrawList* dl, GPUTexture* texture)
{
  dl->PushTexture(texture);

  // The push can merge with the previous command, so flush it. The callback is set in PopNearestSampler(), imgui
  // asserts if a command with a callback changes vertex offset.
  if (dl->CmdBuffer.back().ElemCount > 0)
    dl->AddDrawCmd();
}

void ImGuiManager::PopNearestSampler(ImDrawList* dl)
{
  if (dl->CmdBuffer.back().ElemCount > 0)
  {
    dl->CmdBuffer.back().UserCallback = &DrawWithNearestSampler;
    dl->AddDrawCmd();
  }

  dl->PopTexture();
}

void ImGuiManager::DrawWithNearestSampler(const ImDrawList* parent_list, const ImDrawCmd* cmd, u32 base_vertex,
                                          u32 base_index)
{
  g_gpu_device->SetTextureSampler(0, cmd->GetTexID(), g_gpu_device->GetNearestSampler());
  g_gpu_device->DrawIndexed(cmd->ElemCount, base_index + cmd->IdxOffset, base_vertex + cmd->VtxOffset);
}

const GSMatrix4x4& ImGuiManager::GetCurrentProjectionMatrix()
{
  return s_state.projection_matrix;
}

void ImGuiManager::UpdateTextures(const ImDrawData* draw_data)
{
  for (ImTextureData* const tex : *draw_data->Textures)
  {
    switch (tex->Status)
    {
      case ImTextureStatus_WantCreate:
      {
        DebugAssert(tex->Format == ImTextureFormat_RGBA32);
        DEV_LOG("Create {}x{} ImGui texture", tex->Width, tex->Height);

        Error error;
        std::unique_ptr<GPUTexture> gtex = g_gpu_device->FetchTexture(
          tex->Width, tex->Height, 1, 1, 1, GPUTexture::Type::Texture, GPUTextureFormat::RGBA8, GPUTexture::Flags::None,
          tex->GetPixels(), tex->GetPitch(), &error);
        if (!gtex) [[unlikely]]
        {
          ERROR_LOG("Failed to create {}x{} imgui texture: {}", tex->Width, tex->Height, error.GetDescription());
          continue;
        }

        gtex->MakeReadyForSampling();
        tex->SetTexID(gtex.release());
        tex->SetStatus(ImTextureStatus_OK);
      }
      break;

      case ImTextureStatus_WantUpdates:
      {
        // TODO: Do we want to just update the whole dirty area? Probably need a heuristic...
        GPUTexture* const gtex = tex->GetTexID();
        for (const ImTextureRect& rc : tex->Updates)
        {
          DEBUG_LOG("Update {}x{} @ {},{} in {}x{} ImGui texture", rc.w, rc.h, rc.x, rc.y, tex->Width, tex->Height);
          if (!gtex->Update(rc.x, rc.y, rc.w, rc.h, tex->GetPixelsAt(rc.x, rc.y), tex->GetPitch())) [[unlikely]]
          {
            ERROR_LOG("Failed to update {}x{} rect @ {},{} in imgui texture", rc.w, rc.h, rc.x, rc.y);
            continue;
          }
        }

        gtex->MakeReadyForSampling();

        // Consume the updates now rather than waiting for NewFrame, since we can upload multiple times per frame.
        tex->Updates.resize(0);
        tex->UpdateRect.x = tex->UpdateRect.y = static_cast<unsigned short>(~0);
        tex->UpdateRect.w = tex->UpdateRect.h = 0;
        tex->SetStatus(ImTextureStatus_OK);
      }
      break;

      case ImTextureStatus_WantDestroy:
      {
        std::unique_ptr<GPUTexture> gtex(tex->GetTexID());
        if (gtex)
        {
          DEV_LOG("Destroy {}x{} ImGui texture", gtex->GetWidth(), gtex->GetHeight());
          g_gpu_device->RecycleTexture(std::move(gtex));
        }

        tex->SetTexID(nullptr);
        tex->SetStatus(ImTextureStatus_Destroyed);
      }
      break;

      case ImTextureStatus_Destroyed:
      case ImTextureStatus_OK:
      default:
        continue;
    }
  }
}

void ImGuiManager::DestroyTextures(bool recycle)
{
  for (ImTextureData* tex : s_state.imgui_context->IO.Fonts->TexList)
  {
    if (tex->Status == ImTextureStatus_Destroyed)
      continue;

    std::unique_ptr<GPUTexture> gtex(std::exchange(tex->TexID, nullptr));
    if (gtex)
    {
      DEV_LOG("Destroy {}x{} ImGui texture", gtex->GetWidth(), gtex->GetHeight());
      if (recycle)
        g_gpu_device->RecycleTexture(std::move(gtex));
    }

    if (tex->Status == ImTextureStatus_WantDestroy)
      tex->SetStatus(ImTextureStatus_Destroyed);
    else
      tex->SetStatus(ImTextureStatus_WantCreate);
  }
}

void ImGuiManager::SetStyle(ImGuiStyle& style, float scale)
{
  style = ImGuiStyle();
  style.WindowMinSize = ImVec2(1.0f, 1.0f);
  style.FrameRounding = 8.0f;
  style.FramePadding = ImVec2(8.0f, 6.0f);

  ImVec4* colors = style.Colors;
  colors[ImGuiCol_Text] = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
  colors[ImGuiCol_TextDisabled] = ImVec4(0.36f, 0.42f, 0.47f, 1.00f);
  colors[ImGuiCol_WindowBg] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
  colors[ImGuiCol_ChildBg] = ImVec4(0.15f, 0.18f, 0.22f, 1.00f);
  colors[ImGuiCol_PopupBg] = ImVec4(0.08f, 0.08f, 0.08f, 0.94f);
  colors[ImGuiCol_Border] = ImVec4(0.08f, 0.10f, 0.12f, 1.00f);
  colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
  colors[ImGuiCol_FrameBg] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
  colors[ImGuiCol_FrameBgHovered] = ImVec4(0.12f, 0.20f, 0.28f, 1.00f);
  colors[ImGuiCol_FrameBgActive] = ImVec4(0.09f, 0.12f, 0.14f, 1.00f);
  colors[ImGuiCol_TitleBg] = ImVec4(0.09f, 0.12f, 0.14f, 0.65f);
  colors[ImGuiCol_TitleBgActive] = ImVec4(0.08f, 0.10f, 0.12f, 1.00f);
  colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.00f, 0.00f, 0.00f, 0.51f);
  colors[ImGuiCol_MenuBarBg] = ImVec4(0.15f, 0.18f, 0.22f, 1.00f);
  colors[ImGuiCol_ScrollbarBg] = ImVec4(0.02f, 0.02f, 0.02f, 0.39f);
  colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
  colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.18f, 0.22f, 0.25f, 1.00f);
  colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.09f, 0.21f, 0.31f, 1.00f);
  colors[ImGuiCol_CheckMark] = ImVec4(0.28f, 0.56f, 1.00f, 1.00f);
  colors[ImGuiCol_SliderGrab] = ImVec4(0.28f, 0.56f, 1.00f, 1.00f);
  colors[ImGuiCol_SliderGrabActive] = ImVec4(0.37f, 0.61f, 1.00f, 1.00f);
  colors[ImGuiCol_Button] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
  colors[ImGuiCol_ButtonHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
  colors[ImGuiCol_ButtonActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
  colors[ImGuiCol_Header] = ImVec4(0.20f, 0.25f, 0.29f, 0.55f);
  colors[ImGuiCol_HeaderHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
  colors[ImGuiCol_HeaderActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
  colors[ImGuiCol_Separator] = ImVec4(0.20f, 0.25f, 0.29f, 1.00f);
  colors[ImGuiCol_SeparatorHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
  colors[ImGuiCol_SeparatorActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
  colors[ImGuiCol_ResizeGrip] = ImVec4(0.26f, 0.59f, 0.98f, 0.25f);
  colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
  colors[ImGuiCol_ResizeGripActive] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
  colors[ImGuiCol_Tab] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
  colors[ImGuiCol_TabHovered] = ImVec4(0.33f, 0.38f, 0.46f, 1.00f);
  colors[ImGuiCol_TabSelected] = ImVec4(0.27f, 0.32f, 0.38f, 1.00f);
  colors[ImGuiCol_TabDimmed] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
  colors[ImGuiCol_TabDimmedSelected] = ImVec4(0.11f, 0.15f, 0.17f, 1.00f);
  colors[ImGuiCol_PlotLines] = ImVec4(0.61f, 0.61f, 0.61f, 1.00f);
  colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.00f, 0.43f, 0.35f, 1.00f);
  colors[ImGuiCol_PlotHistogram] = ImVec4(0.90f, 0.70f, 0.00f, 1.00f);
  colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.00f, 0.60f, 0.00f, 1.00f);
  colors[ImGuiCol_TextSelectedBg] = ImVec4(0.26f, 0.59f, 0.98f, 0.35f);
  colors[ImGuiCol_DragDropTarget] = ImVec4(1.00f, 1.00f, 0.00f, 0.90f);
  colors[ImGuiCol_NavCursor] = ImVec4(0.26f, 0.59f, 0.98f, 1.00f);
  colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.70f);
  colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.80f, 0.80f, 0.80f, 0.20f);
  colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.80f, 0.80f, 0.80f, 0.35f);

  style.ScaleAllSizes(scale);
}

bool ImGuiManager::LoadFontFile(DynamicHeapArray<u8>& font_data, const char* font_name, Error* error)
{
  // may already be loaded if the atlas was recreated
  if (!font_data.empty())
    return true;

  Timer load_timer;
  std::optional<DynamicHeapArray<u8>> file_data = FileSystem::ReadBinaryFile(
    Path::Combine(EmuFolders::Resources, TinyString::from_format("fonts/{}", font_name)).c_str(), error);
  if (!file_data.has_value())
    return false;

  font_data = std::move(file_data.value());
  DEV_LOG("Loading font {} took {} ms", font_name, load_timer.GetTimeMilliseconds());
  return true;
}

bool ImGuiManager::LoadFontData(Error* error)
{
  // other text fonts are loaded by DeferredFontDataCallback() when they're needed
  return LoadFontFile(s_state.text_fonts_data[static_cast<size_t>(LanguageFont::Default)],
                      TEXT_FONT_FILENAMES[s_state.text_font_index], error) &&
         LoadFontFile(s_state.fixed_font_data, FIXED_FONT_FILENAMES[s_state.fixed_font_index], error) &&
         LoadFontFile(s_state.icon_fa_font_data, FA_FONT_NAME, error) &&
         LoadFontFile(s_state.icon_pf_font_data, PF_FONT_NAME, error) &&
         LoadFontFile(s_state.emoji_font_data, EMOJI_FONT_NAME, error);
}

bool ImGuiManager::DeferredFontDataCallback(ImFontConfig* src)
{
  const size_t index = reinterpret_cast<size_t>(src->FontDataCallbackUserData);
  auto& font_data = s_state.text_fonts_data[index];

  Error error;
  if (!LoadFontFile(font_data, LANGUAGE_FONT_NAMES[index], &error))
  {
    ERROR_LOG("Failed to load font {}: {}", LANGUAGE_FONT_NAMES[index], error.GetDescription());
    return false;
  }

  src->FontData = font_data.data();
  src->FontDataSize = static_cast<int>(font_data.size());
  return true;
}

bool ImGuiManager::CreateFontAtlas(Error* error)
{
  Timer load_timer;

  // Free textures before clearing fonts, so the clear can remove all texture data immediately.
  DestroyTextures(true);

  ImGuiIO& io = ImGui::GetIO();
  io.Fonts->Clear();

  const float default_text_size = GetOSDFontSize();

  ImFontConfig text_cfg;
  text_cfg.FontDataOwnedByAtlas = false;

  // First text font has to be added before the icon fonts.
  // Remaining fonts are added after the icon font, otherwise the wrong glyphs will be used in the UI.
  const LanguageFont first_font = s_state.text_font_order.front();
  StringUtil::Strlcpy(text_cfg.Name, "TextFont", std::size(text_cfg.Name));
  if (std::ranges::find(s_state.text_font_order, LanguageFont::Hebrew) != s_state.text_font_order.end())
    text_cfg.Flags |= ImFontFlags_Bidi;
  auto& first_font_data = s_state.text_fonts_data[static_cast<size_t>(first_font)];
  Assert(!first_font_data.empty());
  s_state.text_font =
    ImGui::GetIO().Fonts->AddFontFromMemoryTTF(first_font_data.data(), static_cast<int>(first_font_data.size()),
                                               default_text_size, DEFAULT_TEXT_FONT_WEIGHT, &text_cfg);
  if (!s_state.text_font)
  {
    Error::SetStringFmt(error, "Failed to add primary text font {}", static_cast<u32>(s_state.text_font_order.front()));
    return false;
  }

  // Add icon fonts.
  ImFontConfig icon_cfg;
  StringUtil::Strlcpy(icon_cfg.Name, "PromptFont", std::size(icon_cfg.Name));
  icon_cfg.MergeMode = true;
  icon_cfg.FontDataOwnedByAtlas = false;
  icon_cfg.PixelSnapH = true;
  icon_cfg.GlyphMinAdvanceX = default_text_size;
  icon_cfg.GlyphMaxAdvanceX = default_text_size;

  if (!ImGui::GetIO().Fonts->AddFontFromMemoryTTF(s_state.icon_pf_font_data.data(),
                                                  static_cast<int>(s_state.icon_pf_font_data.size()),
                                                  default_text_size * 1.2f, 0.0f, &icon_cfg)) [[unlikely]]
  {
    Error::SetStringView(error, "Failed to add PF icon font");
    return false;
  }

  // Only for emoji font.
  icon_cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LoadColor | ImGuiFreeTypeLoaderFlags_Bitmap;
  StringUtil::Strlcpy(icon_cfg.Name, "EmojiFont", std::size(icon_cfg.Name));

  if (!ImGui::GetIO().Fonts->AddFontFromMemoryTTF(s_state.emoji_font_data.data(),
                                                  static_cast<int>(s_state.emoji_font_data.size()),
                                                  default_text_size * 0.9f, 0.0f, &icon_cfg)) [[unlikely]]
  {
    Error::SetStringView(error, "Failed to add emoji icon font");
    return false;
  }

  StringUtil::Strlcpy(icon_cfg.Name, "FontAwesomeFont", std::size(icon_cfg.Name));
  if (!ImGui::GetIO().Fonts->AddFontFromMemoryTTF(s_state.icon_fa_font_data.data(),
                                                  static_cast<int>(s_state.icon_fa_font_data.size()),
                                                  default_text_size * 0.75f, 0.0f, &icon_cfg)) [[unlikely]]
  {
    Error::SetStringView(error, "Failed to add FA icon font");
    return false;
  }

  // Now we can add the remaining text fonts.
  // ImGui looks for a tab glyph in every source, exclude control characters so that doesn't load the fonts.
  static constexpr ImWchar control_char_range[] = {0x01, 0x1F, 0};
  text_cfg.MergeMode = true;
  text_cfg.GlyphExcludeRanges = control_char_range;
  text_cfg.FontDataCallback = &DeferredFontDataCallback;
  text_cfg.SizePixels = default_text_size;
  text_cfg.Weight = DEFAULT_TEXT_FONT_WEIGHT;
  for (size_t i = 1; i < s_state.text_font_order.size(); i++)
  {
    const LanguageFont text_font_idx = s_state.text_font_order[i];
    if (text_font_idx == first_font)
      continue;

    text_cfg.FontDataCallbackUserData = reinterpret_cast<void*>(static_cast<size_t>(text_font_idx));
    if (!ImGui::GetIO().Fonts->AddFont(&text_cfg))
    {
      Error::SetStringFmt(error, "Failed to add text font {}", static_cast<u32>(text_font_idx));
      return false;
    }
  }

  // Add the fixed-width font separately last.
  ImFontConfig fixed_cfg;
  StringUtil::Strlcpy(fixed_cfg.Name, "FixedFont", std::size(fixed_cfg.Name));
  fixed_cfg.FontDataOwnedByAtlas = false;
  s_state.fixed_font = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(s_state.fixed_font_data.data(),
                                                                  static_cast<int>(s_state.fixed_font_data.size()),
                                                                  GetFixedFontSize(), GetFixedFontWeight(), &fixed_cfg);
  if (!s_state.fixed_font)
  {
    Error::SetStringView(error, "Failed to add fixed-width font");
    return false;
  }

  FullscreenUI::SetFont(s_state.text_font);

  DEV_LOG("Creating font atlas took {} ms", load_timer.GetTimeMilliseconds());
  return true;
}

void ImGuiManager::ReloadFontDataIfActive()
{
  if (!s_state.imgui_context)
    return;

  Error error;
  if (!LoadFontData(&error) || !CreateFontAtlas(&error)) [[unlikely]]
  {
    VideoThread::ReportFatalErrorAndShutdown(fmt::format("Failed to recreate font atlas:\n{}", error.GetDescription()));
    return;
  }
}

float ImGuiManager::GetOSDMessageDuration(OSDMessageType type)
{
  DebugAssert(type < OSDMessageType::MaxCount);
  if (type >= OSDMessageType::Persistent) [[unlikely]]
    return std::numeric_limits<float>::max();
  return g_gpu_settings.display_osd_message_duration[static_cast<size_t>(type)];
}

float ImGuiManager::GetOSDMessageEndPosition()
{
  return s_state.osd_messages_end_y;
}

OSDMessageIconType ImGuiManager::GetOSDMessageIconType(std::string_view icon)
{
  // Any filenames are going to have an extension of at least 4 bytes (e.g. ".png"), so we can use that
  // to determine if it's a texture or not.
  return (StringUtil::GetUTF8CharacterCount(icon) >= 4) ? OSDMessageIconType::Texture : OSDMessageIconType::Font;
}

void ImGuiManager::AddOSDMessage(OSDMessageType type, std::string key, OSDMessageIconType icon_type, std::string icon,
                                 std::string title, std::string message)
{
  if (!key.empty())
    INFO_LOG("OSD [{}]: {}{}{}", key, title, title.empty() ? "" : "\n", message);
  else
    INFO_LOG("OSD: {}{}{}", title, title.empty() ? "" : "\n", message);

  static constexpr const std::array<const char*, static_cast<size_t>(OSDMessageType::Persistent)> default_icons = {
    ICON_EMOJI_NO_ENTRY_SIGN, // Error
    ICON_EMOJI_WARNING,       // Warning
    ICON_EMOJI_INFORMATION,   // Info
    ICON_EMOJI_INFORMATION,   // Quick
  };
  if (icon.empty())
  {
    // default to spinner for persistent messages, since those are typically used for background tasks
    if (type == OSDMessageType::Persistent)
      icon_type = OSDMessageIconType::Spinner;
    else
      icon = default_icons[static_cast<size_t>(type)];
  }

  std::unique_lock lock(s_state.osd_messages_lock);
  s_state.osd_posted_messages.push_back(PostedOSDMessage{
    .key = std::move(key),
    .icon = std::move(icon),
    .title = std::move(title),
    .text = std::move(message),
    .type = type,
    .icon_type = icon_type,
  });

  // trigger run idle on first message
  if (s_state.osd_posted_messages.size() == 1)
    UpdateOSDMessageRunIdle(lock);
}

void ImGuiManager::UpdateOSDMessageRunIdle(const std::unique_lock<Threading::Mutex>& lock)
{
  static constexpr auto cb = []() {
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::OSDMessagesActive,
                                  (!s_state.osd_active_messages.empty() || !s_state.osd_posted_messages.empty()));
  };

  if (VideoThread::IsOnThread())
  {
    cb();
    return;
  }

  if (Host::GetCoreThreadHandle().IsCallingThread())
  {
    VideoThread::RunOnThread([]() {
      const std::unique_lock lock(s_state.osd_messages_lock);
      cb();
    });
  }
  else
  {
    Host::RunOnCoreThread([]() {
      VideoThread::RunOnThread([]() {
        const std::unique_lock lock(s_state.osd_messages_lock);
        cb();
      });
    });
  }
}

void ImGuiManager::RemoveKeyedOSDMessage(std::string key)
{
  std::unique_lock lock(s_state.osd_messages_lock);
  s_state.osd_posted_messages.push_back(PostedOSDMessage{
    .key = std::move(key),
    .icon = {},
    .title = {},
    .text = {},
    .type = OSDMessageType::MaxCount,
    .icon_type = OSDMessageIconType::Font,
  });
  if (s_state.osd_posted_messages.size() == 1)
    UpdateOSDMessageRunIdle(lock);
}

void ImGuiManager::ClearOSDMessages()
{
  {
    std::unique_lock lock(s_state.osd_messages_lock);
    s_state.osd_posted_messages.clear();
  }

  s_state.osd_active_messages.clear();
}

void ImGuiManager::AcquirePendingOSDMessages(Timer::Value current_time)
{
  while (!s_state.osd_posted_messages.empty())
  {
    PostedOSDMessage& new_msg = s_state.osd_posted_messages.front();

    // MaxCount is used to indicate removal of a message.
    const float duration = (new_msg.type < OSDMessageType::MaxCount) ? GetOSDMessageDuration(new_msg.type) : 0.0f;

    std::deque<OSDMessage>::iterator iter;
    if (!new_msg.key.empty() &&
        (iter = std::find_if(s_state.osd_active_messages.begin(), s_state.osd_active_messages.end(),
                             [&new_msg](const OSDMessage& other) { return new_msg.key == other.key; })) !=
          s_state.osd_active_messages.end())
    {
      // don't bother adding it if it's not visible
      if (duration > 0.0f)
      {
        iter->icon = std::move(new_msg.icon);
        iter->title = std::move(new_msg.title);
        iter->text = std::move(new_msg.text);
        iter->duration = duration;
        iter->type = new_msg.type;
        iter->icon_type = new_msg.icon_type;

        // Don't fade it in again
        const float time_passed = static_cast<float>(Timer::ConvertValueToSeconds(current_time - iter->start_time));
        iter->start_time = current_time - Timer::ConvertSecondsToValue(std::min(time_passed, OSD_FADE_IN_TIME));
      }
      else
      {
        // remove it
        s_state.osd_active_messages.erase(iter);
      }
    }
    else
    {
      // don't bother adding it if it's not visible
      if (duration > 0.0f)
      {
        s_state.osd_active_messages.push_back(OSDMessage{
          .key = std::move(new_msg.key),
          .icon = std::move(new_msg.icon),
          .title = std::move(new_msg.title),
          .text = std::move(new_msg.text),
          .start_time = current_time,
          .move_time = current_time,
          .duration = duration,
          .target_y = -1.0f,
          .last_y = -1.0f,
          .type = new_msg.type,
          .icon_type = new_msg.icon_type,
        });
      }
    }

    s_state.osd_posted_messages.pop_front();

    static constexpr size_t MAX_ACTIVE_OSD_MESSAGES = 512;
    if (s_state.osd_active_messages.size() > MAX_ACTIVE_OSD_MESSAGES)
      s_state.osd_active_messages.pop_front();
  }
}

void ImGuiManager::DrawOSDMessages(Timer::Value current_time)
{
  using FullscreenUI::DarkerColor;
  using FullscreenUI::DrawRoundedGradientRect;
  using FullscreenUI::ModAlpha;
  using FullscreenUI::RenderShadowedTextClipped;
  using FullscreenUI::UIStyle;

  static constexpr float MOVE_DURATION = 0.5f;

  const ImGuiIO& io = ImGui::GetIO();
  s_state.osd_messages_end_y =
    (g_gpu_settings.display_osd_message_location >= NotificationLocation::BottomLeft) ? io.DisplaySize.y : 0.0f;

  if (s_state.osd_active_messages.empty())
    return;

  ImFont* const font = s_state.text_font;
  const float font_size = GetOSDFontSize();
  const float large_icon_size = font_size * 2.0f;
  static constexpr float title_font_weight = UIStyle.BoldFontWeight;
  static constexpr float body_font_weight = UIStyle.NormalFontWeight;
  const u32 text_color = UIStyle.ToastTextColor;
  const u32 subtext_color = DarkerColor(text_color, 0.85f);
  const float scale = s_state.global_scale;
  const float spacing = std::ceil(6.0f * scale);
  const float margin = GetScreenMargin();
  const float padding = std::ceil(10.0f * scale);
  const float rounding = std::ceil(10.0f * scale);
  const float normal_icon_margin = std::ceil(4.0f * scale);
  const float large_icon_margin = std::ceil(8.0f * scale);
  const float max_width = (io.DisplaySize.x * 0.6f) - (margin + padding) * 2.0f;
  const float max_width_for_color = std::ceil(400.0f * scale);
  const float min_rounded_width = rounding * 2.0f;
  const bool show_messages = g_gpu_settings.display_show_messages;
  const bool blur_background = g_gpu_settings.display_blur_message_backgrounds && !FullscreenUI::HasActiveWindow() &&
                               FullscreenUI::CanBlurBackground();

  // right colour can be above 1.0 in light themes, so it has to be interpolated before clamping
  const ImVec4 toast_background_color = ImGui::ColorConvertU32ToFloat4(UIStyle.ToastBackgroundColor);
  const ImVec4 left_background_color = DarkerColor(toast_background_color, 1.3f);
  const ImVec4 right_background_color = DarkerColor(toast_background_color, 0.8f);

  FullscreenUI::NotificationLayout layout(g_gpu_settings.display_osd_message_location, spacing, margin);

  auto iter = s_state.osd_active_messages.begin();
  while (iter != s_state.osd_active_messages.end())
  {
    OSDMessage& msg = *iter;
    const float time_passed = static_cast<float>(Timer::ConvertValueToSeconds(current_time - msg.start_time));
    if (time_passed >= msg.duration)
    {
      iter = s_state.osd_active_messages.erase(iter);
      continue;
    }

    ++iter;

    // Use larger icon when we have multiple lines.
    const bool use_large_icon = !msg.title.empty() && !msg.text.empty();
    const float icon_font_size = use_large_icon ? large_icon_size : font_size;
    GPUTexture* icon_texture = nullptr;
    ImVec2 icon_size;
    switch (msg.icon_type)
    {
      case OSDMessageIconType::Font:
      {
        icon_size = font->CalcTextSizeA(icon_font_size, body_font_weight, FLT_MAX, 0.0f, IMSTR_START_END(msg.icon));
      }
      break;

      case OSDMessageIconType::Texture:
      {
        if ((icon_texture = FullscreenUI::GetCachedTextureAsync(msg.icon, static_cast<u32>(icon_font_size),
                                                                static_cast<u32>(icon_font_size))))
        {
          icon_size = ImVec2(icon_font_size * (static_cast<float>(icon_texture->GetWidth()) /
                                               static_cast<float>(icon_texture->GetHeight())),
                             icon_font_size);
        }
      }
      break;

      case OSDMessageIconType::Spinner:
      {
        icon_size = ImVec2(icon_font_size + spacing, icon_font_size);
      }
      break;

        DefaultCaseIsUnreachable();
    }

    const float icon_size_with_margin =
      (icon_size.x == 0.0f) ? 0.0f : (icon_size.x + (use_large_icon ? large_icon_margin : normal_icon_margin));
    const float max_text_width = max_width - icon_size_with_margin;

    // bold the message if there's no title
    const float text_font_weight = msg.title.empty() ? title_font_weight : body_font_weight;
    const ImVec2 title_size = msg.title.empty() ? ImVec2() :
                                                  font->CalcTextSizeA(font_size, title_font_weight, max_text_width,
                                                                      max_text_width, IMSTR_START_END(msg.title));
    const ImVec2 text_size = msg.text.empty() ? ImVec2() :
                                                font->CalcTextSizeA(font_size, text_font_weight, max_text_width,
                                                                    max_text_width, IMSTR_START_END(msg.text));
    const float box_width = icon_size_with_margin + std::max(text_size.x, title_size.x) + padding + padding;
    const float box_height = std::max(icon_size.y, title_size.y + text_size.y) + padding + padding;

    const auto& [layout_pos, opacity] = layout.GetNextPosition(box_width, box_height, time_passed, msg.duration,
                                                               OSD_FADE_IN_TIME, OSD_FADE_OUT_TIME, 0.2f);
    float actual_y;
    if (!layout.IsVerticalAnimation() || opacity == 1.0f)
    {
      actual_y = msg.last_y;
      if (msg.target_y != layout_pos.y)
      {
        if (msg.last_y < 0.0f)
        {
          // First showing.
          msg.last_y = layout_pos.y;
        }
        else
        {
          // We got repositioned, probably due to another message above getting removed.
          const float time_since_move = static_cast<float>(Timer::ConvertValueToSeconds(current_time - msg.move_time));
          const float frac = Easing::OutExpo(time_since_move / MOVE_DURATION);
          msg.last_y = std::floor(msg.last_y - ((msg.last_y - msg.target_y) * frac));
        }

        msg.move_time = current_time;
        msg.target_y = layout_pos.y;
        actual_y = msg.last_y;
      }
      else if (actual_y != layout_pos.y)
      {
        const float time_since_move = static_cast<float>(Timer::ConvertValueToSeconds(current_time - msg.move_time));
        if (time_since_move >= MOVE_DURATION)
        {
          msg.move_time = current_time;
          msg.last_y = msg.target_y;
          actual_y = msg.last_y;
        }
        else
        {
          const float frac = Easing::OutExpo(time_since_move / MOVE_DURATION);
          actual_y = std::floor(msg.last_y - ((msg.last_y - msg.target_y) * frac));
        }
      }
    }
    else
    {
      actual_y = layout_pos.y;
    }

    if (actual_y >= ImGui::GetIO().DisplaySize.y || (msg.type >= OSDMessageType::Info && !show_messages) ||
        opacity < (1.0f / 255.0f))
    {
      break;
    }

    const ImVec2 pos = ImVec2(layout_pos.x, actual_y);
    const ImVec2 pos_max = ImVec2(pos.x + box_width, pos.y + box_height);

    ImDrawList* const dl = GetOverlayDrawList();
    if (blur_background && FullscreenUI::BeginBlurBackground(dl, pos, pos_max))
    {
      dl->AddRectFilled(pos, pos_max, ImGui::GetColorU32(ModAlpha(left_background_color, opacity)), rounding);
      FullscreenUI::EndBlurBackground(dl);
    }
    else
    {
      const float background_opacity = opacity * 0.95f;
      DrawRoundedGradientRect(
        dl, pos, pos_max, ImGui::GetColorU32(ModAlpha(left_background_color, background_opacity)),
        ImGui::GetColorU32(
          ModAlpha(ImLerp(left_background_color, right_background_color,
                          std::min((box_width - min_rounded_width) / (max_width_for_color - min_rounded_width), 1.0f)),
                   background_opacity)),
        rounding);
    }

    const ImVec2 base_pos = ImVec2(pos.x + padding, pos.y + padding);
    const ImU32 color = ImGui::GetColorU32(ModAlpha(text_color, opacity));
    switch (msg.icon_type)
    {
      case OSDMessageIconType::Font:
      {
        const ImRect icon_rect = ImRect(base_pos, base_pos + icon_size);
        RenderShadowedTextClipped(dl, font, icon_font_size, body_font_weight, icon_rect.Min, icon_rect.Max, color,
                                  msg.icon, &icon_size, ImVec2(0.0f, 0.0f), 0.0f, &icon_rect, scale);
      }
      break;

      case OSDMessageIconType::Texture:
      {
        if (icon_texture)
        {
          dl->AddImage(icon_texture, base_pos, base_pos + icon_size, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                       ImGui::GetColorU32(ModAlpha(0xFFFFFFFFu, opacity)));
        }
      }
      break;
      case OSDMessageIconType::Spinner:
      {
        const float spinner_thickness = std::ceil((use_large_icon ? 5.0f : 3.0f) * scale);
        FullscreenUI::DrawSpinner(dl, base_pos, color, icon_font_size, spinner_thickness);
      }
      break;

        DefaultCaseIsUnreachable();
    }

    if (!msg.title.empty())
    {
      const ImVec2 title_pos = ImVec2(base_pos.x + icon_size_with_margin, base_pos.y);
      const ImRect title_rect = ImRect(title_pos, title_pos + title_size);
      RenderShadowedTextClipped(dl, font, font_size, title_font_weight, title_rect.Min, title_rect.Max, color,
                                msg.title, &title_size, ImVec2(0.0f, 0.0f), max_text_width, &title_rect, scale);
    }

    if (!msg.text.empty())
    {
      const ImVec2 text_pos = ImVec2(base_pos.x + icon_size_with_margin, base_pos.y + title_size.y);
      const ImRect text_rect = ImRect(text_pos, text_pos + text_size);
      const ImU32 actual_text_color = msg.title.empty() ? color : ImGui::GetColorU32(ModAlpha(subtext_color, opacity));
      RenderShadowedTextClipped(dl, font, font_size, text_font_weight, text_rect.Min, text_rect.Max, actual_text_color,
                                msg.text, &text_size, ImVec2(0.0f, 0.0f), max_text_width, &text_rect, scale);
    }
  }

  s_state.osd_messages_end_y = layout.GetCurrentPosition().y;
}

void ImGuiManager::RenderOSDMessages()
{
  s_state.osd_messages_lock.lock();
  if (s_state.osd_posted_messages.empty() && s_state.osd_active_messages.empty())
  {
    s_state.osd_messages_lock.unlock();
    return;
  }

  const Timer::Value current_time = Timer::GetCurrentValue();
  AcquirePendingOSDMessages(current_time);
  s_state.osd_messages_lock.unlock();

  DrawOSDMessages(current_time);

  // last one displayed?
  if (s_state.osd_active_messages.empty())
    VideoThread::SetRunIdleReason(VideoThread::RunIdleReason::OSDMessagesActive, false);
}

void Host::AddOSDMessage(OSDMessageType type, std::string message)
{
  ImGuiManager::AddOSDMessage(type, std::string(), OSDMessageIconType::Font, {}, {}, std::move(message));
}

void Host::AddKeyedOSDMessage(OSDMessageType type, std::string key, std::string message)
{
  ImGuiManager::AddOSDMessage(type, std::move(key), OSDMessageIconType::Font, {}, {}, std::move(message));
}

void Host::AddIconOSDMessage(OSDMessageType type, std::string key, const char* icon, std::string message)
{
  const std::string_view icon_sv = icon;
  const OSDMessageIconType icon_type = ImGuiManager::GetOSDMessageIconType(icon_sv);
  ImGuiManager::AddOSDMessage(type, std::move(key), icon_type, std::string(icon_sv), {}, std::move(message));
}

void Host::AddIconOSDMessage(OSDMessageType type, std::string key, const char* icon, std::string title,
                             std::string message)
{
  const std::string_view icon_sv = icon;
  const OSDMessageIconType icon_type = ImGuiManager::GetOSDMessageIconType(icon_sv);
  ImGuiManager::AddOSDMessage(type, std::move(key), icon_type, std::string(icon_sv), std::move(title),
                              std::move(message));
}

void Host::AddIconOSDMessage(OSDMessageType type, std::string key, std::string icon, std::string title,
                             std::string message)
{
  const OSDMessageIconType icon_type = ImGuiManager::GetOSDMessageIconType(icon);
  ImGuiManager::AddOSDMessage(type, std::move(key), icon_type, std::move(icon), std::move(title), std::move(message));
}

void Host::AddIconOSDMessage(OSDMessageType type, std::string key, OSDMessageIconType icon_type, std::string icon,
                             std::string title, std::string message)
{
  ImGuiManager::AddOSDMessage(type, std::move(key), icon_type, std::move(icon), std::move(title), std::move(message));
}

void Host::RemoveKeyedOSDMessage(std::string key)
{
  ImGuiManager::RemoveKeyedOSDMessage(std::move(key));
}

void Host::ClearOSDMessages()
{
  ImGuiManager::ClearOSDMessages();
}

float ImGuiManager::GetGlobalScale()
{
  return s_state.global_scale;
}

float ImGuiManager::GetScreenMargin()
{
  return std::ceil(g_gpu_settings.display_osd_margin * s_state.global_scale);
}

ImFont* ImGuiManager::GetTextFont()
{
  return s_state.text_font;
}

float ImGuiManager::GetFixedFontSize()
{
  return std::ceil(15.0f * s_state.global_scale);
}

ImFont* ImGuiManager::GetFixedFont()
{
  return s_state.fixed_font;
}

float ImGuiManager::GetDebugFontSize(float window_scale)
{
  return std::ceil(15.0f * window_scale);
}

float ImGuiManager::GetOSDFontSize()
{
  return std::ceil(17.0f * s_state.global_scale);
}

float ImGuiManager::OSDScale(float size)
{
  return std::ceil(size * s_state.global_scale);
}

bool ImGuiManager::AreGamepadFaceButtonsSwapped()
{
  return s_state.swap_gamepad_face_buttons;
}

void ImGuiManager::SetGamepadFaceButtonsSwapped(bool enabled)
{
  s_state.swap_gamepad_face_buttons = enabled;
}

bool ImGuiManager::WantsTextInput()
{
  return s_state.imgui_wants_text_input.load(std::memory_order_relaxed);
}

bool ImGuiManager::WantsMouseInput()
{
  return s_state.imgui_wants_mouse.load(std::memory_order_relaxed);
}

void ImGuiManager::AddTextInput(std::string str)
{
  if (!s_state.imgui_wants_text_input.load(std::memory_order_relaxed))
    return;

  VideoThread::RunOnThread([str = std::move(str)]() {
    if (!s_state.imgui_context)
      return;

    s_state.imgui_context->IO.AddInputCharactersUTF8(str.c_str());
  });
}

void ImGuiManager::SetCommonIOOptions(ImGuiIO& io, ImGuiPlatformIO& pio)
{
  io.KeyRepeatDelay = 0.5f;
  pio.Platform_GetClipboardTextFn = GetClipboardTextImpl;
  pio.Platform_SetClipboardTextFn = SetClipboardTextImpl;
}

bool ImGuiManager::ProcessPointerButtonEvent(InputBindingKey key, float value)
{
  if (key.data >= ImGuiMouseButton_COUNT || !s_state.imgui_has_context.load(std::memory_order_relaxed))
    return false;

  // still update state anyway
  const int button = static_cast<int>(key.data);
  const bool pressed = (value != 0.0f);
  const ImGuiMouseSource source = GetPointerMouseSource();
  VideoThread::RunOnThread([button, pressed, source]() {
    if (!s_state.imgui_context)
      return;

    // ImGui sets the source from the button event when it processes it, replacing the one from NewFrame()
    ImGuiIO& io = s_state.imgui_context->IO;
    io.AddMouseSourceEvent(source);
    io.AddMouseButtonEvent(button, pressed);
  });

  return s_state.imgui_wants_mouse.load(std::memory_order_relaxed);
}

void ImGuiManager::SetPointerIsTouchscreen(bool touchscreen)
{
  s_state.pointer_is_touchscreen.store(touchscreen, std::memory_order_relaxed);
}

ImGuiMouseSource ImGuiManager::GetPointerMouseSource()
{
  return s_state.pointer_is_touchscreen.load(std::memory_order_relaxed) ? ImGuiMouseSource_TouchScreen :
                                                                          ImGuiMouseSource_Mouse;
}

bool ImGuiManager::ProcessPointerAxisEvent(InputBindingKey key, float value)
{
  if (!s_state.imgui_has_context.load(std::memory_order_relaxed) ||
      key.data < static_cast<u32>(InputPointerAxis::WheelX))
  {
    return false;
  }

  // still update state anyway
  const bool horizontal = (key.data == static_cast<u32>(InputPointerAxis::WheelX));
  VideoThread::RunOnThread([value, horizontal]() {
    if (!s_state.imgui_context)
      return;

    s_state.imgui_context->IO.AddMouseWheelEvent(horizontal ? value : 0.0f, horizontal ? 0.0f : value);
  });

  return s_state.imgui_wants_mouse.load(std::memory_order_relaxed);
}

bool ImGuiManager::ProcessHostKeyEvent(InputBindingKey key, float value)
{
  if (!s_state.imgui_has_context.load(std::memory_order_relaxed))
    return false;

  if (const std::optional<ImGuiKey> imkey = MapHostKeyEventToImGuiKey(key.data))
  {
    VideoThread::RunOnThread([imkey = imkey.value(), pressed = (value != 0.0f)]() {
      if (!s_state.imgui_context)
        return;

      SetImKeyState(s_state.imgui_context->IO, imkey, pressed);
    });
  }

  return s_state.imgui_wants_keyboard.load(std::memory_order_relaxed);
}

void ImGuiManager::SetImKeyState(ImGuiIO& io, ImGuiKey imkey, bool pressed)
{
  io.AddKeyEvent(imkey, pressed);

  // modifier keys need to be handled separately
  if ((imkey >= ImGuiKey_LeftCtrl && imkey <= ImGuiKey_LeftSuper) ||
      (imkey >= ImGuiKey_RightCtrl && imkey <= ImGuiKey_RightSuper))
  {
    const u32 idx = imkey - ((imkey >= ImGuiKey_RightCtrl) ? ImGuiKey_RightCtrl : ImGuiKey_LeftCtrl);
    io.AddKeyEvent(static_cast<ImGuiKey>(static_cast<u32>(ImGuiMod_Ctrl) << idx), pressed);
  }
}

bool ImGuiManager::ProcessGenericInputEvent(GenericInputBinding key, float value)
{
  if (!s_state.imgui_has_context.load(std::memory_order_relaxed))
    return false;

  static constexpr std::array key_map = {
    ImGuiKey_None,               // Unknown,
    ImGuiKey_GamepadDpadUp,      // DPadUp
    ImGuiKey_GamepadDpadRight,   // DPadRight
    ImGuiKey_GamepadDpadLeft,    // DPadLeft
    ImGuiKey_GamepadDpadDown,    // DPadDown
    ImGuiKey_GamepadLStickUp,    // LeftStickUp
    ImGuiKey_GamepadLStickRight, // LeftStickRight
    ImGuiKey_GamepadLStickDown,  // LeftStickDown
    ImGuiKey_GamepadLStickLeft,  // LeftStickLeft
    ImGuiKey_GamepadL3,          // L3
    ImGuiKey_None,               // RightStickUp
    ImGuiKey_None,               // RightStickRight
    ImGuiKey_None,               // RightStickDown
    ImGuiKey_None,               // RightStickLeft
    ImGuiKey_GamepadR3,          // R3
    ImGuiKey_GamepadFaceUp,      // Triangle
    ImGuiKey_GamepadFaceRight,   // Circle
    ImGuiKey_GamepadFaceDown,    // Cross
    ImGuiKey_GamepadFaceLeft,    // Square
    ImGuiKey_GamepadBack,        // Select
    ImGuiKey_GamepadStart,       // Start
    ImGuiKey_None,               // System
    ImGuiKey_GamepadL1,          // L1
    ImGuiKey_GamepadL2,          // L2
    ImGuiKey_GamepadR1,          // R1
    ImGuiKey_GamepadR2,          // R2
  };

  const ImGuiKey imkey = (static_cast<u32>(key) < key_map.size()) ? key_map[static_cast<u32>(key)] : ImGuiKey_None;
  if (imkey != ImGuiKey_None)
  {
    VideoThread::RunOnThread([imkey, value]() {
      if (!s_state.imgui_context)
        return;

      if (imkey >= ImGuiKey_GamepadLStickLeft && imkey <= ImGuiKey_GamepadLStickDown)
      {
        // NOTE: This assumes the source is sending a whole axis value, not half axis.
        const u32 axis = BoolToUInt32(imkey >= ImGuiKey_GamepadLStickUp);
        const s8 old_state = s_state.left_stick_axis_state[axis];
        const s8 new_state = (value <= -0.5f) ? -1 : ((value >= 0.5f) ? 1 : 0);
        if (old_state != new_state)
        {
          static constexpr auto map_to_key = [](u32 axis, s8 state) {
            // 0:-1/1 => ImGuiKey_GamepadDpadLeft/Right, 1:-1/1 => ImGuiKey_GamepadDpadUp/ImGuiKey_GamepadDpadDown
            return static_cast<ImGuiKey>(static_cast<u32>(ImGuiKey_GamepadDpadLeft) + (axis << 1) +
                                         BoolToUInt32(state > 0));
          };

          s_state.left_stick_axis_state[axis] = new_state;
          if (old_state != 0)
            s_state.imgui_context->IO.AddKeyAnalogEvent(map_to_key(axis, old_state), false, 0.0f);
          if (new_state != 0)
            s_state.imgui_context->IO.AddKeyAnalogEvent(map_to_key(axis, new_state), true, 1.0f);
        }
      }
      else
      {
        ImGuiKey mapkey = imkey;
        if (s_state.swap_gamepad_face_buttons)
        {
          mapkey = (mapkey == ImGuiKey_GamepadFaceRight) ?
                     ImGuiKey_GamepadFaceDown :
                     ((mapkey == ImGuiKey_GamepadFaceDown) ? ImGuiKey_GamepadFaceRight : mapkey);
        }

        s_state.imgui_context->IO.AddKeyAnalogEvent(mapkey, (value > 0.0f), value);
      }
    });
  }

  return s_state.imgui_wants_keyboard.load(std::memory_order_relaxed);
}

void ImGuiManager::ClearMouseButtonState()
{
  if (!s_state.imgui_has_context.load(std::memory_order_relaxed))
    return;

  VideoThread::RunOnThread([]() {
    if (!s_state.imgui_context)
      return;

    ImGuiIO& io = s_state.imgui_context->IO;
    for (int i = 0; i < ImGuiMouseButton_COUNT; i++)
    {
      bool current_state = io.MouseDown[i];
      for (int n = s_state.imgui_context->InputEventsQueue.Size - 1; n >= 0; n--)
      {
        const ImGuiInputEvent& event = s_state.imgui_context->InputEventsQueue[n];
        if (event.Type == ImGuiInputEventType_MouseButton && event.MouseButton.Button == i)
        {
          current_state = event.MouseButton.Down;
          break;
        }
      }

      // not down?
      if (!current_state)
        continue;

      // Queue a button up event.
      s_state.imgui_context->IO.AddMouseButtonEvent(i, false);
    }
  });
}

const char* ImGuiManager::GetClipboardTextImpl(ImGuiContext* ctx)
{
  const std::string text = Host::GetClipboardText();
  if (text.empty() || text.length() >= std::numeric_limits<int>::max())
    return nullptr;

  const size_t length = text.length();
  GImGui->ClipboardHandlerData.resize(static_cast<int>(length + 1));
  std::memcpy(GImGui->ClipboardHandlerData.Data, text.data(), length);
  GImGui->ClipboardHandlerData.Data[length] = 0;
  return GImGui->ClipboardHandlerData.Data;
}

void ImGuiManager::SetClipboardTextImpl(ImGuiContext* ctx, const char* text)
{
  const size_t length = std::strlen(text);
  if (length == 0)
    return;

  Host::CopyTextToClipboard(std::string_view(text, length));
}

void ImGuiManager::CreateSoftwareCursorTextures()
{
  for (SoftwareCursor& sc : s_state.software_cursors)
  {
    // This would normally be a racey read, but when we're initializing ImGuiManager, it's during a reconfigure of the
    // GPUThread. That means that the CPU thread is waiting for the reconfigure to finish.
    if (!sc.image_path.empty())
      UpdateSoftwareCursorTexture(sc, sc.image_path);
  }
}

void ImGuiManager::DestroySoftwareCursorTextures()
{
  for (SoftwareCursor& sc : s_state.software_cursors)
    sc.texture.reset();
}

void ImGuiManager::UpdateSoftwareCursorTexture(SoftwareCursor& sc, const std::string& image_path)
{
  if (image_path.empty())
  {
    sc.texture.reset();
    return;
  }

  Error error;
  Image image;
  if (!image.LoadFromFile(image_path.c_str(), &error))
  {
    ERROR_LOG("Failed to load software cursor {} image '{}': {}", std::distance(s_state.software_cursors.data(), &sc),
              image_path, error.GetDescription());
    return;
  }
  g_gpu_device->RecycleTexture(std::move(sc.texture));
  sc.texture = g_gpu_device->FetchTexture(image.GetWidth(), image.GetHeight(), 1, 1, 1, GPUTexture::Type::Texture,
                                          GPUTextureFormat::RGBA8, GPUTexture::Flags::None, image.GetPixels(),
                                          image.GetPitch(), &error);
  if (!sc.texture)
  {
    ERROR_LOG("Failed to upload {}x{} software cursor {} image '{}': {}", image.GetWidth(), image.GetHeight(),
              std::distance(s_state.software_cursors.data(), &sc), image_path, error.GetDescription());
    return;
  }

  sc.extent_x = std::ceil(static_cast<float>(image.GetWidth()) * sc.scale * s_state.global_scale) / 2.0f;
  sc.extent_y = std::ceil(static_cast<float>(image.GetHeight()) * sc.scale * s_state.global_scale) / 2.0f;
}

void ImGuiManager::DrawSoftwareCursor(const SoftwareCursor& sc, const std::pair<float, float>& pos)
{
  if (!sc.texture)
    return;

  const ImVec2 min(pos.first - sc.extent_x, pos.second - sc.extent_y);
  const ImVec2 max(pos.first + sc.extent_x, pos.second + sc.extent_y);

  ImDrawList* const dl = GetOverlayDrawList();

  dl->AddImage(reinterpret_cast<ImTextureID>(sc.texture.get()), min, max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
               sc.color);
}

void ImGuiManager::RenderSoftwareCursors()
{
  const u32 pointer_count = InputManager::GetPointerCount();
  for (u32 i = 0; i < pointer_count; i++)
    DrawSoftwareCursor(s_state.software_cursors[i], InputManager::GetPointerAbsolutePosition(i));

  for (u32 i = InputManager::MAX_POINTER_DEVICES; i < InputManager::MAX_SOFTWARE_CURSORS; i++)
    DrawSoftwareCursor(s_state.software_cursors[i], s_state.software_cursors[i].pos);
}

void ImGuiManager::SetSoftwareCursor(u32 index, std::string image_path, float image_scale, u32 multiply_color)
{
  DebugAssert(index < std::size(s_state.software_cursors));
  SoftwareCursor& sc = s_state.software_cursors[index];
  sc.color = multiply_color | 0xFF000000;
  if (sc.image_path == image_path && sc.scale == image_scale)
    return;

  const bool is_hiding_or_showing = (image_path.empty() != sc.image_path.empty());
  sc.image_path = std::move(image_path);
  sc.scale = image_scale;
  if (VideoThread::IsGPUBackendRequested())
  {
    VideoThread::RunOnThread([index, image_path = sc.image_path]() {
      if (VideoThread::HasGPUBackend())
        UpdateSoftwareCursorTexture(s_state.software_cursors[index], image_path);
    });
  }

  // Hide the system cursor when we activate a software cursor.
  if (is_hiding_or_showing && index <= InputManager::MAX_POINTER_DEVICES)
    InputManager::UpdateRelativeMouseMode();
}

bool ImGuiManager::HasSoftwareCursor(u32 index)
{
  return (index < s_state.software_cursors.size() && !s_state.software_cursors[index].image_path.empty());
}

void ImGuiManager::ClearSoftwareCursor(u32 index)
{
  SetSoftwareCursor(index, std::string(), 0.0f, 0);
}

void ImGuiManager::SetSoftwareCursorPosition(u32 index, float pos_x, float pos_y)
{
  DebugAssert(index >= InputManager::MAX_POINTER_DEVICES);
  SoftwareCursor& sc = s_state.software_cursors[index];
  sc.pos.first = pos_x;
  sc.pos.second = pos_y;
}

std::string ImGuiManager::StripIconCharacters(std::string_view str)
{
  std::string result;
  result.reserve(str.length());

  for (size_t offset = 0; offset < str.length();)
  {
    char32_t utf;
    offset += StringUtil::DecodeUTF8(str, offset, &utf);

    // icon if outside BMP/SMP/TIP, or inside private use area
    if (utf > 0x32FFF || (utf >= 0xE000 && utf <= 0xF8FF))
      continue;

    StringUtil::EncodeAndAppendUTF8(result, utf);
  }

  StringUtil::StripWhitespace(&result);

  return result;
}

std::optional<ImGuiKey> ImGuiManager::MapHostKeyEventToImGuiKey(u32 key)
{
  // mapping of host key -> imgui key
  static constexpr const std::pair<USBKeyCode, ImGuiKey> mapping[] = {
    {USBKeyCode::Super, ImGuiKey_LeftSuper},
    {USBKeyCode::A, ImGuiKey_A},
    {USBKeyCode::B, ImGuiKey_B},
    {USBKeyCode::C, ImGuiKey_C},
    {USBKeyCode::D, ImGuiKey_D},
    {USBKeyCode::E, ImGuiKey_E},
    {USBKeyCode::F, ImGuiKey_F},
    {USBKeyCode::G, ImGuiKey_G},
    {USBKeyCode::H, ImGuiKey_H},
    {USBKeyCode::I, ImGuiKey_I},
    {USBKeyCode::J, ImGuiKey_J},
    {USBKeyCode::K, ImGuiKey_K},
    {USBKeyCode::L, ImGuiKey_L},
    {USBKeyCode::M, ImGuiKey_M},
    {USBKeyCode::N, ImGuiKey_N},
    {USBKeyCode::O, ImGuiKey_O},
    {USBKeyCode::P, ImGuiKey_P},
    {USBKeyCode::Q, ImGuiKey_Q},
    {USBKeyCode::R, ImGuiKey_R},
    {USBKeyCode::S, ImGuiKey_S},
    {USBKeyCode::T, ImGuiKey_T},
    {USBKeyCode::U, ImGuiKey_U},
    {USBKeyCode::V, ImGuiKey_V},
    {USBKeyCode::W, ImGuiKey_W},
    {USBKeyCode::X, ImGuiKey_X},
    {USBKeyCode::Y, ImGuiKey_Y},
    {USBKeyCode::Z, ImGuiKey_Z},
    {USBKeyCode::Digit1, ImGuiKey_1},
    {USBKeyCode::Digit2, ImGuiKey_2},
    {USBKeyCode::Digit3, ImGuiKey_3},
    {USBKeyCode::Digit4, ImGuiKey_4},
    {USBKeyCode::Digit5, ImGuiKey_5},
    {USBKeyCode::Digit6, ImGuiKey_6},
    {USBKeyCode::Digit7, ImGuiKey_7},
    {USBKeyCode::Digit8, ImGuiKey_8},
    {USBKeyCode::Digit9, ImGuiKey_9},
    {USBKeyCode::Digit0, ImGuiKey_0},
    {USBKeyCode::Enter, ImGuiKey_Enter},
    {USBKeyCode::Escape, ImGuiKey_Escape},
    {USBKeyCode::Backspace, ImGuiKey_Backspace},
    {USBKeyCode::Tab, ImGuiKey_Tab},
    {USBKeyCode::Space, ImGuiKey_Space},
    {USBKeyCode::Minus, ImGuiKey_Minus},
    {USBKeyCode::Equal, ImGuiKey_Equal},
    {USBKeyCode::BracketLeft, ImGuiKey_LeftBracket},
    {USBKeyCode::BracketRight, ImGuiKey_RightBracket},
    {USBKeyCode::Backslash, ImGuiKey_Backslash},
    {USBKeyCode::Semicolon, ImGuiKey_Semicolon},
    {USBKeyCode::Quote, ImGuiKey_Apostrophe},
    {USBKeyCode::Backquote, ImGuiKey_GraveAccent},
    {USBKeyCode::Comma, ImGuiKey_Comma},
    {USBKeyCode::Period, ImGuiKey_Period},
    {USBKeyCode::Slash, ImGuiKey_Slash},
    {USBKeyCode::CapsLock, ImGuiKey_CapsLock},
    {USBKeyCode::F1, ImGuiKey_F1},
    {USBKeyCode::F2, ImGuiKey_F2},
    {USBKeyCode::F3, ImGuiKey_F3},
    {USBKeyCode::F4, ImGuiKey_F4},
    {USBKeyCode::F5, ImGuiKey_F5},
    {USBKeyCode::F6, ImGuiKey_F6},
    {USBKeyCode::F7, ImGuiKey_F7},
    {USBKeyCode::F8, ImGuiKey_F8},
    {USBKeyCode::F9, ImGuiKey_F9},
    {USBKeyCode::F10, ImGuiKey_F10},
    {USBKeyCode::F11, ImGuiKey_F11},
    {USBKeyCode::F12, ImGuiKey_F12},
    {USBKeyCode::PrintScreen, ImGuiKey_PrintScreen},
    {USBKeyCode::ScrollLock, ImGuiKey_ScrollLock},
    {USBKeyCode::Pause, ImGuiKey_Pause},
    {USBKeyCode::Insert, ImGuiKey_Insert},
    {USBKeyCode::Home, ImGuiKey_Home},
    {USBKeyCode::PageUp, ImGuiKey_PageUp},
    {USBKeyCode::Delete, ImGuiKey_Delete},
    {USBKeyCode::End, ImGuiKey_End},
    {USBKeyCode::PageDown, ImGuiKey_PageDown},
    {USBKeyCode::ArrowRight, ImGuiKey_RightArrow},
    {USBKeyCode::ArrowLeft, ImGuiKey_LeftArrow},
    {USBKeyCode::ArrowDown, ImGuiKey_DownArrow},
    {USBKeyCode::ArrowUp, ImGuiKey_UpArrow},
    {USBKeyCode::NumLock, ImGuiKey_NumLock},
    {USBKeyCode::NumpadDivide, ImGuiKey_KeypadDivide},
    {USBKeyCode::NumpadMultiply, ImGuiKey_KeypadMultiply},
    {USBKeyCode::NumpadSubtract, ImGuiKey_KeypadSubtract},
    {USBKeyCode::NumpadAdd, ImGuiKey_KeypadAdd},
    {USBKeyCode::NumpadEnter, ImGuiKey_KeypadEnter},
    {USBKeyCode::Numpad1, ImGuiKey_Keypad1},
    {USBKeyCode::Numpad2, ImGuiKey_Keypad2},
    {USBKeyCode::Numpad3, ImGuiKey_Keypad3},
    {USBKeyCode::Numpad4, ImGuiKey_Keypad4},
    {USBKeyCode::Numpad5, ImGuiKey_Keypad5},
    {USBKeyCode::Numpad6, ImGuiKey_Keypad6},
    {USBKeyCode::Numpad7, ImGuiKey_Keypad7},
    {USBKeyCode::Numpad8, ImGuiKey_Keypad8},
    {USBKeyCode::Numpad9, ImGuiKey_Keypad9},
    {USBKeyCode::Numpad0, ImGuiKey_Keypad0},
    {USBKeyCode::NumpadDecimal, ImGuiKey_KeypadDecimal},
    {USBKeyCode::ContextMenu, ImGuiKey_Menu},
    {USBKeyCode::NumpadEqual, ImGuiKey_KeypadEqual},
    {USBKeyCode::ControlLeft, ImGuiKey_LeftCtrl},
    {USBKeyCode::ShiftLeft, ImGuiKey_LeftShift},
    {USBKeyCode::AltLeft, ImGuiKey_LeftAlt},
    {USBKeyCode::ControlRight, ImGuiKey_RightCtrl},
    {USBKeyCode::ShiftRight, ImGuiKey_RightShift},
    {USBKeyCode::AltRight, ImGuiKey_RightAlt},
  };

  static_assert(
    []() {
      for (size_t i = 1; i < std::size(mapping); i++)
      {
        if (mapping[i].first <= mapping[i - 1].first)
          return false;
      }
      return true;
    }(),
    "Key map must be sorted by USBKeyCode");

  const auto it = std::lower_bound(std::begin(mapping), std::end(mapping), static_cast<USBKeyCode>(key),
                                   [](const std::pair<USBKeyCode, ImGuiKey>& a, USBKeyCode b) { return a.first < b; });
  return (it != std::end(mapping) && it->first == static_cast<USBKeyCode>(key)) ? std::optional<ImGuiKey>{it->second} :
                                                                                  std::nullopt;
}

bool ImGuiManager::CreateAuxiliaryRenderWindow(AuxiliaryRenderWindowState* state, std::string_view title,
                                               std::string_view icon_name, const char* config_section,
                                               const char* config_prefix, u32 default_width, u32 default_height,
                                               Error* error)
{
  constexpr s32 DEFAULT_POSITION = std::numeric_limits<s32>::min();

  // figure out where to position it
  s32 pos_x = DEFAULT_POSITION;
  s32 pos_y = DEFAULT_POSITION;
  u32 width = default_width;
  u32 height = default_height;
  if (config_prefix)
  {
    pos_x = Core::GetBaseIntSettingValue(config_section, TinyString::from_format("{}PositionX", config_prefix),
                                         DEFAULT_POSITION);
    pos_y = Core::GetBaseIntSettingValue(config_section, TinyString::from_format("{}PositionY", config_prefix),
                                         DEFAULT_POSITION);
    width =
      Core::GetBaseUIntSettingValue(config_section, TinyString::from_format("{}Width", config_prefix), default_width);
    height =
      Core::GetBaseUIntSettingValue(config_section, TinyString::from_format("{}Height", config_prefix), default_height);
  }

  WindowInfo wi;
  if (!Host::CreateAuxiliaryRenderWindow(pos_x, pos_y, width, height, title, icon_name, state, &state->window_handle,
                                         &wi, error))
  {
    return false;
  }

  state->swap_chain = g_gpu_device->CreateSwapChain(wi, GPUVSyncMode::Disabled, nullptr, std::nullopt, error);
  if (!state->swap_chain)
  {
    Host::DestroyAuxiliaryRenderWindow(state->window_handle);
    state->window_handle = nullptr;
    return false;
  }

  state->imgui_context = ImGui::CreateContext(s_state.imgui_context->IO.Fonts);
  state->imgui_context->Viewports[0]->Size = state->imgui_context->IO.DisplaySize =
    ImVec2(static_cast<float>(state->swap_chain->GetWidth()), static_cast<float>(state->swap_chain->GetHeight()));
  state->imgui_context->IO.IniFilename = nullptr;
  state->imgui_context->IO.BackendFlags |=
    ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
  state->imgui_context->IO.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
  SetCommonIOOptions(state->imgui_context->IO, state->imgui_context->PlatformIO);

  SetStyle(state->imgui_context->Style, state->swap_chain->GetScale());
  state->imgui_context->Style.WindowBorderSize = 0.0f;

  state->close_request = false;
  return true;
}

void ImGuiManager::DestroyAuxiliaryRenderWindow(AuxiliaryRenderWindowState* state, const char* config_section,
                                                const char* config_prefix)
{
  constexpr s32 DEFAULT_POSITION = std::numeric_limits<s32>::min();

  if (!state->window_handle)
    return;

  s32 old_pos_x = DEFAULT_POSITION, old_pos_y = DEFAULT_POSITION;
  u32 old_width = 0, old_height = 0;
  if (config_section)
  {
    old_pos_x = Core::GetBaseIntSettingValue(config_section, TinyString::from_format("{}PositionX", config_prefix),
                                             DEFAULT_POSITION);
    old_pos_y = Core::GetBaseIntSettingValue(config_section, TinyString::from_format("{}PositionY", config_prefix),
                                             DEFAULT_POSITION);
    old_width = Core::GetBaseUIntSettingValue(config_section, TinyString::from_format("{}Width", config_prefix), 0);
    old_height = Core::GetBaseUIntSettingValue(config_section, TinyString::from_format("{}Height", config_prefix), 0);
  }

  ImGui::DestroyContext(state->imgui_context);
  state->imgui_context = nullptr;
  state->swap_chain.reset();
  state->close_request = false;

  // store positioning for config
  s32 new_pos_x = old_pos_x, new_pos_y = old_pos_y;
  u32 new_width = old_width, new_height = old_height;
  Host::DestroyAuxiliaryRenderWindow(std::exchange(state->window_handle, nullptr), &new_pos_x, &new_pos_y, &new_width,
                                     &new_height);

  if (config_section)
  {
    // update config if the window was moved
    if (old_pos_x != new_pos_x || old_pos_y != new_pos_y || old_width != new_width || old_height != new_height)
    {
      Core::SetBaseIntSettingValue(config_section, TinyString::from_format("{}PositionX", config_prefix), new_pos_x);
      Core::SetBaseIntSettingValue(config_section, TinyString::from_format("{}PositionY", config_prefix), new_pos_y);
      Core::SetBaseUIntSettingValue(config_section, TinyString::from_format("{}Width", config_prefix), new_width);
      Core::SetBaseUIntSettingValue(config_section, TinyString::from_format("{}Height", config_prefix), new_height);
      Host::CommitBaseSettingChanges();
    }
  }
}

bool ImGuiManager::RenderAuxiliaryRenderWindow(AuxiliaryRenderWindowState* state, void (*draw_callback)(float scale))
{
  DebugAssert(state->window_handle);
  if (state->close_request)
    return false;

  ImGui::SetCurrentContext(state->imgui_context);

  const float window_scale = state->swap_chain->GetScale();

  ImGui::NewFrame();
  ImGui::PushFont(s_state.text_font, GetDebugFontSize(window_scale), 0.0f);
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(state->imgui_context->IO.DisplaySize, ImGuiCond_Always);
  if (ImGui::Begin("AuxRenderWindowMain", nullptr,
                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse))
  {
    draw_callback(window_scale);
  }

  ImGui::End();
  ImGui::PopFont();

  CreateDrawLists();

  GPUPresentResult pres = g_gpu_device->BeginPresent(state->swap_chain.get());
  if (pres == GPUPresentResult::OK)
  {
    RenderDrawLists(ImGui::GetDrawData(), state->swap_chain->GetWidth(), state->swap_chain->GetHeight(),
                    state->swap_chain->GetPreRotation());
    pres = g_gpu_device->EndPresent(state->swap_chain.get(), false);
  }
  if (pres == GPUPresentResult::SwapChainResized)
  {
    state->imgui_context->Viewports[0]->Size = state->imgui_context->IO.DisplaySize =
      ImVec2(static_cast<float>(state->swap_chain->GetWidth()), static_cast<float>(state->swap_chain->GetHeight()));
  }

  ImGui::SetCurrentContext(s_state.imgui_context);
  return true;
}

void ImGuiManager::ProcessAuxiliaryRenderWindowInputEvent(Host::AuxiliaryRenderWindowUserData userdata,
                                                          Host::AuxiliaryRenderWindowEvent event,
                                                          Host::AuxiliaryRenderWindowEventParam param1,
                                                          Host::AuxiliaryRenderWindowEventParam param2,
                                                          Host::AuxiliaryRenderWindowEventParam param3)
{
  // we can get bogus events here after the user closes it, so check we're not being destroyed
  AuxiliaryRenderWindowState* state = static_cast<AuxiliaryRenderWindowState*>(userdata);
  if (!state->window_handle) [[unlikely]]
    return;

  ImGuiIO& io = state->imgui_context->IO;

  switch (event)
  {
    case Host::AuxiliaryRenderWindowEvent::CloseRequest:
    {
      state->close_request = true;
    }
    break;

    case Host::AuxiliaryRenderWindowEvent::Resized:
    {
      Error error;
      if (!state->swap_chain->ResizeBuffers(param1.uint_param, param2.uint_param, &error))
      {
        ERROR_LOG("Failed to resize aux window swap chain to {}x{}: {}", param1.uint_param, param2.uint_param,
                  error.GetDescription());
        return;
      }

      state->swap_chain->SetScale(param3.float_param);

      state->imgui_context->Viewports[0]->Size = state->imgui_context->IO.DisplaySize =
        ImVec2(static_cast<float>(param1.uint_param), static_cast<float>(param2.uint_param));
    }
    break;

    case Host::AuxiliaryRenderWindowEvent::KeyPressed:
    case Host::AuxiliaryRenderWindowEvent::KeyReleased:
    {
      if (const std::optional<ImGuiKey> imkey = MapHostKeyEventToImGuiKey(param1.uint_param))
        SetImKeyState(io, imkey.value(), (event == Host::AuxiliaryRenderWindowEvent::KeyPressed));
    }
    break;

    case Host::AuxiliaryRenderWindowEvent::TextEntered:
    {
      io.AddInputCharacter(param1.uint_param);
    }
    break;

    case Host::AuxiliaryRenderWindowEvent::MouseMoved:
    {
      io.MousePos.x = param1.float_param;
      io.MousePos.y = param2.float_param;
    }
    break;

    case Host::AuxiliaryRenderWindowEvent::MousePressed:
    case Host::AuxiliaryRenderWindowEvent::MouseReleased:
    {
      io.AddMouseButtonEvent(param1.uint_param, (event == Host::AuxiliaryRenderWindowEvent::MousePressed));
    }
    break;

    case Host::AuxiliaryRenderWindowEvent::MouseWheel:
    {
      io.AddMouseWheelEvent(param1.float_param, param2.float_param);
    }
    break;

    default:
      break;
  }
}
