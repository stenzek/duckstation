// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "gpu_device.h"
#include "compress_helpers.h"
#include "dyn_shaderc.h"
#include "dyn_spirv_cross.h"
#include "gpu_framebuffer_manager.h"
#include "image.h"
#include "imgui_manager.h"
#include "shadergen.h"

#include "core/settings.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/hash_combine.h"
#include "common/log.h"
#include "common/md5_digest.h"
#include "common/path.h"
#include "common/scoped_guard.h"
#include "common/sha1_digest.h"
#include "common/string_util.h"
#include "common/timer.h"

#include "fmt/format.h"
#include "xxhash.h"

#include "IconsEmoji.h"

LOG_CHANNEL(GPUDevice);

#ifdef _WIN32
#include "common/windows_headers.h"
#include "d3d11_device.h"
#include "d3d12_device.h"
#include "d3d_common.h"
#endif

#ifdef ENABLE_OPENGL
#include "opengl_context.h"
#include "opengl_device.h"
#endif

#ifdef ENABLE_VULKAN
#include "vulkan_device.h"
#include "vulkan_loader.h"
#endif

static_assert(sizeof(GPUShaderCacheKey) == 40, "Shader cache key has no padding");
static_assert(std::is_standard_layout_v<GPUShaderCacheKey> && std::is_trivially_copyable_v<GPUShaderCacheKey>);
static_assert(sizeof(GPUPipeline::GraphicsConfig::color_formats) ==
              sizeof(GPUTextureFormat) * GPUDevice::MAX_RENDER_TARGETS);

std::unique_ptr<GPUDevice> g_gpu_device;

namespace {
struct Locals
{
  std::string pipeline_cache_path;
  size_t pipeline_cache_size;
  std::array<u8, SHA1Digest::DIGEST_SIZE> pipeline_cache_hash;

  // Dynamic libraries
};
} // namespace

ALIGN_TO_CACHE_LINE static Locals s_locals;

size_t GPUDevice::s_total_vram_usage = 0;
GPUDevice::Statistics GPUDevice::s_stats = {};

GPUSampler::GPUSampler() = default;

GPUSampler::~GPUSampler() = default;

GPUSampler::Config GPUSampler::GetNearestConfig()
{
  Config config = {};
  config.address_u = GPUSampler::AddressMode::ClampToEdge;
  config.address_v = GPUSampler::AddressMode::ClampToEdge;
  config.address_w = GPUSampler::AddressMode::ClampToEdge;
  config.min_filter = GPUSampler::Filter::Nearest;
  config.mag_filter = GPUSampler::Filter::Nearest;
  return config;
}

GPUSampler::Config GPUSampler::GetLinearConfig()
{
  Config config = {};
  config.address_u = GPUSampler::AddressMode::ClampToEdge;
  config.address_v = GPUSampler::AddressMode::ClampToEdge;
  config.address_w = GPUSampler::AddressMode::ClampToEdge;
  config.min_filter = GPUSampler::Filter::Linear;
  config.mag_filter = GPUSampler::Filter::Linear;
  return config;
}

GPUShader::GPUShader(GPUShaderStage stage) : m_stage(stage)
{
}

GPUShader::~GPUShader() = default;

const char* GPUShader::GetStageName(GPUShaderStage stage)
{
  static constexpr std::array<const char*, static_cast<u32>(GPUShaderStage::MaxCount)> names = {"Vertex", "Fragment",
                                                                                                "Geometry", "Compute"};

  return names[static_cast<u32>(stage)];
}

GPUPipeline::GPUPipeline() = default;

GPUPipeline::~GPUPipeline() = default;

size_t GPUPipeline::InputLayoutHash::operator()(const InputLayout& il)
{
  std::size_t h = 0;
  hash_combine(h, il.vertex_attributes.size(), il.vertex_stride);

  for (const VertexAttribute& va : il.vertex_attributes)
    hash_combine(h, va.key);

  return h;
}

bool GPUPipeline::InputLayout::operator==(const InputLayout& rhs) const
{
  return (vertex_stride == rhs.vertex_stride && vertex_attributes.size() == rhs.vertex_attributes.size() &&
          std::memcmp(vertex_attributes.data(), rhs.vertex_attributes.data(),
                      sizeof(VertexAttribute) * rhs.vertex_attributes.size()) == 0);
}

bool GPUPipeline::InputLayout::operator!=(const InputLayout& rhs) const
{
  return (vertex_stride != rhs.vertex_stride || vertex_attributes.size() != rhs.vertex_attributes.size() ||
          std::memcmp(vertex_attributes.data(), rhs.vertex_attributes.data(),
                      sizeof(VertexAttribute) * rhs.vertex_attributes.size()) != 0);
}

GPUPipeline::RasterizationState GPUPipeline::RasterizationState::GetNoCullState(u8 multisamples /* = 1 */,
                                                                                bool per_sample_shading /* = false */)
{
  RasterizationState ret = {};
  ret.cull_mode = CullMode::None;
  ret.multisamples = multisamples;
  ret.per_sample_shading = per_sample_shading;
  return ret;
}

GPUPipeline::DepthState GPUPipeline::DepthState::GetNoTestsState()
{
  DepthState ret = {};
  ret.depth_test = DepthFunc::Always;
  return ret;
}

GPUPipeline::DepthState GPUPipeline::DepthState::GetAlwaysWriteState()
{
  DepthState ret = {};
  ret.depth_test = DepthFunc::Always;
  ret.depth_write = true;
  return ret;
}

GPUPipeline::BlendState GPUPipeline::BlendState::GetNoBlendingState()
{
  BlendState ret = {};
  ret.write_mask = 0xf;
  return ret;
}

GPUPipeline::BlendState GPUPipeline::BlendState::GetAlphaBlendingState()
{
  BlendState ret = {};
  ret.enable = true;
  ret.src_blend = BlendFunc::SrcAlpha;
  ret.dst_blend = BlendFunc::InvSrcAlpha;
  ret.blend_op = BlendOp::Add;
  ret.src_alpha_blend = BlendFunc::One;
  ret.dst_alpha_blend = BlendFunc::Zero;
  ret.alpha_blend_op = BlendOp::Add;
  ret.write_mask = 0xf;
  return ret;
}

void GPUPipeline::GraphicsConfig::SetTargetFormats(GPUTextureFormat color_format,
                                                   GPUTextureFormat depth_format_ /* = GPUTexture::Format::Unknown */)
{
  color_formats[0] = color_format;
  for (size_t i = 1; i < std::size(color_formats); i++)
    color_formats[i] = GPUTextureFormat::Unknown;
  depth_format = depth_format_;
}

u32 GPUPipeline::GraphicsConfig::GetRenderTargetCount() const
{
  u32 num_rts = 0;
  for (; num_rts < static_cast<u32>(std::size(color_formats)); num_rts++)
  {
    if (color_formats[num_rts] == GPUTextureFormat::Unknown)
      break;
  }
  return num_rts;
}

GPUTextureBuffer::GPUTextureBuffer(Format format, u32 size) : m_format(format), m_size_in_elements(size)
{
}

GPUTextureBuffer::~GPUTextureBuffer() = default;

u32 GPUTextureBuffer::GetElementSize(Format format)
{
  static constexpr std::array<u32, static_cast<u32>(Format::MaxCount)> element_size = {{
    sizeof(u16),
  }};

  return element_size[static_cast<u32>(format)];
}

bool GPUFramebufferManagerBase::Key::operator==(const Key& rhs) const
{
  return (std::memcmp(this, &rhs, sizeof(*this)) == 0);
}

bool GPUFramebufferManagerBase::Key::operator!=(const Key& rhs) const
{
  return (std::memcmp(this, &rhs, sizeof(*this)) != 0);
}

bool GPUFramebufferManagerBase::Key::ContainsRT(const GPUTexture* tex) const
{
  // num_rts is worse for predictability.
  for (u32 i = 0; i < GPUDevice::MAX_RENDER_TARGETS; i++)
  {
    if (rts[i] == tex)
      return true;
  }
  return false;
}

size_t GPUFramebufferManagerBase::KeyHash::operator()(const Key& key)
{
  if constexpr (sizeof(void*) == 8)
    return XXH3_64bits(&key, sizeof(key));
  else
    return XXH32(&key, sizeof(key), 0x1337);
}

GPUSwapChain::GPUSwapChain(const WindowInfo& wi, GPUVSyncMode vsync_mode) : m_window_info(wi), m_vsync_mode(vsync_mode)
{
  // Needed for the GetSizeVec() function to work.
  static_assert(OFFSETOF(GPUSwapChain, m_window_info.surface_height) ==
                OFFSETOF(GPUSwapChain, m_window_info.surface_width) + sizeof(u16));
}

GPUSwapChain::~GPUSwapChain() = default;

GSVector4i GPUSwapChain::PreRotateClipRect(WindowInfoPrerotation prerotation, const GSVector2i surface_size,
                                           const GSVector4i& v)
{
  // Mirrored variants are flipped horizontally first, then rotated.
  if (prerotation >= WindowInfoPrerotation::HorizontalMirror)
  {
    return PreRotateClipRect(static_cast<WindowInfoPrerotation>(static_cast<u8>(prerotation) & 3u), surface_size,
                             GSVector4i(surface_size.x - v.z, v.y, surface_size.x - v.x, v.w));
  }

  GSVector4i new_clip;
  switch (prerotation)
  {
    case WindowInfoPrerotation::Identity:
      new_clip = v;
      break;

    case WindowInfoPrerotation::Rotate90Clockwise:
    {
      const s32 height = (v.w - v.y);
      const s32 y = surface_size.y - v.y - height;
      new_clip = GSVector4i(y, v.x, y + height, v.z);
    }
    break;

    case WindowInfoPrerotation::Rotate180Clockwise:
    {
      const s32 width = (v.z - v.x);
      const s32 height = (v.w - v.y);
      const s32 x = surface_size.x - v.x - width;
      const s32 y = surface_size.y - v.y - height;
      new_clip = GSVector4i(x, y, x + width, y + height);
    }
    break;

    case WindowInfoPrerotation::Rotate270Clockwise:
    {
      const s32 width = (v.z - v.x);
      const s32 x = surface_size.x - v.x - width;
      new_clip = GSVector4i(v.y, x, v.w, x + width);
    }
    break;

      DefaultCaseIsUnreachable()
  }

  return new_clip;
}

bool GPUSwapChain::IsExclusiveFullscreen() const
{
  return false;
}

GPUDevice::GPUDevice()
{
  ResetStatistics();
}

GPUDevice::~GPUDevice() = default;

RenderAPI GPUDevice::GetPreferredAPI(WindowInfoType window_type)
{
  static RenderAPI preferred_renderer = RenderAPI::None;
  if (preferred_renderer == RenderAPI::None) [[unlikely]]
  {
#if defined(_WIN32) && !defined(_M_ARM64)
    // Perfer DX11 on Windows, except ARM64, where QCom has slow DX11 drivers.
    preferred_renderer = RenderAPI::D3D11;
#elif defined(_WIN32) && defined(_M_ARM64)
    preferred_renderer = RenderAPI::D3D12;
#elif defined(__APPLE__)
    // Prefer Metal on MacOS.
    preferred_renderer = RenderAPI::Metal;
#elif defined(ENABLE_OPENGL) && defined(ENABLE_VULKAN)
    // On Linux, if we have both GL and Vulkan, prefer VK if the driver isn't software.
    preferred_renderer = VulkanLoader::IsSuitableDefaultRenderer(window_type) ? RenderAPI::Vulkan : RenderAPI::OpenGL;
#elif defined(ENABLE_OPENGL)
    preferred_renderer = RenderAPI::OpenGL;
#elif defined(ENABLE_VULKAN)
    preferred_renderer = RenderAPI::Vulkan;
#else
    // Uhhh, what?
    ERROR_LOG("Somehow don't have any renderers available...");
    preferred_renderer = RenderAPI::None;
#endif
  }

  return preferred_renderer;
}

const char* GPUDevice::RenderAPIToString(RenderAPI api)
{
  switch (api)
  {
    // clang-format off
#define CASE(x) case RenderAPI::x: return #x
    CASE(None);
    CASE(D3D11);
    CASE(D3D12);
    CASE(Metal);
    CASE(Vulkan);
    CASE(OpenGL);
    CASE(OpenGLES);
#undef CASE
      // clang-format on
    default:
      return "Unknown";
  }
}

const char* GPUDevice::ShaderLanguageToString(GPUShaderLanguage language)
{
  switch (language)
  {
    // clang-format off
#define CASE(x) case GPUShaderLanguage::x: return #x
    CASE(HLSL);
    CASE(GLSL);
    CASE(GLSLES);
    CASE(MSL);
    CASE(SPV);
#undef CASE
      // clang-format on
    default:
      return "Unknown";
  }
}

ALWAYS_INLINE static ObjectArchive::KeySpan GetShaderCacheKeySpan(const GPUShaderCacheKey& key)
{
  return ObjectArchive::KeySpan(reinterpret_cast<const u8*>(&key), sizeof(key));
}

GPUShaderCacheKey GPUDevice::GetShaderCacheKey(GPUShaderStage stage, GPUShaderLanguage language,
                                               std::string_view shader_code, std::string_view entry_point)
{
  union
  {
    struct
    {
      u64 hash_low;
      u64 hash_high;
    };
    u8 hash[16];
  } h;

  GPUShaderCacheKey key;
  key.stage = stage;
  key.language = language;
  key.opaque_data_type = 0xFFFFu;
  key.data_length = static_cast<u32>(shader_code.length());

  MD5Digest digest;
  digest.Update(shader_code.data(), static_cast<u32>(shader_code.length()));
  digest.Final(h.hash);
  key.source_hash_low = h.hash_low;
  key.source_hash_high = h.hash_high;

  digest.Reset();
  digest.Update(entry_point.data(), static_cast<u32>(entry_point.length()));
  digest.Final(h.hash);
  key.entry_point_low = h.hash_low;
  key.entry_point_high = h.hash_high;

  return key;
}

GPUShaderCacheKey GPUDevice::GetShaderCacheKey(GPUShaderStage stage, GPUShaderLanguage language, u16 opaque_data_type,
                                               std::span<const u8> data)
{
  DebugAssert(!data.empty() && data.size() < GPUShaderCacheKey::MAX_OPAQUE_DATA_LENGTH);

  GPUShaderCacheKey key;
  key.stage = stage;
  key.language = language;
  key.opaque_data_type = opaque_data_type;
  key.data_length = static_cast<u32>(data.size());
  std::memcpy(key.data, data.data(), data.size());
  if (data.size() < 16)
    std::memset(&key.data[data.size()], 0, GPUShaderCacheKey::MAX_OPAQUE_DATA_LENGTH - data.size());
  key.entry_point_low = 0;
  key.entry_point_high = 0;

  return key;
}

GPUShaderCacheKey GPUDevice::GetShaderCacheKey(GPUShaderStage stage, GPUShaderLanguage language, u16 opaque_data_type,
                                               const void* data, size_t data_size)
{
  return GetShaderCacheKey(stage, language, opaque_data_type,
                           std::span<const u8>(static_cast<const u8*>(data), data_size));
}

const char* GPUDevice::VSyncModeToString(GPUVSyncMode mode)
{
  static constexpr std::array<const char*, static_cast<size_t>(GPUVSyncMode::Count)> vsync_modes = {{
    "Disabled",
    "FIFO",
    "Mailbox",
  }};

  return vsync_modes[static_cast<size_t>(mode)];
}

bool GPUDevice::IsSameRenderAPI(RenderAPI lhs, RenderAPI rhs)
{
  return (lhs == rhs || ((lhs == RenderAPI::OpenGL || lhs == RenderAPI::OpenGLES) &&
                         (rhs == RenderAPI::OpenGL || rhs == RenderAPI::OpenGLES)));
}

std::optional<GPUDevice::AdapterInfoList> GPUDevice::GetAdapterListForAPI(RenderAPI api, WindowInfoType window_type,
                                                                          Error* error)
{
  std::optional<AdapterInfoList> ret;

  switch (api)
  {
#ifdef ENABLE_VULKAN
    case RenderAPI::Vulkan:
      ret = VulkanLoader::GetAdapterList(window_type, error);
      break;
#endif

#ifdef ENABLE_OPENGL
    case RenderAPI::OpenGL:
    case RenderAPI::OpenGLES:
      ret = AdapterInfoList();
      break;
#endif

#ifdef _WIN32
    case RenderAPI::D3D11:
    case RenderAPI::D3D12:
      ret = D3DCommon::GetAdapterInfoList(error);
      break;
#endif

#ifdef __APPLE__
    case RenderAPI::Metal:
      ret = WrapGetMetalAdapterList();
      break;
#endif

    default:
      break;
  }

  return ret;
}

bool GPUDevice::Create(std::string_view adapter, CreateFlags create_flags, u32 shader_cache_version,
                       const WindowInfo& wi, GPUVSyncMode vsync,
                       const ExclusiveFullscreenMode* exclusive_fullscreen_mode,
                       std::optional<bool> exclusive_fullscreen_control, Error* error)
{
  m_debug_device = HasCreateFlag(create_flags, CreateFlags::EnableDebugDevice);

  INFO_LOG("Main render window is {}x{}.", wi.surface_width, wi.surface_height);

  if (create_flags != CreateFlags::None) [[unlikely]]
  {
#define FLAG_MSG(flag, text)                                                                                           \
  if (HasCreateFlag(create_flags, flag))                                                                               \
    message += " \u2022 " text "\n";

    std::string message;
    FLAG_MSG(CreateFlags::EnableDebugDevice, "Use Debug Device");
    FLAG_MSG(CreateFlags::EnableGPUValidation, "Enable GPU Validation");
    FLAG_MSG(CreateFlags::PreferGLESContext, "Prefer OpenGL ES context");
    FLAG_MSG(CreateFlags::DisableShaderCache, "Disable Shader Cache");
    FLAG_MSG(CreateFlags::DisableDualSourceBlend, "Disable Dual Source Blend");
    FLAG_MSG(CreateFlags::DisableFeedbackLoops, "Disable Feedback Loops");
    FLAG_MSG(CreateFlags::DisableFramebufferFetch, "Disable Framebuffer Fetch");
    FLAG_MSG(CreateFlags::DisableTextureBuffers, "Disable Texture Buffers");
    FLAG_MSG(CreateFlags::DisableGeometryShaders, "Disable Geometry Shaders");
    FLAG_MSG(CreateFlags::DisableComputeShaders, "Disable Compute Shaders");
    FLAG_MSG(CreateFlags::DisableTextureCopyToSelf, "Disable Texture Copy To Self");
    FLAG_MSG(CreateFlags::DisableMemoryImport, "Disable Memory Import");
    FLAG_MSG(CreateFlags::DisableRasterOrderViews, "Disable Raster Order Views");
    FLAG_MSG(CreateFlags::DisableCompressedTextures, "Disable Compressed Textures");

    if (!message.empty())
    {
      message.pop_back(); // Remove last newline.

      Host::AddIconOSDMessage(OSDMessageType::Warning, "GPUDeviceNonStandardFlags", ICON_EMOJI_WARNING,
                              "One or more non-standard GPU device flags are enabled.", std::move(message));
    }

#undef FLAG_MSG
  }

  if (!CreateDeviceAndMainSwapChain(adapter, create_flags, wi, vsync, exclusive_fullscreen_mode,
                                    exclusive_fullscreen_control, error))
  {
    if (error && !error->IsValid())
      error->SetStringView("Failed to create device.");
    return false;
  }

  INFO_LOG("Render API: {} Version {}", RenderAPIToString(m_render_api), m_render_api_version);
  INFO_LOG("Graphics Driver Info:\n{}", GetDriverInfo());

  if (!HasCreateFlag(create_flags, CreateFlags::DisableShaderCache))
    OpenShaderCache(EmuFolders::Cache, shader_cache_version);

  if (!CreateResources(error))
  {
    Error::AddPrefix(error, "Failed to create base resources.");
    return false;
  }

  return true;
}

void GPUDevice::Destroy()
{
  PurgeTexturePool();
  DestroyResources();
  CloseShaderCache();
  DestroyDevice();
}

bool GPUDevice::SwitchToSurfacelessRendering(Error* error)
{
  // noop on everything except GL because of it's context nonsense
  return true;
}

bool GPUDevice::RecreateMainSwapChain(const WindowInfo& wi, GPUVSyncMode vsync_mode,
                                      const ExclusiveFullscreenMode* exclusive_fullscreen_mode,
                                      std::optional<bool> exclusive_fullscreen_control, Error* error)
{

  m_main_swap_chain.reset();
  m_main_swap_chain = CreateSwapChain(wi, vsync_mode, exclusive_fullscreen_mode, exclusive_fullscreen_control, error);
  return static_cast<bool>(m_main_swap_chain);
}

void GPUDevice::DestroyMainSwapChain()
{
  m_main_swap_chain.reset();
}

void GPUDevice::OpenShaderCache(std::string_view base_path, u32 version)
{
  DebugAssert(version <= std::numeric_limits<u16>::max());
  const u16 backend_version = GetShaderCacheVersion();
  const u32 archive_version = (ZeroExtend32(backend_version) << 16) | ZeroExtend32(Truncate16(version));

  if (m_features.shader_cache)
  {
    const std::string basename = GetShaderCacheBaseName("shaders");
    const std::string path = Path::Combine(base_path, basename);
    DEV_LOG("Opening shader cache from {}", path);

    Error error;
    bool was_invalidated = false;
    if (!m_shader_cache.OpenPath(path, archive_version, &error, &was_invalidated))
      WARNING_LOG("Failed to open shader cache '{}': {}", Path::GetFileName(path), error.GetDescription());

    if (was_invalidated)
    {
      // Squish the pipeline cache too, it's going to be stale.
      if (m_features.pipeline_cache)
      {
        const std::string pc_filename =
          Path::Combine(base_path, TinyString::from_format("{}.bin", GetShaderCacheBaseName("pipelines")));
        if (FileSystem::FileExists(pc_filename.c_str()))
        {
          INFO_LOG("Removing old pipeline cache '{}'", Path::GetFileName(pc_filename));
          FileSystem::DeleteFile(pc_filename.c_str());
        }
      }
    }
  }

  if (m_features.pipeline_cache)
  {
    Error error;
    s_locals.pipeline_cache_path =
      Path::Combine(base_path, TinyString::from_format("{}.bin", GetShaderCacheBaseName("pipelines")));
    if (FileSystem::FileExists(s_locals.pipeline_cache_path.c_str()))
    {
      DEV_LOG("Opening pipeline cache from {}", s_locals.pipeline_cache_path);
      if (OpenPipelineCache(s_locals.pipeline_cache_path, archive_version, &error))
        return;

      WARNING_LOG("Failed to read pipeline cache '{}': {}", Path::GetFileName(s_locals.pipeline_cache_path),
                  error.GetDescription());
    }

    DEV_COLOR_LOG(StrongOrange, "Creating pipeline cache at {}", s_locals.pipeline_cache_path);
    if (!CreatePipelineCache(s_locals.pipeline_cache_path, &error))
    {
      WARNING_LOG("Failed to create pipeline cache '{}': {}", Path::GetFileName(s_locals.pipeline_cache_path),
                  error.GetDescription());
      s_locals.pipeline_cache_path = {};
      s_locals.pipeline_cache_size = 0;
      s_locals.pipeline_cache_hash = {};
    }
  }
}

void GPUDevice::CloseShaderCache()
{
  m_shader_cache.Close();

  if (!s_locals.pipeline_cache_path.empty())
  {
    Error error;
    if (!ClosePipelineCache(s_locals.pipeline_cache_path, &error))
    {
      WARNING_LOG("Failed to close pipeline cache '{}': {}", Path::GetFileName(s_locals.pipeline_cache_path),
                  error.GetDescription());
    }

    s_locals.pipeline_cache_path = {};
    s_locals.pipeline_cache_size = 0;
    s_locals.pipeline_cache_hash = {};
  }
}

std::string GPUDevice::GetShaderCacheBaseName(std::string_view type) const
{
  const std::string_view debug_suffix = m_debug_device ? "_debug" : "";

  TinyString lower_api_name(RenderAPIToString(m_render_api));
  lower_api_name.convert_to_lower_case();

  return fmt::format("{}_{}{}", lower_api_name, type, debug_suffix);
}

bool GPUDevice::OpenPipelineCache(const std::string& path, u32 version, Error* error)
{
  CompressHelpers::OptionalByteBuffer data =
    CompressHelpers::DecompressFile(CompressHelpers::CompressType::Zstandard, path.c_str(), std::nullopt, error);
  if (!data.has_value())
    return false;

  const size_t cache_size = data->size();
  const std::array<u8, SHA1Digest::DIGEST_SIZE> cache_hash = SHA1Digest::GetDigest(data->cspan());

  INFO_LOG("Loading {} byte pipeline cache with hash {}", cache_size, SHA1Digest::DigestToString(cache_hash));
  if (!ReadPipelineCache(std::move(data.value()), error))
    return false;

  s_locals.pipeline_cache_size = cache_size;
  s_locals.pipeline_cache_hash = cache_hash;
  return true;
}

bool GPUDevice::CreatePipelineCache(const std::string& path, Error* error)
{
  return false;
}

bool GPUDevice::ClosePipelineCache(const std::string& path, Error* error)
{
  DynamicHeapArray<u8> data;
  if (!GetPipelineCacheData(&data, error))
    return false;

  // Save disk writes if it hasn't changed, think of the poor SSDs.
  if (s_locals.pipeline_cache_size == data.size() &&
      s_locals.pipeline_cache_hash == SHA1Digest::GetDigest(data.cspan()))
  {
    INFO_LOG("Skipping updating pipeline cache '{}' due to no changes.", Path::GetFileName(path));
    return true;
  }

  INFO_LOG("Compressing and writing {} bytes to '{}'", data.size(), Path::GetFileName(path));
  return CompressHelpers::CompressToFile(CompressHelpers::CompressType::Zstandard, path.c_str(), data.cspan(), -1, true,
                                         error);
}

void GPUDevice::FlushPipelineCache()
{
}

bool GPUDevice::ReadPipelineCache(DynamicHeapArray<u8> data, Error* error)
{
  return false;
}

bool GPUDevice::GetPipelineCacheData(DynamicHeapArray<u8>* data, Error* error)
{
  return false;
}

bool GPUDevice::CreateResources(Error* error)
{
  // Backend may initialize null texture itself if it needs it.
  if (const u32 empty_texture_data = 0;
      !m_empty_texture && !(m_empty_texture = CreateTexture(1, 1, 1, 1, 1, GPUTexture::Type::Texture,
                                                            GPUTextureFormat::RGBA8, GPUTexture::Flags::None,
                                                            &empty_texture_data, sizeof(empty_texture_data), error)))
  {
    Error::AddPrefix(error, "Failed to create null texture: ");
    return false;
  }
  GL_OBJECT_NAME(m_empty_texture, "Null Texture");

  if (!(m_nearest_sampler = GetSampler(GPUSampler::GetNearestConfig(), error)) ||
      !(m_linear_sampler = GetSampler(GPUSampler::GetLinearConfig(), error)))
  {
    Error::AddPrefix(error, "Failed to create samplers: ");
    return false;
  }
  GL_OBJECT_NAME(m_nearest_sampler, "Nearest Sampler");
  GL_OBJECT_NAME(m_linear_sampler, "Nearest Sampler");
  return true;
}

void GPUDevice::DestroyResources()
{
  m_empty_texture.reset();

  m_linear_sampler = nullptr;
  m_nearest_sampler = nullptr;
  m_sampler_map.clear();

  m_shader_cache.Close();
}

void GPUDevice::UploadVertexBuffer(const void* vertices, u32 vertex_size, u32 vertex_count, u32* base_vertex)
{
  void* map;
  u32 space;
  MapVertexBuffer(vertex_size, vertex_count, &map, &space, base_vertex);
  std::memcpy(map, vertices, vertex_size * vertex_count);
  UnmapVertexBuffer(vertex_size, vertex_count);
}

void GPUDevice::UploadIndexBuffer(const u16* indices, u32 index_count, u32* base_index)
{
  u16* map;
  u32 space;
  MapIndexBuffer(index_count, &map, &space, base_index);
  std::memcpy(map, indices, sizeof(u16) * index_count);
  UnmapIndexBuffer(index_count);
}

void GPUDevice::SetComputeOutputBuffer(GPUDownloadTexture* buffer)
{
  Panic("Compute buffer output is not supported by this backend.");
}

void GPUDevice::UploadUniformBuffer(const void* data, u32 data_size)
{
  void* map = MapUniformBuffer(data_size);
  std::memcpy(map, data, data_size);
  UnmapUniformBuffer(data_size);
}

void GPUDevice::SetRenderTarget(GPUTexture* rt, GPUTexture* ds, GPUPipeline::RenderPassFlag render_pass_flags)
{
  SetRenderTargets(rt ? &rt : nullptr, rt ? 1 : 0, ds, render_pass_flags);
}

void GPUDevice::SetViewport(s32 x, s32 y, s32 width, s32 height)
{
  SetViewport(GSVector4i(x, y, x + width, y + height));
}

void GPUDevice::SetScissor(s32 x, s32 y, s32 width, s32 height)
{
  SetScissor(GSVector4i(x, y, x + width, y + height));
}

void GPUDevice::SetViewportAndScissor(s32 x, s32 y, s32 width, s32 height)
{
  SetViewportAndScissor(GSVector4i(x, y, x + width, y + height));
}

void GPUDevice::SetViewportAndScissor(const GSVector4i rc)
{
  SetViewport(rc);
  SetScissor(rc);
}

void GPUDevice::DrawWithBarrier(u32 vertex_count, u32 base_vertex, DrawBarrier type)
{
  Panic("Barrier draws are not supported on this API.");
}

void GPUDevice::DrawIndexedWithBarrier(u32 index_count, u32 base_index, u32 base_vertex, DrawBarrier type)
{
  Panic("Barrier draws are not supported on this API.");
}

void GPUDevice::DrawIndexedWithBarrierWithPushConstants(u32 index_count, u32 base_index, u32 base_vertex,
                                                        const void* push_constants, u32 push_constants_size,
                                                        DrawBarrier type)
{
  Panic("Barrier draws are not supported on this API.");
}

void GPUDevice::ClearRenderTarget(GPUTexture* t, u32 c)
{
  t->SetClearColor(c);
}

void GPUDevice::ClearDepth(GPUTexture* t, float d)
{
  t->SetClearDepth(d);
}

void GPUDevice::InvalidateRenderTarget(GPUTexture* t)
{
  t->SetState(GPUTexture::State::Invalidated);
}

std::unique_ptr<GPUShader> GPUDevice::LoadShader(const GPUShaderCacheKey& key)
{
  if (!m_shader_cache.IsOpen())
    return {};

  Error error;
  std::optional<ObjectArchive::ObjectData> binary = m_shader_cache.Lookup(GetShaderCacheKeySpan(key), &error);
  if (binary.has_value())
  {
    std::unique_ptr<GPUShader> shader = CreateShaderFromBinary(key.stage, binary->cspan(), &error);
    binary.reset();
    if (shader)
      return shader;

    ERROR_LOG("Failed to create shader from binary (driver changed?). Clearing cache. Error: {}",
              error.GetDescription());

    if (!m_shader_cache.Clear(&error))
      ERROR_LOG("Failed to clear shader cache: {}", error.GetDescription());
  }
  else if (error.GetDescription() != ObjectArchive::ERROR_DESCRIPTION_DOES_NOT_EXIST) [[unlikely]]
  {
    ERROR_LOG("Failed to read cached {} shader: {}", GPUShader::GetStageName(key.stage), error.GetDescription());

    if (!m_shader_cache.Clear(&error))
      ERROR_LOG("Failed to clear shader cache: {}", error.GetDescription());
  }

  return {};
}

std::unique_ptr<GPUShader> GPUDevice::CompileShader(const GPUShaderCacheKey& key, std::string_view source,
                                                    Error* error /* = nullptr */,
                                                    const char* entry_point /* = "main" */)
{
  DynamicHeapArray<u8> new_binary;
  std::unique_ptr<GPUShader> shader = CreateShaderFromSource(key.stage, key.language, source, entry_point,
                                                             m_shader_cache.IsOpen() ? &new_binary : nullptr, error);
  if (!shader)
    return shader;

  // Don't insert empty shaders into the cache...
  if (!new_binary.empty() && m_shader_cache.IsOpen())
  {
    Error insert_error;
    if (!m_shader_cache.Insert(GetShaderCacheKeySpan(key), new_binary.cspan(), ObjectArchive::CompressType::Zstandard,
                               &insert_error))
    {
      ERROR_LOG("Failed to cache {} shader: {}", GPUShader::GetStageName(key.stage), insert_error.GetDescription());
      if (insert_error.GetDescription() != ObjectArchive::ERROR_DESCRIPTION_ALREADY_EXISTS)
        m_shader_cache.Close();
    }
  }

  return shader;
}

std::unique_ptr<GPUShader> GPUDevice::LoadOrCompileShader(const GPUShaderCacheKey& key, std::string_view source,
                                                          Error* error /* = nullptr */,
                                                          const char* entry_point /* = "main" */)
{
  if (!m_shader_cache.IsOpen())
    return CreateShaderFromSource(key.stage, key.language, source, entry_point, nullptr, error);

  std::unique_ptr<GPUShader> shader = LoadShader(key);
  if (!shader)
    shader = CompileShader(key, source, error, entry_point);

  return shader;
}

std::unique_ptr<GPUShader> GPUDevice::CreateShader(GPUShaderStage stage, GPUShaderLanguage language,
                                                   std::string_view source, Error* error /* = nullptr */,
                                                   const char* entry_point /* = "main" */)
{
  if (!m_shader_cache.IsOpen())
    return CreateShaderFromSource(stage, language, source, entry_point, nullptr, error);

  return LoadOrCompileShader(GetShaderCacheKey(stage, language, source, entry_point), source, error, entry_point);
}

std::optional<GPUDevice::ExclusiveFullscreenMode> GPUDevice::ExclusiveFullscreenMode::Parse(std::string_view str)
{
  std::optional<ExclusiveFullscreenMode> ret;
  std::string_view::size_type sep1 = str.find('x');
  if (sep1 != std::string_view::npos)
  {
    std::optional<u32> owidth = StringUtil::FromChars<u32>(str.substr(0, sep1));
    sep1++;

    while (sep1 < str.length() && StringUtil::IsWhitespace(str[sep1]))
      sep1++;

    if (owidth.has_value() && sep1 < str.length())
    {
      std::string_view::size_type sep2 = str.find('@', sep1);
      if (sep2 != std::string_view::npos)
      {
        std::optional<u32> oheight = StringUtil::FromChars<u32>(str.substr(sep1, sep2 - sep1));
        sep2++;

        while (sep2 < str.length() && StringUtil::IsWhitespace(str[sep2]))
          sep2++;

        if (oheight.has_value() && sep2 < str.length())
        {
          std::optional<float> orefresh_rate = StringUtil::FromChars<float>(str.substr(sep2));
          if (orefresh_rate.has_value())
          {
            ret = ExclusiveFullscreenMode{
              .width = owidth.value(), .height = oheight.value(), .refresh_rate = orefresh_rate.value()};
          }
        }
      }
    }
  }

  return ret;
}

TinyString GPUDevice::ExclusiveFullscreenMode::ToString() const
{
  return TinyString::from_format("{} x {} @ {} hz", width, height, refresh_rate);
}

bool GPUDevice::ExclusiveFullscreenMode::operator==(const ExclusiveFullscreenMode& rhs) const
{
  return (width == rhs.width && height == rhs.height && refresh_rate == rhs.refresh_rate);
}

bool GPUDevice::ExclusiveFullscreenMode::operator!=(const ExclusiveFullscreenMode& rhs) const
{
  return (width != rhs.width || height != rhs.height || refresh_rate != rhs.refresh_rate);
}

bool GPUDevice::ExclusiveFullscreenMode::operator<(const ExclusiveFullscreenMode& rhs) const
{
  if (width != rhs.width)
    return width < rhs.width;
  if (height != rhs.height)
    return height < rhs.height;
  return refresh_rate < rhs.refresh_rate;
}

void GPUDevice::DumpBadShader(std::string_view code, std::string_view errors)
{
  static u32 next_bad_shader_id = 0;

  const std::string filename =
    Path::Combine(EmuFolders::DataRoot, TinyString::from_format("bad_shader_{}.txt", ++next_bad_shader_id));
  auto fp = FileSystem::OpenManagedCFile(filename.c_str(), "wb");
  if (fp)
  {
    if (!code.empty())
      std::fwrite(code.data(), code.size(), 1, fp.get());
    std::fputs("\n\n**** ERRORS ****\n", fp.get());
    if (!errors.empty())
      std::fwrite(errors.data(), errors.size(), 1, fp.get());
  }
}

std::array<float, 4> GPUDevice::RGBA8ToFloat(u32 rgba)
{
  return std::array<float, 4>{static_cast<float>(rgba & UINT32_C(0xFF)) * (1.0f / 255.0f),
                              static_cast<float>((rgba >> 8) & UINT32_C(0xFF)) * (1.0f / 255.0f),
                              static_cast<float>((rgba >> 16) & UINT32_C(0xFF)) * (1.0f / 255.0f),
                              static_cast<float>(rgba >> 24) * (1.0f / 255.0f)};
}

bool GPUDevice::UsesLowerLeftOrigin() const
{
  const RenderAPI api = GetRenderAPI();
  return (api == RenderAPI::OpenGL || api == RenderAPI::OpenGLES);
}

GSVector4i GPUDevice::FlipToLowerLeft(GSVector4i rc, s32 target_height)
{
  const s32 height = rc.height();
  const s32 flipped_y = target_height - rc.top - height;
  rc.top = flipped_y;
  rc.bottom = flipped_y + height;
  return rc;
}

GPUSampler* GPUDevice::GetSampler(const GPUSampler::Config& config, Error* error /* = nullptr */)
{
  auto it = m_sampler_map.find(config.key);
  if (it != m_sampler_map.end())
  {
    if (!it->second) [[unlikely]]
      Error::SetStringView(error, "Sampler previously failed creation.");

    return it->second.get();
  }

  std::unique_ptr<GPUSampler> sampler = g_gpu_device->CreateSampler(config, error);
  if (sampler)
    GL_OBJECT_NAME_FMT(sampler, "Sampler {:016X}", config.key);

  it = m_sampler_map.emplace(config.key, std::move(sampler)).first;
  return it->second.get();
}

bool GPUDevice::IsTexturePoolType(GPUTexture::Type type)
{
  return (type == GPUTexture::Type::Texture);
}

std::unique_ptr<GPUTexture> GPUDevice::FetchTexture(u32 width, u32 height, u32 layers, u32 levels, u32 samples,
                                                    GPUTexture::Type type, GPUTextureFormat format,
                                                    GPUTexture::Flags flags, const void* data /* = nullptr */,
                                                    u32 data_stride /* = 0 */, Error* error /* = nullptr */)
{
  std::unique_ptr<GPUTexture> ret;

  const TexturePoolKey key = {static_cast<u16>(width),
                              static_cast<u16>(height),
                              static_cast<u8>(layers),
                              static_cast<u8>(levels),
                              static_cast<u8>(samples),
                              type,
                              format,
                              flags};

  const bool is_texture = IsTexturePoolType(type);
  TexturePool& pool = is_texture ? m_texture_pool : m_target_pool;
  const u32 pool_size = (is_texture ? MAX_TEXTURE_POOL_SIZE : MAX_TARGET_POOL_SIZE);

  TexturePool::iterator it;

  if (is_texture && data && m_features.prefer_unused_textures)
  {
    // Try to find a texture that wasn't used this frame first.
    for (it = m_texture_pool.begin(); it != m_texture_pool.end(); ++it)
    {
      if (it->use_counter == m_texture_pool_counter)
      {
        // We're into textures recycled this frame, not going to find anything newer.
        // But prefer reuse over creating a new texture.
        if (m_texture_pool.size() < pool_size)
        {
          it = m_texture_pool.end();
          break;
        }
      }

      if (it->key == key)
        break;
    }
  }
  else
  {
    for (it = pool.begin(); it != pool.end(); ++it)
    {
      if (it->key == key)
        break;
    }
  }

  if (it != pool.end())
  {
    if (!data || it->texture->Update(0, 0, width, height, data, data_stride, 0, 0))
    {
      ret = std::move(it->texture);
      pool.erase(it);
      return ret;
    }
    else
    {
      // This shouldn't happen...
      ERROR_LOG("Failed to upload {}x{} to pooled texture", width, height);
    }
  }

  Error create_error;
  ret = CreateTexture(width, height, layers, levels, samples, type, format, flags, data, data_stride, &create_error);
  if (!ret) [[unlikely]]
  {
    Error::SetStringFmt(
      error ? error : &create_error, "Failed to create {}x{} {} {}: {}", width, height,
      GPUTexture::GetFormatName(format),
      ((type == GPUTexture::Type::RenderTarget) ? "RT" : (type == GPUTexture::Type::DepthStencil ? "DS" : "Texture")),
      create_error.GetDescription());
    if (!error)
      ERROR_LOG(create_error.GetDescription());
  }

  return ret;
}

GPUDevice::AutoRecycleTexture
GPUDevice::FetchAutoRecycleTexture(u32 width, u32 height, u32 layers, u32 levels, u32 samples, GPUTexture::Type type,
                                   GPUTextureFormat format, GPUTexture::Flags flags, const void* data /* = nullptr */,
                                   u32 data_stride /* = 0 */, Error* error /* = nullptr */)
{
  std::unique_ptr<GPUTexture> ret =
    FetchTexture(width, height, layers, levels, samples, type, format, flags, data, data_stride, error);
  return std::unique_ptr<GPUTexture, PooledTextureDeleter>(ret.release());
}

std::unique_ptr<GPUTexture> GPUDevice::FetchAndUploadTextureImage(const Image& image,
                                                                  GPUTexture::Flags flags /*= GPUTexture::Flags::None*/,
                                                                  Error* error /*= nullptr*/)
{
  const Image* image_to_upload = &image;
  GPUTextureFormat gpu_format = GPUTexture::GetTextureFormatForImageFormat(image.GetFormat());
  bool gpu_format_supported;

  // avoid device query for compressed formats that we've already pretested
  if (gpu_format >= GPUTextureFormat::BC1 && gpu_format <= GPUTextureFormat::BC3)
    gpu_format_supported = m_features.dxt_textures;
  else if (gpu_format == GPUTextureFormat::BC7)
    gpu_format_supported = m_features.bptc_textures;
  else if (gpu_format == GPUTextureFormat::RGBA8) // always supported
    gpu_format_supported = true;
  else if (gpu_format != GPUTextureFormat::Unknown)
    gpu_format_supported = SupportsTextureFormat(gpu_format);
  else
    gpu_format_supported = false;

  std::optional<Image> converted_image;
  if (!gpu_format_supported)
  {
    converted_image = image.ConvertToRGBA8(error);
    if (!converted_image.has_value())
      return nullptr;

    image_to_upload = &converted_image.value();
    gpu_format = GPUTexture::GetTextureFormatForImageFormat(converted_image->GetFormat());
  }

  return FetchTexture(image_to_upload->GetWidth(), image_to_upload->GetHeight(), 1, 1, 1, GPUTexture::Type::Texture,
                      gpu_format, flags, image_to_upload->GetPixels(), image_to_upload->GetPitch(), error);
}

void GPUDevice::RecycleTexture(std::unique_ptr<GPUTexture> texture)
{
  if (!texture)
    return;

  const TexturePoolKey key = {static_cast<u16>(texture->GetWidth()),
                              static_cast<u16>(texture->GetHeight()),
                              static_cast<u8>(texture->GetLayers()),
                              static_cast<u8>(texture->GetLevels()),
                              static_cast<u8>(texture->GetSamples()),
                              texture->GetType(),
                              texture->GetFormat(),
                              texture->GetFlags()};

  const bool is_texture = IsTexturePoolType(texture->GetType());
  TexturePool& pool = is_texture ? m_texture_pool : m_target_pool;
  texture->SetRenderAreaHint(GSVector4i::zero());
  pool.push_back({std::move(texture), m_texture_pool_counter, key});

  const u32 max_size = is_texture ? MAX_TEXTURE_POOL_SIZE : MAX_TARGET_POOL_SIZE;
  while (pool.size() > max_size)
  {
    if (pool.front().use_counter == m_texture_pool_counter)
    {
      DEV_COLOR_LOG(StrongYellow, "Locked {} pool overflow, new size = {}", is_texture ? "texture" : "target",
                    pool.size());
      break;
    }

    DEBUG_LOG("Trim {}x{} texture from pool", pool.front().texture->GetWidth(), pool.front().texture->GetHeight());
    pool.pop_front();
  }
}

void GPUDevice::PurgeTexturePool()
{
  m_texture_pool_counter = 0;
  m_texture_pool.clear();
  m_target_pool.clear();
}

void GPUDevice::TrimTexturePool()
{
  GL_INS_FMT("Texture Pool Size: {}", m_texture_pool.size());
  GL_INS_FMT("Target Pool Size: {}", m_target_pool.size());
  GL_INS_FMT("VRAM Usage: {:.2f} MB", s_total_vram_usage / 1048576.0);

  DEBUG_LOG("Texture Pool Size: {} Target Pool Size: {} VRAM: {:.2f} MB", m_texture_pool.size(), m_target_pool.size(),
            s_total_vram_usage / 1048576.0);

  if (m_texture_pool.empty() && m_target_pool.empty())
    return;

  const u32 prev_counter = m_texture_pool_counter++;
  for (u32 pool_idx = 0; pool_idx < 2; pool_idx++)
  {
    TexturePool& pool = pool_idx ? m_target_pool : m_texture_pool;
    for (auto it = pool.begin(); it != pool.end();)
    {
      const u32 delta = (prev_counter - it->use_counter);
      if (delta < POOL_PURGE_DELAY)
        break;

      DEBUG_LOG("Trim {}x{} texture from pool", it->texture->GetWidth(), it->texture->GetHeight());
      it = pool.erase(it);
    }
  }

  if (m_texture_pool_counter < prev_counter) [[unlikely]]
  {
    // wrapped around, handle it
    if (m_texture_pool.empty() && m_target_pool.empty())
    {
      m_texture_pool_counter = 0;
    }
    else
    {
      const u32 texture_min =
        m_texture_pool.empty() ? std::numeric_limits<u32>::max() : m_texture_pool.front().use_counter;
      const u32 target_min =
        m_target_pool.empty() ? std::numeric_limits<u32>::max() : m_target_pool.front().use_counter;
      const u32 reduce = std::min(texture_min, target_min);
      m_texture_pool_counter -= reduce;
      for (u32 pool_idx = 0; pool_idx < 2; pool_idx++)
      {
        TexturePool& pool = pool_idx ? m_target_pool : m_texture_pool;
        for (TexturePoolEntry& entry : pool)
          entry.use_counter -= reduce;
      }
    }
  }
}

bool GPUDevice::ResizeTexture(std::unique_ptr<GPUTexture>* tex, u32 new_width, u32 new_height, GPUTexture::Type type,
                              GPUTextureFormat format, GPUTexture::Flags flags, bool preserve /* = true */,
                              Error* error /* = nullptr */)
{
  GPUTexture* old_tex = tex->get();
  if (old_tex && old_tex->GetWidth() == new_width && old_tex->GetHeight() == new_height && old_tex->GetType() == type &&
      old_tex->GetFormat() == format && old_tex->GetFlags() == flags)
  {
    return true;
  }

  DebugAssert(!old_tex || (old_tex->GetLayers() == 1 && old_tex->GetLevels() == 1 && old_tex->GetSamples() == 1));
  std::unique_ptr<GPUTexture> new_tex =
    FetchTexture(new_width, new_height, 1, 1, 1, type, format, flags, nullptr, 0, error);
  if (!new_tex) [[unlikely]]
    return false;

  if (preserve)
  {
    if (old_tex)
    {
      if (old_tex->GetState() == GPUTexture::State::Cleared)
      {
        if (type == GPUTexture::Type::RenderTarget)
          ClearRenderTarget(new_tex.get(), old_tex->GetClearColor());
      }
      else if (old_tex->GetState() == GPUTexture::State::Dirty)
      {
        const u32 copy_width = std::min(new_width, old_tex->GetWidth());
        const u32 copy_height = std::min(new_height, old_tex->GetHeight());
        if (type == GPUTexture::Type::RenderTarget)
          ClearRenderTarget(new_tex.get(), 0);

        if (old_tex->GetFormat() == new_tex->GetFormat())
          CopyTextureRegion(new_tex.get(), 0, 0, 0, 0, old_tex, 0, 0, 0, 0, copy_width, copy_height);
      }
    }
    else
    {
      // If we're expecting data to be there, make sure to clear it.
      if (type == GPUTexture::Type::RenderTarget)
        ClearRenderTarget(new_tex.get(), 0);
    }
  }

  RecycleTexture(std::move(*tex));
  *tex = std::move(new_tex);
  return true;
}

bool GPUDevice::ResizeTexture(std::unique_ptr<GPUTexture>* tex, u32 new_width, u32 new_height, GPUTexture::Type type,
                              GPUTextureFormat format, GPUTexture::Flags flags, const void* replace_data,
                              u32 replace_data_pitch, Error* error /* = nullptr */)
{
  GPUTexture* old_tex = tex->get();
  if (old_tex && old_tex->GetWidth() == new_width && old_tex->GetHeight() == new_height && old_tex->GetType() == type &&
      old_tex->GetFormat() == format && old_tex->GetFlags() == flags)
  {
    if (replace_data && !old_tex->Update(0, 0, new_width, new_height, replace_data, replace_data_pitch))
    {
      Error::SetStringView(error, "Texture update failed.");
      return false;
    }

    return true;
  }

  DebugAssert(!old_tex || (old_tex->GetLayers() == 1 && old_tex->GetLevels() == 1 && old_tex->GetSamples() == 1));
  std::unique_ptr<GPUTexture> new_tex =
    FetchTexture(new_width, new_height, 1, 1, 1, type, format, flags, replace_data, replace_data_pitch, error);
  if (!new_tex) [[unlikely]]
    return false;

  RecycleTexture(std::move(*tex));
  *tex = std::move(new_tex);
  return true;
}

bool GPUDevice::SetGPUTimingEnabled(bool enabled)
{
  return false;
}

float GPUDevice::GetAndResetAccumulatedGPUTime()
{
  return 0.0f;
}

void GPUDevice::UnbindFromCurrentThread()
{
}

bool GPUDevice::BindToCurrentThread(Error* error)
{
  return true;
}

void GPUDevice::ResetStatistics()
{
  s_stats = {};
}

GPUDriverType GPUDevice::GuessDriverType(u32 pci_vendor_id, std::string_view vendor_name, std::string_view adapter_name)
{
#define ACHECK(name) (adapter_name.find(name) != std::string_view::npos)
#define VCHECK(name) (vendor_name.find(name) != std::string_view::npos)
#define MESA_CHECK (ACHECK("Mesa") || VCHECK("Mesa"))

  if (pci_vendor_id == 0x1002 || pci_vendor_id == 0x1022 || VCHECK("Advanced Micro Devices") ||
      VCHECK("ATI Technologies Inc.") || VCHECK("ATI"))
  {
    INFO_LOG("AMD GPU detected.");
    return MESA_CHECK ? GPUDriverType::AMDMesa : GPUDriverType::AMDProprietary;
  }
  else if (pci_vendor_id == 0x10DE || VCHECK("NVIDIA Corporation"))
  {
    INFO_LOG("NVIDIA GPU detected.");
    return MESA_CHECK ? GPUDriverType::NVIDIAMesa : GPUDriverType::NVIDIAProprietary;
  }
  else if (pci_vendor_id == 0x8086 || VCHECK("Intel"))
  {
    INFO_LOG("Intel GPU detected.");
    return MESA_CHECK ? GPUDriverType::IntelMesa : GPUDriverType::IntelProprietary;
  }
  else if (pci_vendor_id == 0x5143 || VCHECK("Qualcomm") || ACHECK("Adreno"))
  {
    INFO_LOG("Qualcomm GPU detected.");
    return MESA_CHECK ? GPUDriverType::QualcommMesa : GPUDriverType::QualcommProprietary;
  }
  else if (pci_vendor_id == 0x13B5 || VCHECK("ARM") || ACHECK("Mali"))
  {
    INFO_LOG("ARM GPU detected.");
    return MESA_CHECK ? GPUDriverType::ARMMesa : GPUDriverType::ARMProprietary;
  }
  else if (pci_vendor_id == 0x1010 || VCHECK("Imagination Technologies") || ACHECK("PowerVR"))
  {
    INFO_LOG("Imagination GPU detected.");
    return MESA_CHECK ? GPUDriverType::ImaginationMesa : GPUDriverType::ImaginationProprietary;
  }
  else if (pci_vendor_id == 0x14E4 || VCHECK("Broadcom") || ACHECK("VideoCore"))
  {
    INFO_LOG("Broadcom GPU detected.");
    return MESA_CHECK ? GPUDriverType::BroadcomMesa : GPUDriverType::BroadcomProprietary;
  }
  else if (ACHECK("SVGA3D"))
  {
    INFO_LOG("VMware SVGA3D GPU detected.");
    return GPUDriverType::VMwareMesa;
  }
  else
  {
    WARNING_LOG("Unknown GPU vendor with PCI ID 0x{:04X}, adapter='{}', vendor='{}'", pci_vendor_id, adapter_name,
                vendor_name);
    return GPUDriverType::Unknown;
  }

#undef MESA_CHECK
#undef VCHECK
#undef ACHECK
}

void GPUDevice::SetDriverType(GPUDriverType type)
{
  m_driver_type = type;

#define NTENTRY(n)                                                                                                     \
  {                                                                                                                    \
    GPUDriverType::n, #n                                                                                               \
  }
  static constexpr const std::pair<GPUDriverType, const char*> name_table[] = {
    NTENTRY(Unknown),
    NTENTRY(AMDProprietary),
    NTENTRY(AMDMesa),
    NTENTRY(IntelProprietary),
    NTENTRY(IntelMesa),
    NTENTRY(NVIDIAProprietary),
    NTENTRY(NVIDIAMesa),
    NTENTRY(AppleProprietary),
    NTENTRY(AppleMesa),
    NTENTRY(DozenMesa),
    NTENTRY(VMwareMesa),

    NTENTRY(ImaginationProprietary),
    NTENTRY(ImaginationMesa),
    NTENTRY(ARMProprietary),
    NTENTRY(ARMMesa),
    NTENTRY(QualcommProprietary),
    NTENTRY(QualcommMesa),
    NTENTRY(BroadcomProprietary),
    NTENTRY(BroadcomMesa),

    NTENTRY(LLVMPipe),
    NTENTRY(SwiftShader),
  };
#undef NTENTRY

  const auto iter =
    std::find_if(std::begin(name_table), std::end(name_table), [&type](const auto& it) { return it.first == type; });
  INFO_LOG("Driver type set to {}.", (iter == std::end(name_table)) ? name_table[0].second : iter->second);
}

std::unique_ptr<GPUDevice> GPUDevice::CreateDeviceForAPI(RenderAPI api)
{
  switch (api)
  {
#ifdef ENABLE_VULKAN
    case RenderAPI::Vulkan:
      return std::make_unique<VulkanDevice>();
#endif

#ifdef ENABLE_OPENGL
    case RenderAPI::OpenGL:
    case RenderAPI::OpenGLES:
      return std::make_unique<OpenGLDevice>();
#endif

#ifdef _WIN32
    case RenderAPI::D3D12:
      return std::make_unique<D3D12Device>();

    case RenderAPI::D3D11:
      return std::make_unique<D3D11Device>();
#endif

#ifdef __APPLE__
    case RenderAPI::Metal:
      return WrapNewMetalDevice();
#endif

    default:
      return {};
  }
}

std::optional<DynamicHeapArray<u8>> GPUDevice::OptimizeVulkanSpv(std::span<const u8> spirv, Error* error,
                                                                  bool preserve_stage_interface)
{
  std::optional<DynamicHeapArray<u8>> ret;

  if (spirv.size() < sizeof(u32) * 2)
  {
    Error::SetStringView(error, "Invalid SPIR-V input size.");
    return ret;
  }

  // Need to set environment based on version.
  u32 magic_word, spirv_version;
  shaderc_target_env target_env = shaderc_target_env_vulkan;
  shaderc_env_version target_version = shaderc_env_version_vulkan_1_0;
  std::memcpy(&magic_word, spirv.data(), sizeof(magic_word));
  std::memcpy(&spirv_version, spirv.data() + sizeof(magic_word), sizeof(spirv_version));
  if (magic_word != 0x07230203u)
  {
    Error::SetStringView(error, "Invalid SPIR-V magic word.");
    return ret;
  }
  if (spirv_version < 0x10300)
    target_version = shaderc_env_version_vulkan_1_0;
  else
    target_version = shaderc_env_version_vulkan_1_1;

  if (!g_dyn_shaderc.Open(error))
    return ret;

  const shaderc_compile_options_t options = g_dyn_shaderc.shaderc_compile_options_initialize();
  AssertMsg(options, "shaderc_compile_options_initialize() failed");
  g_dyn_shaderc.shaderc_compile_options_set_target_env(options, target_env, target_version);
  g_dyn_shaderc.shaderc_compile_options_set_optimization_level(options, shaderc_optimization_level_performance);
  if (preserve_stage_interface)
    g_dyn_shaderc.shaderc_compile_options_set_preserve_stage_interface(options, true);

  const shaderc_compilation_result_t result =
    g_dyn_shaderc.shaderc_optimize_spv(g_dyn_shaderc.compiler, spirv.data(), spirv.size(), options);
  const shaderc_compilation_status status =
    result ? g_dyn_shaderc.shaderc_result_get_compilation_status(result) : shaderc_compilation_status_internal_error;
  if (status != shaderc_compilation_status_success)
  {
    const std::string_view errors(result ? g_dyn_shaderc.shaderc_result_get_error_message(result) :
                                           "null result object");
    Error::SetStringFmt(error, "Failed to optimize SPIR-V: {}\n{}",
                        g_dyn_shaderc.shaderc_compilation_status_to_string(status), errors);
  }
  else
  {
    const size_t spirv_size = g_dyn_shaderc.shaderc_result_get_length(result);
    DebugAssert(spirv_size > 0);
    ret = DynamicHeapArray<u8>(spirv_size);
    std::memcpy(ret->data(), g_dyn_shaderc.shaderc_result_get_bytes(result), spirv_size);
  }

  g_dyn_shaderc.shaderc_result_release(result);
  g_dyn_shaderc.shaderc_compile_options_release(options);
  return ret;
}

bool GPUDevice::CompileGLSLShaderToVulkanSpv(GPUShaderStage stage, GPUShaderLanguage source_language,
                                             std::string_view source, const char* entry_point, bool optimization,
                                             bool nonsemantic_debug_info, DynamicHeapArray<u8>* out_binary,
                                             Error* error, bool preserve_stage_interface)
{
  static constexpr const std::array<shaderc_shader_kind, static_cast<size_t>(GPUShaderStage::MaxCount)> stage_kinds = {{
    shaderc_glsl_vertex_shader,
    shaderc_glsl_fragment_shader,
    shaderc_glsl_geometry_shader,
    shaderc_glsl_compute_shader,
  }};

  if (source_language != GPUShaderLanguage::GLSLVK)
  {
    Error::SetStringFmt(error, "Unsupported source language for transpile: {}",
                        ShaderLanguageToString(source_language));
    return false;
  }

  if (!g_dyn_shaderc.Open(error))
    return false;

  const shaderc_compile_options_t options = g_dyn_shaderc.shaderc_compile_options_initialize();
  AssertMsg(options, "shaderc_compile_options_initialize() failed");

  g_dyn_shaderc.shaderc_compile_options_set_source_language(options, shaderc_source_language_glsl);
  g_dyn_shaderc.shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, 0);
  if (m_debug_device)
  {
    g_dyn_shaderc.shaderc_compile_options_set_generate_debug_info(options);
    if (nonsemantic_debug_info)
    {
      g_dyn_shaderc.shaderc_compile_options_set_generate_nonsemantic_debug_info(options);
      g_dyn_shaderc.shaderc_compile_options_set_generate_nonsemantic_debug_source(options);
    }
  }
  g_dyn_shaderc.shaderc_compile_options_set_optimization_level(
    options, optimization ? shaderc_optimization_level_performance : shaderc_optimization_level_zero);
  if (optimization && preserve_stage_interface)
    g_dyn_shaderc.shaderc_compile_options_set_preserve_stage_interface(options, true);

  const shaderc_compilation_result_t result =
    g_dyn_shaderc.shaderc_compile_into_spv(g_dyn_shaderc.compiler, source.data(), source.length(),
                                           stage_kinds[static_cast<size_t>(stage)], "source", entry_point, options);
  const shaderc_compilation_status status =
    result ? g_dyn_shaderc.shaderc_result_get_compilation_status(result) : shaderc_compilation_status_internal_error;
  if (status != shaderc_compilation_status_success)
  {
    const std::string_view errors(result ? g_dyn_shaderc.shaderc_result_get_error_message(result) :
                                           "null result object");
    Error::SetStringFmt(error, "Failed to compile shader to SPIR-V: {}\n{}",
                        g_dyn_shaderc.shaderc_compilation_status_to_string(status), errors);
    ERROR_LOG("Failed to compile shader to SPIR-V: {}\n{}", g_dyn_shaderc.shaderc_compilation_status_to_string(status),
              errors);
    DumpBadShader(source, errors);
  }
  else
  {
    const size_t num_warnings = g_dyn_shaderc.shaderc_result_get_num_warnings(result);
    if (num_warnings > 0)
      WARNING_LOG("Shader compiled with warnings:\n{}", g_dyn_shaderc.shaderc_result_get_error_message(result));

    const size_t spirv_size = g_dyn_shaderc.shaderc_result_get_length(result);
    DebugAssert(spirv_size > 0);
    out_binary->resize(spirv_size);
    std::memcpy(out_binary->data(), g_dyn_shaderc.shaderc_result_get_bytes(result), spirv_size);
  }

  g_dyn_shaderc.shaderc_result_release(result);
  g_dyn_shaderc.shaderc_compile_options_release(options);
  return (status == shaderc_compilation_status_success);
}

static void RenameGLSLVaryingMembers(spvc_compiler compiler, spvc_type_id type_id)
{
  const spvc_type type = g_dyn_spirv_cross.spvc_compiler_get_type_handle(compiler, type_id);
  const unsigned count = g_dyn_spirv_cross.spvc_type_get_num_member_types(type);
  for (unsigned i = 0; i < count; i++)
  {
    const TinyString name = TinyString::from_format("m{}", i);
    g_dyn_spirv_cross.spvc_compiler_set_member_name(compiler, type_id, i, name.c_str());
    RenameGLSLVaryingMembers(compiler, g_dyn_spirv_cross.spvc_type_get_member_type(type, i));
  }
}

static void RenameGLSLVarying(spvc_compiler compiler, const spvc_reflected_resource& varying)
{
  const bool is_block =
    g_dyn_spirv_cross.spvc_compiler_has_decoration(compiler, varying.base_type_id, SpvDecorationBlock);
  const bool has_location = g_dyn_spirv_cross.spvc_compiler_has_decoration(compiler, varying.id, SpvDecorationLocation);
  unsigned location = g_dyn_spirv_cross.spvc_compiler_get_decoration(compiler, varying.id, SpvDecorationLocation);
  unsigned component = g_dyn_spirv_cross.spvc_compiler_get_decoration(compiler, varying.id, SpvDecorationComponent);
  if (!has_location)
  {
    if (!is_block)
      return;

    // A block can declare locations on the members instead of the instance.
    const spvc_type type = g_dyn_spirv_cross.spvc_compiler_get_type_handle(compiler, varying.base_type_id);
    const unsigned count = g_dyn_spirv_cross.spvc_type_get_num_member_types(type);
    location = std::numeric_limits<unsigned>::max();
    for (unsigned i = 0; i < count; i++)
    {
      if (!g_dyn_spirv_cross.spvc_compiler_has_member_decoration(compiler, varying.base_type_id, i,
                                                                SpvDecorationLocation))
      {
        continue;
      }

      const unsigned member_location =
        g_dyn_spirv_cross.spvc_compiler_get_member_decoration(compiler, varying.base_type_id, i, SpvDecorationLocation);
      const unsigned member_component =
        g_dyn_spirv_cross.spvc_compiler_get_member_decoration(compiler, varying.base_type_id, i, SpvDecorationComponent);
      if (member_location < location || (member_location == location && member_component < component))
      {
        location = member_location;
        component = member_component;
      }
    }

    if (location == std::numeric_limits<unsigned>::max())
      return;
  }

  if (is_block)
  {
    // GLSL matches blocks by type and member names. SPIRV-Cross uses the instance name when flattening a block.
    const TinyString block_name = TinyString::from_format("VaryingBlock{}_{}", location, component);
    g_dyn_spirv_cross.spvc_compiler_set_name(compiler, varying.base_type_id, block_name.c_str());
    RenameGLSLVaryingMembers(compiler, varying.base_type_id);
  }

  const TinyString name = TinyString::from_format("v_loc{}_{}", location, component);
  g_dyn_spirv_cross.spvc_compiler_set_name(compiler, varying.id, name.c_str());
}

bool GPUDevice::TranslateVulkanSpvToLanguage(const std::span<const u8> spirv, GPUShaderStage stage,
                                             GPUShaderLanguage target_language, u32 target_version, std::string* output,
                                             Error* error, bool rename_glsl_varyings)
{
  if (!g_dyn_spirv_cross.Open(error))
    return false;

  spvc_context sctx;
  spvc_result sres;
  if ((sres = g_dyn_spirv_cross.spvc_context_create(&sctx)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_context_create() failed: {}", static_cast<int>(sres));
    return false;
  }

  const ScopedGuard sctx_guard = [&sctx]() { g_dyn_spirv_cross.spvc_context_destroy(sctx); };

  g_dyn_spirv_cross.spvc_context_set_error_callback(
    sctx,
    [](void* error, const char* errormsg) {
      ERROR_LOG("SPIRV-Cross reported an error: {}", errormsg);
      Error::SetStringView(static_cast<Error*>(error), errormsg);
    },
    error);

  spvc_parsed_ir sir;
  if ((sres = g_dyn_spirv_cross.spvc_context_parse_spirv(sctx, reinterpret_cast<const u32*>(spirv.data()),
                                                         spirv.size() / 4, &sir)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_context_parse_spirv() failed: {}", static_cast<int>(sres));
    return {};
  }

  static constexpr std::array<spvc_backend, static_cast<size_t>(GPUShaderLanguage::Count)> backends = {
    {SPVC_BACKEND_NONE, SPVC_BACKEND_HLSL, SPVC_BACKEND_GLSL, SPVC_BACKEND_GLSL, SPVC_BACKEND_GLSL, SPVC_BACKEND_MSL,
     SPVC_BACKEND_NONE}};

  spvc_compiler scompiler;
  if ((sres = g_dyn_spirv_cross.spvc_context_create_compiler(sctx, backends[static_cast<size_t>(target_language)], sir,
                                                             SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &scompiler)) !=
      SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_context_create_compiler() failed: {}", static_cast<int>(sres));
    return {};
  }

  spvc_compiler_options soptions;
  if ((sres = g_dyn_spirv_cross.spvc_compiler_create_compiler_options(scompiler, &soptions)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_compiler_create_compiler_options() failed: {}", static_cast<int>(sres));
    return {};
  }

  spvc_resources resources;
  if ((sres = g_dyn_spirv_cross.spvc_compiler_create_shader_resources(scompiler, &resources)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_compiler_create_shader_resources() failed: {}", static_cast<int>(sres));
    return {};
  }

  // Need to know if there's UBOs for mapping.
  const spvc_reflected_resource *ubos, *push_constants, *textures, *images;
  size_t ubos_count, push_constants_count, textures_count, images_count;
  if ((sres = g_dyn_spirv_cross.spvc_resources_get_resource_list_for_type(resources, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER,
                                                                          &ubos, &ubos_count)) != SPVC_SUCCESS ||
      (sres = g_dyn_spirv_cross.spvc_resources_get_resource_list_for_type(
         resources, SPVC_RESOURCE_TYPE_PUSH_CONSTANT, &push_constants, &push_constants_count)) != SPVC_SUCCESS ||
      (sres = g_dyn_spirv_cross.spvc_resources_get_resource_list_for_type(
         resources, SPVC_RESOURCE_TYPE_SAMPLED_IMAGE, &textures, &textures_count)) != SPVC_SUCCESS ||
      (sres = g_dyn_spirv_cross.spvc_resources_get_resource_list_for_type(resources, SPVC_RESOURCE_TYPE_STORAGE_IMAGE,
                                                                          &images, &images_count)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_resources_get_resource_list_for_type() failed: {}", static_cast<int>(sres));
    return {};
  }

  [[maybe_unused]] const SpvExecutionModel execmodel = g_dyn_spirv_cross.spvc_compiler_get_execution_model(scompiler);
  [[maybe_unused]] static constexpr u32 UBO_DESCRIPTOR_SET = 0;
  [[maybe_unused]] static constexpr u32 TEXTURE_DESCRIPTOR_SET = 1;
  [[maybe_unused]] static constexpr u32 IMAGE_DESCRIPTOR_SET = 2;

  switch (target_language)
  {
#ifdef _WIN32
    case GPUShaderLanguage::HLSL:
    {
      if (execmodel == SpvExecutionModelVertex)
      {
        const spvc_reflected_resource* inputs;
        size_t inputs_count;
        if ((sres = g_dyn_spirv_cross.spvc_resources_get_resource_list_for_type(
               resources, SPVC_RESOURCE_TYPE_STAGE_INPUT, &inputs, &inputs_count)) != SPVC_SUCCESS)
        {
          Error::SetStringFmt(error, "spvc_resources_get_resource_list_for_type() for vertex attributes failed: {}",
                              static_cast<int>(sres));
          return {};
        }

        for (const spvc_reflected_resource& res : std::span<const spvc_reflected_resource>(inputs, inputs_count))
        {
          const unsigned location =
            g_dyn_spirv_cross.spvc_compiler_get_decoration(scompiler, res.id, SpvDecorationLocation);
          const TinyString name = TinyString::from_format("ATTR{}", location);
          const spvc_hlsl_vertex_attribute_remap va = {.location = location, .semantic = name.c_str()};
          if ((sres = g_dyn_spirv_cross.spvc_compiler_hlsl_add_vertex_attribute_remap(scompiler, &va, 1)) !=
              SPVC_SUCCESS)
          {
            Error::SetStringFmt(error, "spvc_compiler_hlsl_add_vertex_attribute_remap() failed: {}",
                                static_cast<int>(sres));
            return {};
          }
        }
      }

      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_uint(soptions, SPVC_COMPILER_OPTION_HLSL_SHADER_MODEL,
                                                                   target_version)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(error, "spvc_compiler_options_set_uint(SPVC_COMPILER_OPTION_HLSL_SHADER_MODEL) failed: {}",
                            static_cast<int>(sres));
        return {};
      }

      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(
             soptions, SPVC_COMPILER_OPTION_HLSL_SUPPORT_NONZERO_BASE_VERTEX_BASE_INSTANCE, false)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(error,
                            "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_HLSL_SUPPORT_NONZERO_BASE_VERTEX_"
                            "BASE_INSTANCE) failed: {}",
                            static_cast<int>(sres));
        return {};
      }

      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(
             soptions, SPVC_COMPILER_OPTION_HLSL_POINT_SIZE_COMPAT, true)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(error,
                            "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_HLSL_POINT_SIZE_COMPAT) failed: {}",
                            static_cast<int>(sres));
        return {};
      }

      if (ubos_count > 0)
      {
        const spvc_hlsl_resource_binding rb = {.stage = execmodel,
                                               .desc_set = UBO_DESCRIPTOR_SET,
                                               .binding = 0,
                                               .cbv = {.register_space = 0, .register_binding = 0},
                                               .uav = {},
                                               .srv = {},
                                               .sampler = {}};
        if ((sres = g_dyn_spirv_cross.spvc_compiler_hlsl_add_resource_binding(scompiler, &rb)) != SPVC_SUCCESS)
        {
          Error::SetStringFmt(error, "spvc_compiler_hlsl_add_resource_binding() for UBO failed: {}",
                              static_cast<int>(sres));
          return {};
        }
      }

      if (push_constants_count > 0)
      {
        const spvc_hlsl_resource_binding rb = {.stage = execmodel,
                                               .desc_set = SPVC_HLSL_PUSH_CONSTANT_DESC_SET,
                                               .binding = SPVC_HLSL_PUSH_CONSTANT_BINDING,
                                               .cbv = {.register_space = 0, .register_binding = 1},
                                               .uav = {},
                                               .srv = {},
                                               .sampler = {}};
        if ((sres = g_dyn_spirv_cross.spvc_compiler_hlsl_add_resource_binding(scompiler, &rb)) != SPVC_SUCCESS)
        {
          Error::SetStringFmt(error, "spvc_compiler_hlsl_add_resource_binding() for push constant failed: {}",
                              static_cast<int>(sres));
          return {};
        }
      }

      if (textures_count > 0)
      {
        for (u32 i = 0; i < textures_count; i++)
        {
          const u32 binding =
            g_dyn_spirv_cross.spvc_compiler_get_decoration(scompiler, textures[i].id, SpvDecorationBinding);

          const spvc_hlsl_resource_binding rb = {.stage = execmodel,
                                                 .desc_set = TEXTURE_DESCRIPTOR_SET,
                                                 .binding = binding,
                                                 .cbv = {},
                                                 .uav = {},
                                                 .srv = {.register_space = 0, .register_binding = binding},
                                                 .sampler = {.register_space = 0, .register_binding = binding}};
          if ((sres = g_dyn_spirv_cross.spvc_compiler_hlsl_add_resource_binding(scompiler, &rb)) != SPVC_SUCCESS)
          {
            Error::SetStringFmt(error, "spvc_compiler_hlsl_add_resource_binding() for texture failed: {}",
                                static_cast<int>(sres));
            return {};
          }
        }
      }

      if (stage == GPUShaderStage::Compute)
      {
        for (u32 i = 0; i < images_count; i++)
        {
          const spvc_hlsl_resource_binding rb = {.stage = execmodel,
                                                 .desc_set = IMAGE_DESCRIPTOR_SET,
                                                 .binding = i,
                                                 .cbv = {},
                                                 .uav = {.register_space = 0, .register_binding = i},
                                                 .srv = {},
                                                 .sampler = {}};
          if ((sres = g_dyn_spirv_cross.spvc_compiler_hlsl_add_resource_binding(scompiler, &rb)) != SPVC_SUCCESS)
          {
            Error::SetStringFmt(error, "spvc_compiler_hlsl_add_resource_binding() for image failed: {}",
                                static_cast<int>(sres));
            return {};
          }
        }
      }
    }
    break;
#endif

#ifdef ENABLE_OPENGL
    case GPUShaderLanguage::GLSL:
    case GPUShaderLanguage::GLSLES:
    {
      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_uint(soptions, SPVC_COMPILER_OPTION_GLSL_VERSION,
                                                                   target_version)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(error, "spvc_compiler_options_set_uint(SPVC_COMPILER_OPTION_GLSL_VERSION) failed: {}",
                            static_cast<int>(sres));
        return {};
      }

      const bool is_gles = (target_language == GPUShaderLanguage::GLSLES);
      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(soptions, SPVC_COMPILER_OPTION_GLSL_ES, is_gles)) !=
          SPVC_SUCCESS)
      {
        Error::SetStringFmt(error, "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_GLSL_ES) failed: {}",
                            static_cast<int>(sres));
        return {};
      }

      const bool enable_420pack = (is_gles ? (target_version >= 310) : (target_version >= 420));
      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(
             soptions, SPVC_COMPILER_OPTION_GLSL_ENABLE_420PACK_EXTENSION, enable_420pack)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(
          error, "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_GLSL_ENABLE_420PACK_EXTENSION) failed: {}",
          static_cast<int>(sres));
        return {};
      }

      if (rename_glsl_varyings)
      {
        const spvc_resource_type resource_type =
          (stage == GPUShaderStage::Vertex) ? SPVC_RESOURCE_TYPE_STAGE_OUTPUT : SPVC_RESOURCE_TYPE_STAGE_INPUT;
        const spvc_reflected_resource* varyings;
        size_t num_varyings;
        if ((sres = g_dyn_spirv_cross.spvc_resources_get_resource_list_for_type(
               resources, resource_type, &varyings, &num_varyings)) != SPVC_SUCCESS)
        {
          Error::SetStringFmt(error, "spvc_resources_get_resource_list_for_type() for varyings failed: {}",
                              static_cast<int>(sres));
          return false;
        }

        for (const spvc_reflected_resource& varying : std::span(varyings, num_varyings))
          RenameGLSLVarying(scompiler, varying);

        // On older GLSL versions the program sets sampler units by name after linking.
        if (!enable_420pack)
        {
          for (const spvc_reflected_resource& texture : std::span(textures, textures_count))
          {
            const unsigned binding =
              g_dyn_spirv_cross.spvc_compiler_get_decoration(scompiler, texture.id, SpvDecorationBinding);
            const TinyString name = TinyString::from_format("samp{}", binding);
            g_dyn_spirv_cross.spvc_compiler_set_name(scompiler, texture.id, name.c_str());
          }
        }
      }

      if (ubos_count > 0)
      {
        // Set name of UBO block to match our shaders, so that drivers without binding info can still find it.
        g_dyn_spirv_cross.spvc_compiler_set_name(scompiler, ubos[0].id, "UBOBlock");
      }

      if (push_constants_count > 0)
      {
        // Set name of push constant block to match our shaders, so that drivers without binding info can still find it.
        g_dyn_spirv_cross.spvc_compiler_set_name(scompiler, push_constants[0].id, "PushConstants");
        g_dyn_spirv_cross.spvc_compiler_set_decoration(scompiler, push_constants[0].id, SpvDecorationBinding, 1);

        if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(
               soptions, SPVC_COMPILER_OPTION_GLSL_EMIT_PUSH_CONSTANT_AS_UNIFORM_BUFFER, SPVC_TRUE)) != SPVC_SUCCESS)
        {
          Error::SetStringFmt(
            error,
            "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_GLSL_EMIT_PUSH_CONSTANT_AS_UNIFORM_BUFFER) failed: {}",
            static_cast<int>(sres));
          return {};
        }
      }
    }
    break;
#endif

#ifdef __APPLE__
    case GPUShaderLanguage::MSL:
    {
      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(
             soptions, SPVC_COMPILER_OPTION_MSL_PAD_FRAGMENT_OUTPUT_COMPONENTS, true)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(
          error, "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_MSL_PAD_FRAGMENT_OUTPUT_COMPONENTS) failed: {}",
          static_cast<int>(sres));
        return {};
      }

      if ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_bool(soptions,
                                                                   SPVC_COMPILER_OPTION_MSL_FRAMEBUFFER_FETCH_SUBPASS,
                                                                   m_features.framebuffer_fetch)) != SPVC_SUCCESS)
      {
        Error::SetStringFmt(
          error, "spvc_compiler_options_set_bool(SPVC_COMPILER_OPTION_MSL_FRAMEBUFFER_FETCH_SUBPASS) failed: {}",
          static_cast<int>(sres));
        return {};
      }

      if (m_features.framebuffer_fetch &&
          ((sres = g_dyn_spirv_cross.spvc_compiler_options_set_uint(soptions, SPVC_COMPILER_OPTION_MSL_VERSION,
                                                                    target_version)) != SPVC_SUCCESS))
      {
        Error::SetStringFmt(error, "spvc_compiler_options_set_uint(SPVC_COMPILER_OPTION_MSL_VERSION) failed: {}",
                            static_cast<int>(sres));
        return {};
      }

      const auto add_msl_resource_binding = [&scompiler, &execmodel, &error](unsigned desc_set, unsigned binding,
                                                                             unsigned msl_buffer, unsigned msl_texture,
                                                                             unsigned msl_sampler) {
        const spvc_msl_resource_binding rb = {.stage = execmodel,
                                              .desc_set = desc_set,
                                              .binding = binding,
                                              .msl_buffer = msl_buffer,
                                              .msl_texture = msl_texture,
                                              .msl_sampler = msl_sampler};

        const spvc_result sres = g_dyn_spirv_cross.spvc_compiler_msl_add_resource_binding(scompiler, &rb);
        if (sres != SPVC_SUCCESS)
        {
          Error::SetStringFmt(error, "spvc_compiler_msl_add_resource_binding() failed: {}", static_cast<int>(sres));
          return false;
        }

        return true;
      };

      // push constant
      if (!add_msl_resource_binding(SPVC_MSL_PUSH_CONSTANT_DESC_SET, SPVC_MSL_PUSH_CONSTANT_BINDING, 2, 0, 0))
        return false;

      if (stage == GPUShaderStage::Fragment || stage == GPUShaderStage::Compute)
      {
        for (u32 i = 0; i < MAX_TEXTURE_SAMPLERS; i++)
        {
          // Add +1 for the buffer binding since we use this for texture buffers.
          if (!add_msl_resource_binding(TEXTURE_DESCRIPTOR_SET, i, i + 1, i, i))
            return false;
        }
      }

      if (stage == GPUShaderStage::Fragment && !m_features.framebuffer_fetch)
      {
        if (!add_msl_resource_binding(2, 0, 0, MAX_TEXTURE_SAMPLERS, 0))
          return false;
      }

      if (stage == GPUShaderStage::Compute)
      {
        for (u32 i = 0; i < MAX_IMAGE_RENDER_TARGETS; i++)
        {
          // Buffer index must match MetalDevice::COMPUTE_BINDING_OUTPUT_BUFFER.
          if (!add_msl_resource_binding(2, i, 3 + i, MAX_TEXTURE_SAMPLERS + i, i))
            return false;
        }
      }
    }
    break;
#endif

    default:
      Error::SetStringFmt(error, "Unsupported target language {}.", ShaderLanguageToString(target_language));
      break;
  }

  if ((sres = g_dyn_spirv_cross.spvc_compiler_install_compiler_options(scompiler, soptions)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_compiler_install_compiler_options() failed: {}", static_cast<int>(sres));
    return false;
  }

  const char* out_src;
  if ((sres = g_dyn_spirv_cross.spvc_compiler_compile(scompiler, &out_src)) != SPVC_SUCCESS)
  {
    Error::SetStringFmt(error, "spvc_compiler_compile() failed: {}", static_cast<int>(sres));
    return false;
  }

  const size_t out_src_length = out_src ? std::strlen(out_src) : 0;
  if (out_src_length == 0)
  {
    Error::SetStringView(error, "Failed to compile SPIR-V to target language.");
    return false;
  }

  output->assign(out_src, out_src_length);
  return true;
}

std::unique_ptr<GPUShader> GPUDevice::TranspileAndCreateShaderFromSource(
  GPUShaderStage stage, GPUShaderLanguage source_language, std::string_view source, const char* entry_point,
  GPUShaderLanguage target_language, u32 target_version, DynamicHeapArray<u8>* out_binary, Error* error)
{
  // Currently, entry points must be "main". TODO: rename the entry point in the SPIR-V.
  if (std::strcmp(entry_point, "main") != 0)
  {
    Error::SetStringView(error, "Entry point must be main.");
    return {};
  }

  // HLSL packs varyings into registers using the declarations of each stage.
  const bool preserve_stage_interface = (target_language == GPUShaderLanguage::HLSL);

  // Derive names on both sides of the vertex-fragment interface. Keep the existing path for
  // older desktop GLSL, where vertex attributes and fragment outputs also require name-based bindings.
  const bool glsl_target = (target_language == GPUShaderLanguage::GLSL || target_language == GPUShaderLanguage::GLSLES);
  const bool rename_glsl_varyings =
    glsl_target && (stage == GPUShaderStage::Vertex || stage == GPUShaderStage::Fragment) &&
    (target_language == GPUShaderLanguage::GLSL ? target_version >= 330 : target_version >= 300);

  const bool optimization = (!m_debug_device && (!glsl_target || rename_glsl_varyings));

  std::span<const u8> spv;
  DynamicHeapArray<u8> intermediate_spv;
  if (source_language == GPUShaderLanguage::GLSLVK)
  {
    if (!CompileGLSLShaderToVulkanSpv(stage, source_language, source, entry_point, optimization, false,
                                      &intermediate_spv, error, preserve_stage_interface))
    {
      return {};
    }

    spv = intermediate_spv.cspan();
  }
  else if (source_language == GPUShaderLanguage::SPV)
  {
    spv = std::span<const u8>(reinterpret_cast<const u8*>(source.data()), source.size());

    if (optimization)
    {
      Error optimize_error;
      std::optional<DynamicHeapArray<u8>> optimized_spv =
        OptimizeVulkanSpv(spv, &optimize_error, preserve_stage_interface);
      if (!optimized_spv.has_value())
      {
        WARNING_LOG("Failed to optimize SPIR-V: {}", optimize_error.GetDescription());
      }
      else
      {
        DEV_LOG("SPIR-V optimized from {} bytes to {} bytes", source.length(), optimized_spv->size());
        intermediate_spv = std::move(optimized_spv.value());
        spv = intermediate_spv.cspan();
      }
    }
  }
  else
  {
    Error::SetStringFmt(error, "Unsupported source language for transpile: {}",
                        ShaderLanguageToString(source_language));
    return {};
  }

  std::string dest_source;
  if (!TranslateVulkanSpvToLanguage(spv, stage, target_language, target_version, &dest_source, error,
                                    rename_glsl_varyings))
    return {};

#ifdef __APPLE__
  // MSL converter suffixes 0.
  if (target_language == GPUShaderLanguage::MSL)
  {
    return CreateShaderFromSource(stage, target_language, dest_source,
                                  TinyString::from_format("{}0", entry_point).c_str(), out_binary, error);
  }
#endif

  return CreateShaderFromSource(stage, target_language, dest_source, entry_point, out_binary, error);
}

void GPUDevice::UnloadShaderCompilers()
{
  Assert(!g_gpu_device);

  g_dyn_shaderc.Close();
  g_dyn_spirv_cross.Close();
}

void GPUDevice::UnloadDynamicLibraries()
{
  UnloadShaderCompilers();

#ifdef ENABLE_VULKAN
  VulkanLoader::DestroyVulkanInstance();
#endif
}
