// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "opengl_device.h"
#include "opengl_pipeline.h"
#include "opengl_stream_buffer.h"
#include "opengl_texture.h"
#include "shadergen.h"

#include "core/host.h"

#include "common/align.h"
#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/log.h"
#include "common/string_util.h"

#include "fmt/format.h"

#include <array>
#include <tuple>

LOG_CHANNEL(GPUDevice);

static constexpr const std::array<GLenum, GPUDevice::MAX_RENDER_TARGETS> s_draw_buffers = {
  {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3}};

OpenGLDevice::OpenGLDevice()
{
  // Could change to GLES later.
  m_render_api = RenderAPI::OpenGL;

  // Something which won't be matched..
  std::memset(&m_last_rasterization_state, 0xFF, sizeof(m_last_rasterization_state));
  std::memset(&m_last_depth_state, 0xFF, sizeof(m_last_depth_state));
  std::memset(&m_last_blend_state, 0xFF, sizeof(m_last_blend_state));
  m_last_blend_state.enable = false;
  m_last_blend_state.constant = 0;
}

OpenGLDevice::~OpenGLDevice()
{
  Assert(!m_gl_context);
  Assert(!m_pipeline_disk_cache_file);
}

void OpenGLDevice::BindUpdateTextureUnit()
{
  GetInstance().SetActiveTexture(UPDATE_TEXTURE_UNIT - GL_TEXTURE0);
}

bool OpenGLDevice::ShouldUsePBOsForDownloads()
{
  return !GetInstance().m_disable_async_download;
}

void OpenGLDevice::SetErrorObject(Error* errptr, std::string_view prefix, GLenum glerr)
{
  Error::SetStringFmt(errptr, "{}GL Error 0x{:04X}", prefix, static_cast<unsigned>(glerr));
}

std::unique_ptr<GPUTexture> OpenGLDevice::CreateTexture(u32 width, u32 height, u32 layers, u32 levels, u32 samples,
                                                        GPUTexture::Type type, GPUTextureFormat format,
                                                        GPUTexture::Flags flags, const void* data /* = nullptr */,
                                                        u32 data_stride /* = 0 */, Error* error /* = nullptr */)
{
  return OpenGLTexture::Create(width, height, layers, levels, samples, type, format, flags, data, data_stride, error);
}

bool OpenGLDevice::SupportsTextureFormat(GPUTextureFormat format) const
{
  const auto [gl_internal_format, gl_format, gl_type] =
    OpenGLTexture::GetPixelFormatMapping(format, m_gl_context->IsGLES());
  return (gl_internal_format != static_cast<GLenum>(0));
}

void OpenGLDevice::CopyTextureRegion(GPUTexture* dst, u32 dst_x, u32 dst_y, u32 dst_layer, u32 dst_level,
                                     GPUTexture* src, u32 src_x, u32 src_y, u32 src_layer, u32 src_level, u32 width,
                                     u32 height)
{
  OpenGLTexture* D = static_cast<OpenGLTexture*>(dst);
  OpenGLTexture* S = static_cast<OpenGLTexture*>(src);
  CommitClear(D);
  CommitClear(S);

  s_stats.num_copies++;

  const GLuint sid = S->GetGLId();
  const GLuint did = D->GetGLId();
  if (GLAD_GL_VERSION_4_3 || GLAD_GL_ARB_copy_image)
  {
    glCopyImageSubData(sid, S->GetGLTarget(), src_level, src_x, src_y, src_layer, did, D->GetGLTarget(), dst_level,
                       dst_x, dst_y, dst_layer, width, height, 1);
  }
  else if (GLAD_GL_EXT_copy_image)
  {
    glCopyImageSubDataEXT(sid, S->GetGLTarget(), src_level, src_x, src_y, src_layer, did, D->GetGLTarget(), dst_level,
                          dst_x, dst_y, dst_layer, width, height, 1);
  }
  else if (GLAD_GL_OES_copy_image)
  {
    glCopyImageSubDataOES(sid, S->GetGLTarget(), src_level, src_x, src_y, src_layer, did, D->GetGLTarget(), dst_level,
                          dst_x, dst_y, dst_layer, width, height, 1);
  }
  else
  {
    const bool depth = S->IsDepthStencil();
    const bool stencil = GPUTexture::IsDepthStencilFormat(S->GetFormat());
    const GLenum attachment =
      depth ? (stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT) : GL_COLOR_ATTACHMENT0;
    const GLbitfield mask = depth ? (GL_DEPTH_BUFFER_BIT | (stencil ? GL_STENCIL_BUFFER_BIT : 0)) : GL_COLOR_BUFFER_BIT;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_read_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_write_fbo);
    if (depth)
    {
      // Scratch FBOs may still have smaller colour attachments from previous transfers.
      glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
      glReadBuffer(GL_NONE);
      glDrawBuffers(1, std::array<GLenum, 1>{GL_NONE}.data());
    }
    if (D->IsTextureArray())
      glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, attachment, did, dst_level, dst_layer);
    else
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attachment, D->GetGLTarget(), did, dst_level);
    if (S->IsTextureArray())
      glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, attachment, sid, src_level, src_layer);
    else
      glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, S->GetGLTarget(), sid, src_level);

    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(src_x, src_y, src_x + width, src_y + height, dst_x, dst_y, dst_x + width, dst_y + height, mask,
                      GL_NEAREST);
    glEnable(GL_SCISSOR_TEST);

    if (depth)
    {
      glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, GL_TEXTURE_2D, 0, 0);
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_2D, 0, 0);
      glReadBuffer(GL_COLOR_ATTACHMENT0);
      glDrawBuffers(1, s_draw_buffers.data());
    }

    if (m_current_fbo)
    {
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_current_fbo);
      glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }
    else
    {
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
  }
}

void OpenGLDevice::ResolveTextureRegion(GPUTexture* dst, u32 dst_x, u32 dst_y, u32 dst_layer, u32 dst_level,
                                        GPUTexture* src, u32 src_x, u32 src_y, u32 width, u32 height)
{
  OpenGLTexture* D = static_cast<OpenGLTexture*>(dst);
  OpenGLTexture* S = static_cast<OpenGLTexture*>(src);

  // Clears may rebind the draw framebuffer, so they have to be committed before setting up the blit.
  const bool full_resolve = (width == D->GetMipWidth(dst_level) && height == D->GetMipHeight(dst_level));
  CommitClear(S);
  if (!full_resolve)
    CommitClear(D);

  glBindFramebuffer(GL_READ_FRAMEBUFFER, m_read_fbo);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_write_fbo);
  if (D->IsTextureArray())
    glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, D->GetGLId(), dst_level, dst_layer);
  else
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, D->GetGLTarget(), D->GetGLId(), dst_level);
  glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, S->GetGLTarget(), S->GetGLId(), 0);

  if (full_resolve)
  {
    D->SetState(GPUTexture::State::Dirty);
    if (glInvalidateFramebuffer)
    {
      const GLenum attachment = GL_COLOR_ATTACHMENT0;
      glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &attachment);
    }
  }

  s_stats.num_copies++;

  glDisable(GL_SCISSOR_TEST);
  glBlitFramebuffer(src_x, src_y, src_x + width, src_y + height, dst_x, dst_y, dst_x + width, dst_y + height,
                    GL_COLOR_BUFFER_BIT, GL_LINEAR);
  glEnable(GL_SCISSOR_TEST);

  if (m_current_fbo)
  {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_current_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  }
  else
  {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
}

void OpenGLDevice::ClearRenderTarget(GPUTexture* t, u32 c)
{
  GPUDevice::ClearRenderTarget(t, c);
  if (const s32 idx = IsRenderTargetBound(t); idx >= 0)
    CommitRTClearInFB(static_cast<OpenGLTexture*>(t), static_cast<u32>(idx));
}

void OpenGLDevice::ClearDepth(GPUTexture* t, float d)
{
  GPUDevice::ClearDepth(t, d);
  if (m_current_depth_target == t)
    CommitDSClearInFB(static_cast<OpenGLTexture*>(t));
}

void OpenGLDevice::InvalidateRenderTarget(GPUTexture* t)
{
  GPUDevice::InvalidateRenderTarget(t);
  if (t->IsRenderTarget())
  {
    if (const s32 idx = IsRenderTargetBound(t); idx >= 0)
      CommitRTClearInFB(static_cast<OpenGLTexture*>(t), static_cast<u32>(idx));
  }
  else
  {
    DebugAssert(t->IsDepthStencil());
    if (m_current_depth_target == t)
      CommitDSClearInFB(static_cast<OpenGLTexture*>(t));
  }
}

#ifdef ENABLE_GPU_OBJECT_NAMES

void OpenGLDevice::PushDebugGroup(const char* name)
{
  if (!glPushDebugGroup)
    return;

  glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0, static_cast<GLsizei>(std::strlen(name)), name);
}

void OpenGLDevice::PopDebugGroup()
{
  if (!glPopDebugGroup)
    return;

  glPopDebugGroup();
}

void OpenGLDevice::InsertDebugMessage(const char* msg)
{
  if (!glDebugMessageInsert)
    return;

  if (msg[0] != '\0')
  {
    glDebugMessageInsert(GL_DEBUG_SOURCE_APPLICATION, GL_DEBUG_TYPE_MARKER, 0, GL_DEBUG_SEVERITY_NOTIFICATION,
                         static_cast<GLsizei>(std::strlen(msg)), msg);
  }
}

#endif

static void GLAD_API_PTR GLDebugCallback(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length,
                                         const GLchar* message, const void* userParam)
{
  switch (severity)
  {
    case GL_DEBUG_SEVERITY_HIGH_KHR:
      ERROR_LOG(message);
      break;
    case GL_DEBUG_SEVERITY_MEDIUM_KHR:
      WARNING_LOG(message);
      break;
    case GL_DEBUG_SEVERITY_LOW_KHR:
      INFO_LOG(message);
      break;
    case GL_DEBUG_SEVERITY_NOTIFICATION:
      // Log_DebugPrint(message);
      break;
  }
}

bool OpenGLDevice::CreateDeviceAndMainSwapChain(std::string_view adapter, CreateFlags create_flags,
                                                const WindowInfo& wi, GPUVSyncMode vsync_mode,
                                                const ExclusiveFullscreenMode* exclusive_fullscreen_mode,
                                                std::optional<bool> exclusive_fullscreen_control, Error* error)
{
  WindowInfo wi_copy(wi);
  OpenGLContext::SurfaceHandle wi_surface;
  m_gl_context =
    OpenGLContext::Create(wi_copy, &wi_surface, HasCreateFlag(create_flags, CreateFlags::PreferGLESContext), error);
  if (!m_gl_context)
  {
    ERROR_LOG("Failed to create any GL context");
    m_gl_context.reset();
    return false;
  }

  // Context version restrictions are mostly fine here, but we still need to check for UBO for GL3.0.
  if (!m_gl_context->IsGLES() && !GLAD_GL_VERSION_3_1 && !GLAD_GL_ARB_uniform_buffer_object)
  {
    Error::SetStringView(error, "OpenGL 3.1 or GL_ARB_uniform_buffer_object is required.");
    m_gl_context.reset();
    return false;
  }

  if (m_debug_device && GLAD_GL_KHR_debug)
  {
    if (m_gl_context->IsGLES())
      glDebugMessageCallbackKHR(GLDebugCallback, nullptr);
    else
      glDebugMessageCallback(GLDebugCallback, nullptr);

    glEnable(GL_DEBUG_OUTPUT);
    glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
  }
  else
  {
    // Nail the function pointers so that we don't waste time calling them.
    glPushDebugGroup = nullptr;
    glPopDebugGroup = nullptr;
    glDebugMessageInsert = nullptr;
    glObjectLabel = nullptr;
  }

  // create main swap chain
  if (!wi_copy.IsSurfaceless())
  {
    // OpenGL does not support mailbox.
    m_main_swap_chain = std::make_unique<OpenGLSwapChain>(
      wi_copy, (vsync_mode == GPUVSyncMode::Mailbox) ? GPUVSyncMode::FIFO : vsync_mode, wi_surface);

    Error swap_interval_error;
    if (!OpenGLSwapChain::SetSwapInterval(m_gl_context.get(), m_main_swap_chain->GetVSyncMode(), &swap_interval_error))
      WARNING_LOG("Failed to set swap interval on main swap chain: {}", swap_interval_error.GetDescription());

    RenderBlankFrame();
  }

  if (!CheckFeatures(create_flags))
    return false;

  if (!CreateBuffers())
    return false;

  // Scissor test should always be enabled.
  glEnable(GL_SCISSOR_TEST);

  return true;
}

bool OpenGLDevice::CheckFeatures(CreateFlags create_flags)
{
  const bool is_gles = m_gl_context->IsGLES();

  m_render_api = is_gles ? RenderAPI::OpenGLES : RenderAPI::OpenGL;

  GLint major_version = 0, minor_version = 0;
  glGetIntegerv(GL_MAJOR_VERSION, &major_version);
  glGetIntegerv(GL_MINOR_VERSION, &minor_version);
  m_render_api_version = (static_cast<u32>(major_version) * 100u) + (static_cast<u32>(minor_version) * 10u);

  const char* vendor = (const char*)glGetString(GL_VENDOR);
  const char* renderer = (const char*)glGetString(GL_RENDERER);
  SetDriverType(GuessDriverType(0, vendor, renderer));

  // Don't use PBOs when we don't have ARB_buffer_storage, orphaning buffers probably ends up worse than just
  // using the normal texture update routines and letting the driver take care of it. PBOs are also completely
  // broken on mobile drivers.
  const bool is_shitty_mobile_driver =
    (m_driver_type == GPUDriverType::ARMProprietary || m_driver_type == GPUDriverType::QualcommProprietary ||
     m_driver_type == GPUDriverType::ImaginationProprietary || m_driver_type == GPUDriverType::ARMMesa);
  m_disable_pbo =
    (!GLAD_GL_VERSION_4_4 && !GLAD_GL_ARB_buffer_storage && !GLAD_GL_EXT_buffer_storage) || is_shitty_mobile_driver;
  m_disable_async_download = m_disable_pbo;
  if (m_disable_pbo && !is_shitty_mobile_driver)
    WARNING_LOG("Not using PBOs for texture uploads because buffer_storage is unavailable.");
  else if (m_disable_pbo)
    WARNING_LOG("Disabling PBOs due to known slow or broken driver.");

  GLint max_texture_size = 1024;
  GLint max_samples = 1;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture_size);
  DEV_LOG("GL_MAX_TEXTURE_SIZE: {}", max_texture_size);
  glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
  DEV_LOG("GL_MAX_SAMPLES: {}", max_samples);

  // Multisampled textures have their own limits, and are not available at all in GLES 3.0.
  if (GLAD_GL_VERSION_3_2 || GLAD_GL_ARB_texture_multisample || GLAD_GL_ES_VERSION_3_1)
  {
    GLint max_color_samples = 1, max_depth_samples = 1;
    glGetIntegerv(GL_MAX_COLOR_TEXTURE_SAMPLES, &max_color_samples);
    glGetIntegerv(GL_MAX_DEPTH_TEXTURE_SAMPLES, &max_depth_samples);
    max_samples = std::min(max_samples, std::min(max_color_samples, max_depth_samples));
  }
  else
  {
    max_samples = 1;
  }
  m_max_texture_size = std::max(1024u, static_cast<u32>(max_texture_size));
  m_max_multisamples = static_cast<u16>(std::max(1u, static_cast<u32>(max_samples)));

  GLint max_dual_source_draw_buffers = 0;
  glGetIntegerv(GL_MAX_DUAL_SOURCE_DRAW_BUFFERS, &max_dual_source_draw_buffers);
  m_features.dual_source_blend =
    !HasCreateFlag(create_flags, CreateFlags::DisableDualSourceBlend) && (max_dual_source_draw_buffers > 0) &&
    (GLAD_GL_VERSION_3_3 || GLAD_GL_ARB_blend_func_extended || GLAD_GL_EXT_blend_func_extended);

  m_features.framebuffer_fetch =
    !HasCreateFlag(create_flags, CreateFlags::DisableFeedbackLoops | CreateFlags::DisableFramebufferFetch) &&
    (GLAD_GL_EXT_shader_framebuffer_fetch || GLAD_GL_ARM_shader_framebuffer_fetch);

#ifdef __APPLE__
  // Partial texture buffer uploads appear to be broken in macOS's OpenGL driver.
  m_features.texture_buffers = false;
#else
  m_features.texture_buffers =
    !HasCreateFlag(create_flags, CreateFlags::DisableTextureBuffers) && (GLAD_GL_VERSION_3_1 || GLAD_GL_ES_VERSION_3_2);

  // And Samsung's ANGLE/GLES driver?
  if (std::strstr(reinterpret_cast<const char*>(glGetString(GL_RENDERER)), "ANGLE"))
    m_features.texture_buffers = false;

  if (m_features.texture_buffers)
  {
    GLint max_texel_buffer_size = 0;
    glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, reinterpret_cast<GLint*>(&max_texel_buffer_size));
    DEV_LOG("GL_MAX_TEXTURE_BUFFER_SIZE: {}", max_texel_buffer_size);
    if (max_texel_buffer_size < static_cast<GLint>(MIN_TEXEL_BUFFER_ELEMENTS))
    {
      WARNING_LOG("GL_MAX_TEXTURE_BUFFER_SIZE ({}) is below required minimum ({}), not using texture buffers.",
                  max_texel_buffer_size, MIN_TEXEL_BUFFER_ELEMENTS);
      m_features.texture_buffers = false;
    }
  }
#endif

  if (!m_features.texture_buffers && !HasCreateFlag(create_flags, CreateFlags::DisableTextureBuffers))
  {
    // Try SSBOs.
    GLint max_fragment_storage_blocks = 0;
    GLint64 max_ssbo_size = 0;
    if (GLAD_GL_VERSION_4_3 || GLAD_GL_ES_VERSION_3_1 || GLAD_GL_ARB_shader_storage_buffer_object)
    {
      glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &max_fragment_storage_blocks);
      glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_ssbo_size);
    }

    DEV_LOG("GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS: {}", max_fragment_storage_blocks);
    DEV_LOG("GL_MAX_SHADER_STORAGE_BLOCK_SIZE: {}", max_ssbo_size);
    m_features.texture_buffers_emulated_with_ssbo =
      (max_fragment_storage_blocks > 0 && max_ssbo_size >= static_cast<GLint64>(1024 * 512 * sizeof(u16)));
    if (m_features.texture_buffers_emulated_with_ssbo)
    {
      INFO_LOG("Using shader storage buffers for VRAM writes.");
      m_features.texture_buffers = true;
    }
    else
    {
      WARNING_LOG("Both texture buffers and SSBOs are not supported. Performance will suffer.");
    }
  }

  // Sample rate shading is broken on AMD and Intel.
  // If AMD and Intel can't get it right, I very much doubt broken mobile drivers can.
  m_features.per_sample_shading = (GLAD_GL_VERSION_4_0 || GLAD_GL_ES_VERSION_3_2 || GLAD_GL_ARB_sample_shading) &&
                                  (m_driver_type != GPUDriverType::AMDProprietary &&
                                   m_driver_type != GPUDriverType::IntelProprietary && !is_shitty_mobile_driver);

  // noperspective is not supported in GLSL ES.
  m_features.noperspective_interpolation = !is_gles;

  // glBlitFramebufer with same source/destination is only legal in desktop GL, invalid in GLES.
  // So, blit from the shadow texture, like in the other renderers.
  m_features.texture_copy_to_self = (!is_gles || GLAD_GL_EXT_copy_image || GLAD_GL_OES_copy_image) &&
                                    !HasCreateFlag(create_flags, CreateFlags::DisableTextureCopyToSelf);

  m_features.feedback_loops = false;

  m_features.geometry_shaders = !HasCreateFlag(create_flags, CreateFlags::DisableGeometryShaders) &&
                                (GLAD_GL_VERSION_3_2 || GLAD_GL_ES_VERSION_3_2);
  // Deliberately require buffer storage for persistent coherent SSBO readback. A future
  // nonpersistent path could use glBufferData(), GL_BUFFER_UPDATE_BARRIER_BIT, and
  // glMapBufferRange(GL_MAP_READ_BIT), unmapping before the next GPU write.
  // This bypasses pixel transfers, so the PBO driver blacklist does not apply.
  m_features.compute_shaders = !HasCreateFlag(create_flags, CreateFlags::DisableComputeShaders) &&
                               (GLAD_GL_VERSION_4_3 || GLAD_GL_ES_VERSION_3_1) &&
                               (GLAD_GL_VERSION_4_4 || GLAD_GL_ARB_buffer_storage || GLAD_GL_EXT_buffer_storage);

  // Mesa's svga (VMware) driver loses writes to a render target after it has been sampled in a compute shader:
  // later copies/draws/sampling see different backing surfaces. Fixed by SVGA_NO_SURFACE_VIEW=1, so it's a driver bug.
  if (m_features.compute_shaders && m_driver_type == GPUDriverType::VMwareMesa)
  {
    WARNING_LOG("Disabling compute shaders due to broken SVGA3D driver.");
    m_features.compute_shaders = false;
  }

  // Not worth the risk on mobile drivers. Only costs VRAM readback encoding speed and ReShade compute passes.
  if (m_features.compute_shaders && is_shitty_mobile_driver)
  {
    WARNING_LOG("Disabling compute shaders on mobile driver.");
    m_features.compute_shaders = false;
  }

  if (m_features.compute_shaders)
  {
    GLint images = 0;
    glGetIntegerv(GL_MAX_COMPUTE_IMAGE_UNIFORMS, &images);
    GLint blocks = 0, invocations = 0, shared_size = 0, samplers = 0, ubos = 0;
    GLint group_x = 0, group_y = 0;
    GLint64 buffer_size = 0;
    glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
    glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &invocations);
    glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE, &shared_size);
    glGetIntegerv(GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS, &samplers);
    glGetIntegerv(GL_MAX_COMPUTE_UNIFORM_BLOCKS, &ubos);
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &group_x);
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 1, &group_y);
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &buffer_size);
    m_features.compute_shaders = (images >= static_cast<GLint>(MAX_IMAGE_RENDER_TARGETS) && blocks >= 1 &&
                                  invocations >= 64 && shared_size >= 128 && samplers >= 1 && ubos >= 1 &&
                                  group_x >= 8 && group_y >= 8 && buffer_size >= 1024 * 512 * 2);
  }

  m_features.gpu_timing = m_gl_context->IsGLES() ?
                            (GLAD_GL_EXT_disjoint_timer_query && glGetQueryObjectivEXT && glGetQueryObjectui64vEXT) :
                            (GLAD_GL_VERSION_3_3 || GLAD_GL_ARB_timer_query);
  m_features.partial_msaa_resolve = true;
  m_features.memory_import = !HasCreateFlag(create_flags, CreateFlags::DisableMemoryImport);
  m_features.exclusive_fullscreen = false;
  m_features.explicit_present = false;
  m_features.timed_present = false;
  m_features.per_present_vsync = true;

  m_features.shader_cache = false;
  m_features.thread_safe_shader_compile = false;

  m_features.dxt_textures =
    (!HasCreateFlag(create_flags, CreateFlags::DisableCompressedTextures) && GLAD_GL_EXT_texture_compression_s3tc);
  m_features.bptc_textures =
    (!HasCreateFlag(create_flags, CreateFlags::DisableCompressedTextures) &&
     (GLAD_GL_VERSION_4_2 || GLAD_GL_ARB_texture_compression_bptc || GLAD_GL_EXT_texture_compression_bptc));

  m_features.pipeline_cache = m_gl_context->IsGLES() || GLAD_GL_ARB_get_program_binary;
  if (m_features.pipeline_cache)
  {
    // check that there's at least one format and the extension isn't being "faked"
    GLint num_formats = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &num_formats);
    DEV_LOG("{} program binary formats supported by driver", num_formats);
    m_features.pipeline_cache = (num_formats > 0);
  }

  if (!m_features.pipeline_cache)
  {
    WARNING_LOG("Your GL driver does not support program binaries. Hopefully it has a built-in cache, otherwise "
                "startup will be slow due to compiling shaders.");
  }

  // Mobile drivers prefer textures to not be updated mid-frame.
  m_features.prefer_unused_textures =
    is_gles || ((static_cast<u16>(m_driver_type) & static_cast<u16>(GPUDriverType::MobileFlag)) ==
                static_cast<u16>(GPUDriverType::MobileFlag));

  if (m_driver_type == GPUDriverType::IntelProprietary)
  {
    // Intel drivers corrupt image on readback when syncs are used for downloads.
    WARNING_LOG("Disabling async downloads with PBOs due to it being broken on Intel drivers.");
    m_disable_async_download = true;
  }

  m_use_get_texture_sub_image = GLAD_GL_VERSION_4_5 || GLAD_GL_ARB_get_texture_sub_image;
  if (m_driver_type == GPUDriverType::NVIDIAProprietary)
  {
    // glReadPixels() is about 2x as fast as glGetTextureSubImage() on NVIDIA drivers.
    m_use_get_texture_sub_image = false;

    // Using PBOs for texture uploads in RGB5A1 format is **incredibly** slow on NVIDIA.
    // It causes stalls for 16ms+ when creating or waiting for syncs. It looks like the driver gets
    // stuck contended on a lock with a worker thread, where the worker thread is buzzing away
    // rotating 16-bit words right by one bit. Even weirder, it looks like it's in jitted code????
    // And it's not even vectorized???? This is the sort of rubbish I'd expect from Adreno or Mali,
    // seeing it on NVIDIA is very wtf.
    m_disable_pbo = true;
  }

  return true;
}

u16 OpenGLDevice::GetShaderCacheVersion() const
{
  // Incorporate feature bits into the archive version so that device capability changes don't load the wrong shaders.
  const u32 glsl_version = ShaderGen::GetGLSLVersion(m_render_api);
  const bool glsl_interface_blocks = ShaderGen::UseGLSLInterfaceBlocks();
  const bool glsl_binding_layout = ShaderGen::UseGLSLBindingLayout();
  DebugAssert(glsl_version <= ((1u << 10) - 1));

  return Truncate16(glsl_version) | (BoolToUInt16(m_features.dual_source_blend) << 15) |
         (BoolToUInt16(m_features.framebuffer_fetch) << 14) | (BoolToUInt16(m_features.texture_buffers) << 13) |
         (BoolToUInt16(m_features.texture_buffers_emulated_with_ssbo) << 12) |
         (BoolToUInt16(glsl_interface_blocks) << 11) | (BoolToUInt16(glsl_binding_layout) << 10);
}

void OpenGLDevice::DestroyDevice()
{
  if (!m_gl_context)
    return;

  DestroyBuffers();

  m_gl_context->DoneCurrent();
  m_main_swap_chain.reset();
  m_gl_context.reset();
}

void OpenGLDevice::UnbindFromCurrentThread()
{
  m_gl_context->DoneCurrent();
}

bool OpenGLDevice::BindToCurrentThread(Error* error)
{
  OpenGLContext::SurfaceHandle surface =
    m_main_swap_chain ? static_cast<OpenGLSwapChain*>(m_main_swap_chain.get())->GetSurfaceHandle() : nullptr;
  return m_gl_context->MakeCurrent(surface, error);
}

OpenGLSwapChain::OpenGLSwapChain(const WindowInfo& wi, GPUVSyncMode vsync_mode,
                                 OpenGLContext::SurfaceHandle surface_handle)
  : GPUSwapChain(wi, vsync_mode), m_surface_handle(surface_handle)
{
}

OpenGLSwapChain::~OpenGLSwapChain()
{
  OpenGLDevice::GetContext()->DestroySurface(m_surface_handle);
}

bool OpenGLSwapChain::ResizeBuffers(u32 new_width, u32 new_height, Error* error)
{
  if (m_window_info.surface_width == new_width && m_window_info.surface_height == new_height)
    return true;

  m_window_info.surface_width = static_cast<u16>(new_width);
  m_window_info.surface_height = static_cast<u16>(new_height);

  OpenGLDevice::GetContext()->ResizeSurface(m_window_info, m_surface_handle);
  return true;
}

bool OpenGLSwapChain::SetVSyncMode(GPUVSyncMode mode, Error* error)
{
  // OpenGL does not support Mailbox.
  mode = (mode == GPUVSyncMode::Mailbox) ? GPUVSyncMode::FIFO : mode;

  if (m_vsync_mode == mode)
    return true;

  const bool is_main_swap_chain = (g_gpu_device->GetMainSwapChain() == this);

  OpenGLContext* ctx = OpenGLDevice::GetContext();
  if (!is_main_swap_chain && !ctx->MakeCurrent(m_surface_handle, error))
    return false;

  const bool result = SetSwapInterval(ctx, mode, error);

  if (!is_main_swap_chain && g_gpu_device->HasMainSwapChain() &&
      !ctx->MakeCurrent(static_cast<OpenGLSwapChain*>(g_gpu_device->GetMainSwapChain())->m_surface_handle, error))
  {
    return false;
  }

  if (!result)
    return false;

  m_vsync_mode = mode;
  return true;
}

bool OpenGLSwapChain::SetSwapInterval(OpenGLContext* ctx, GPUVSyncMode mode, Error* error)
{
  // Window framebuffer has to be bound to call SetSwapInterval.
  const s32 interval = static_cast<s32>(mode == GPUVSyncMode::FIFO);
  GLint current_fbo = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &current_fbo);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

  const bool result = ctx->SetSwapInterval(interval, error);

  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, current_fbo);
  return result;
}

std::unique_ptr<GPUSwapChain> OpenGLDevice::CreateSwapChain(const WindowInfo& wi, GPUVSyncMode vsync_mode,
                                                            const ExclusiveFullscreenMode* exclusive_fullscreen_mode,
                                                            std::optional<bool> exclusive_fullscreen_control,
                                                            Error* error)
{
  if (wi.IsSurfaceless())
  {
    Error::SetStringView(error, "Trying to create a surfaceless swap chain.");
    return {};
  }

  // OpenGL does not support mailbox.
  vsync_mode = (vsync_mode == GPUVSyncMode::Mailbox) ? GPUVSyncMode::FIFO : vsync_mode;

  WindowInfo wi_copy(wi);
  const OpenGLContext::SurfaceHandle surface_handle = m_gl_context->CreateSurface(wi_copy, error);
  if (!surface_handle)
    return {};

  if (!m_gl_context->MakeCurrent(surface_handle, error))
  {
    m_gl_context->DestroySurface(surface_handle);
    return {};
  }

  Error swap_interval_error;
  if (!OpenGLSwapChain::SetSwapInterval(m_gl_context.get(), vsync_mode, &swap_interval_error))
    WARNING_LOG("Failed to set swap interval on new swap chain: {}", swap_interval_error.GetDescription());

  RenderBlankFrame();

  // only bother switching back if we actually have a main swap chain, avoids a couple of
  // SetCurrent() calls when we're switching to and from fullscreen.
  if (m_main_swap_chain)
    m_gl_context->MakeCurrent(static_cast<OpenGLSwapChain*>(m_main_swap_chain.get())->GetSurfaceHandle());

  return std::make_unique<OpenGLSwapChain>(wi_copy, vsync_mode, surface_handle);
}

bool OpenGLDevice::SwitchToSurfacelessRendering(Error* error)
{
  // We need to switch to surfaceless if we're temporarily destroying, otherwise we can't issue GL commands.
  return m_gl_context->MakeCurrent(nullptr, error);
}

std::string OpenGLDevice::GetDriverInfo() const
{
  const char* gl_vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
  const char* gl_renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  const char* gl_version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
  const char* gl_shading_language_version = reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION));
  return fmt::format("OpenGL Context:\n{}\n{} {}\nGLSL: {}", gl_version, gl_vendor, gl_renderer,
                     gl_shading_language_version);
}

void OpenGLDevice::FlushCommands()
{
  EndTimestampQuery();
  glFlush();
  if (m_gpu_timing_enabled)
    StartTimestampQuery();
  TrimTexturePool();
}

void OpenGLDevice::WaitForGPUIdle()
{
  EndTimestampQuery();
  glFinish();
  if (m_gpu_timing_enabled)
    StartTimestampQuery();
  TrimTexturePool();
}

void OpenGLDevice::RenderBlankFrame()
{
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearBufferfv(GL_COLOR, 0, GSVector4::cxpr(0.0f, 0.0f, 0.0f, 1.0f).F32);
  glColorMask(m_last_blend_state.write_r, m_last_blend_state.write_g, m_last_blend_state.write_b,
              m_last_blend_state.write_a);
  glEnable(GL_SCISSOR_TEST);
  m_gl_context->SwapBuffers();
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_current_fbo);
}

s32 OpenGLDevice::IsRenderTargetBound(const GPUTexture* tex) const
{
  for (u32 i = 0; i < m_num_current_render_targets; i++)
  {
    if (m_current_render_targets[i] == tex)
      return static_cast<s32>(i);
  }

  return -1;
}

GLuint OpenGLDevice::CreateFramebuffer(GPUTexture* const* rts, u32 num_rts, GPUTexture* ds, u32 flags)
{
  UNREFERENCED_VARIABLE(flags);

  glGetError();

  GLuint fbo_id;
  glGenFramebuffers(1, &fbo_id);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_id);

  for (u32 i = 0; i < num_rts; i++)
  {
    OpenGLTexture* const RT = static_cast<OpenGLTexture*>(rts[i]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, RT->GetGLTarget(), RT->GetGLId(), 0);
  }

  if (ds)
  {
    OpenGLTexture* const DS = static_cast<OpenGLTexture*>(ds);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, DS->GetGLTarget(), DS->GetGLId(), 0);
  }

  glDrawBuffers(num_rts, s_draw_buffers.data());

  if (num_rts == 0)
  {
    // Depth-only framebuffers are incomplete prior to GL 4.1 if the read buffer still points to a colour attachment.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_id);
    glReadBuffer(GL_NONE);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  }

  const GLenum err = glGetError();
  if (err != GL_NO_ERROR || glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) [[unlikely]]
  {
    ERROR_LOG("Failed to create GL framebuffer: {}", static_cast<s32>(err));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, OpenGLDevice::GetInstance().m_current_fbo);
    glDeleteFramebuffers(1, &fbo_id);
    return {};
  }

  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, OpenGLDevice::GetInstance().m_current_fbo);
  return fbo_id;
}

void OpenGLDevice::DestroyFramebuffer(GLuint fbo)
{
  if (fbo != 0)
    glDeleteFramebuffers(1, &fbo);
}

bool OpenGLDevice::CreateBuffers()
{
  // Core profile has no default VAO, and the index buffer binding is VAO state, so we need one bound at all times.
  glGenVertexArrays(1, &m_default_vao);
  glBindVertexArray(m_default_vao);

  if (!(m_vertex_buffer = OpenGLStreamBuffer::Create(GL_ARRAY_BUFFER, VERTEX_BUFFER_SIZE)) ||
      !(m_index_buffer = OpenGLStreamBuffer::Create(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE)) ||
      !(m_uniform_buffer = OpenGLStreamBuffer::Create(GL_UNIFORM_BUFFER, UNIFORM_BUFFER_SIZE)) ||
      !(m_push_constant_buffer = OpenGLStreamBuffer::Create(GL_UNIFORM_BUFFER, PUSH_CONSTANT_BUFFER_SIZE))) [[unlikely]]
  {
    ERROR_LOG("Failed to create one or more device buffers.");
    return false;
  }

  GL_OBJECT_NAME(m_vertex_buffer, "Device Vertex Buffer");
  GL_OBJECT_NAME(m_index_buffer, "Device Index Buffer");
  GL_OBJECT_NAME(m_uniform_buffer, "Device Uniform Buffer");
  GL_OBJECT_NAME(m_push_constant_buffer, "Device Push Constant Buffer");

  glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, reinterpret_cast<GLint*>(&m_uniform_buffer_alignment));
  m_uniform_buffer_alignment = std::max<GLuint>(m_uniform_buffer_alignment, 16);

  if (!m_disable_pbo)
  {
    if (!(m_texture_stream_buffer = OpenGLStreamBuffer::Create(GL_PIXEL_UNPACK_BUFFER, SMALL_TEXTURE_BUFFER_SIZE)))
      [[unlikely]]
    {
      ERROR_LOG("Failed to create texture stream buffer");
      return false;
    }

    // Need to unbind otherwise normal uploads will fail.
    m_texture_stream_buffer->Unbind();

    GL_OBJECT_NAME(m_texture_stream_buffer, "Device Texture Stream Buffer");
  }

  GLuint fbos[2];
  glGetError();
  glGenFramebuffers(static_cast<GLsizei>(std::size(fbos)), fbos);
  if (const GLenum err = glGetError(); err != GL_NO_ERROR) [[unlikely]]
  {
    ERROR_LOG("Failed to create framebuffers: {}", err);
    return false;
  }
  m_read_fbo = fbos[0];
  m_write_fbo = fbos[1];

  return true;
}

void OpenGLDevice::DestroyBuffers()
{
  if (m_write_fbo != 0)
    glDeleteFramebuffers(1, &m_write_fbo);
  if (m_read_fbo != 0)
    glDeleteFramebuffers(1, &m_read_fbo);
  m_texture_stream_buffer.reset();
  m_push_constant_buffer.reset();
  m_uniform_buffer.reset();
  m_index_buffer.reset();
  m_vertex_buffer.reset();
  if (m_default_vao != 0)
    glDeleteVertexArrays(1, &m_default_vao);
}

GPUPresentResult OpenGLDevice::BeginPresent(GPUSwapChain* swap_chain, u32 clear_color)
{
  m_gl_context->MakeCurrent(static_cast<OpenGLSwapChain*>(swap_chain)->GetSurfaceHandle());

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (m_framebuffer_srgb)
  {
    m_framebuffer_srgb = false;
    glDisable(GL_FRAMEBUFFER_SRGB);
  }
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearBufferfv(GL_COLOR, 0, GSVector4::unorm8(clear_color).F32);
  glColorMask(m_last_blend_state.write_r, m_last_blend_state.write_g, m_last_blend_state.write_b,
              m_last_blend_state.write_a);
  glEnable(GL_SCISSOR_TEST);

  if (m_bind_render_targets_as_images)
  {
    for (u32 i = 0; i < m_num_current_render_targets; i++)
      glBindImageTexture(i, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
    m_bind_render_targets_as_images = false;
  }

  m_current_fbo = 0;
  m_num_current_render_targets = 0;
  std::memset(m_current_render_targets.data(), 0, sizeof(m_current_render_targets));
  m_current_depth_target = nullptr;

  const GSVector4i window_rc =
    GSVector4i(0, 0, static_cast<s32>(swap_chain->GetWidth()), static_cast<s32>(swap_chain->GetHeight()));
  m_last_viewport = window_rc;
  m_last_scissor = window_rc;
  UpdateViewport();
  UpdateScissor();
  return GPUPresentResult::OK;
}

GPUPresentResult OpenGLDevice::EndPresent(GPUSwapChain* swap_chain, bool explicit_present, u64 present_time)
{
  DebugAssert(!explicit_present && present_time == 0);
  DebugAssert(m_current_fbo == 0);

  if (swap_chain == m_main_swap_chain.get() && m_gpu_timing_enabled)
  {
    PopTimestampQuery();
    EndTimestampQuery();
  }

  m_gl_context->SwapBuffers();

  if (swap_chain == m_main_swap_chain.get() && m_gpu_timing_enabled)
    StartTimestampQuery();

  TrimTexturePool();
  return GPUPresentResult::OK;
}

GPUPresentResult OpenGLDevice::SubmitPresent(GPUSwapChain* swap_chain)
{
  Panic("Not supported by this API.");
}

void OpenGLDevice::CreateTimestampQueries()
{
  const bool gles = m_gl_context->IsGLES();
  const auto GenQueries = gles ? glGenQueriesEXT : glGenQueries;

  GenQueries(static_cast<u32>(m_timestamp_queries.size()), m_timestamp_queries.data());
  StartTimestampQuery();
}

void OpenGLDevice::DestroyTimestampQueries()
{
  if (m_timestamp_queries[0] == 0)
    return;

  const bool gles = m_gl_context->IsGLES();
  const auto DeleteQueries = gles ? glDeleteQueriesEXT : glDeleteQueries;

  if (m_timestamp_query_started)
  {
    const auto EndQuery = gles ? glEndQueryEXT : glEndQuery;
    EndQuery(GL_TIME_ELAPSED);
  }

  DeleteQueries(static_cast<u32>(m_timestamp_queries.size()), m_timestamp_queries.data());
  m_timestamp_queries.fill(0);
  m_read_timestamp_query = 0;
  m_write_timestamp_query = 0;
  m_waiting_timestamp_queries = 0;
  m_timestamp_query_started = false;
}

void OpenGLDevice::PopTimestampQuery()
{
  const bool gles = IsGLES();
  if (gles)
  {
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    if (disjoint)
    {
      VERBOSE_LOG("GPU timing disjoint, resetting.");
      if (m_timestamp_query_started)
        glEndQueryEXT(GL_TIME_ELAPSED);

      m_read_timestamp_query = 0;
      m_write_timestamp_query = 0;
      m_waiting_timestamp_queries = 0;
      m_timestamp_query_started = false;
    }
  }

  const auto GetQueryObjectiv = gles ? glGetQueryObjectivEXT : glGetQueryObjectiv;
  const auto GetQueryObjectui64v = gles ? glGetQueryObjectui64vEXT : glGetQueryObjectui64v;
  while (m_waiting_timestamp_queries > 0)
  {
    GLint available = 0;
    GetQueryObjectiv(m_timestamp_queries[m_read_timestamp_query], GL_QUERY_RESULT_AVAILABLE, &available);
    if (!available)
      break;

    u64 result = 0;
    GetQueryObjectui64v(m_timestamp_queries[m_read_timestamp_query], GL_QUERY_RESULT, &result);

    // Ignore obviously bogus results from broken drivers (e.g. negative wraparound on Adreno).
    static constexpr u64 MAX_SANE_QUERY_TIME_NS = 1000000000ull; // 1 second
    if (result <= MAX_SANE_QUERY_TIME_NS) [[likely]]
      m_accumulated_gpu_time += static_cast<float>(static_cast<double>(result) / 1000000.0);
    else
      DEV_LOG("Discarding bogus GPU timer query result {}", result);

    m_read_timestamp_query = (m_read_timestamp_query + 1) % NUM_TIMESTAMP_QUERIES;
    m_waiting_timestamp_queries--;
  }
}

void OpenGLDevice::StartTimestampQuery()
{
  if (m_timestamp_query_started || m_waiting_timestamp_queries == NUM_TIMESTAMP_QUERIES)
    return;

  const bool gles = IsGLES();
  const auto BeginQuery = gles ? glBeginQueryEXT : glBeginQuery;

  BeginQuery(GL_TIME_ELAPSED, m_timestamp_queries[m_write_timestamp_query]);
  m_timestamp_query_started = true;
}

void OpenGLDevice::EndTimestampQuery()
{
  if (m_timestamp_query_started)
  {
    const auto EndQuery = IsGLES() ? glEndQueryEXT : glEndQuery;
    EndQuery(GL_TIME_ELAPSED);

    m_write_timestamp_query = (m_write_timestamp_query + 1) % NUM_TIMESTAMP_QUERIES;
    m_timestamp_query_started = false;
    m_waiting_timestamp_queries++;
  }
}

bool OpenGLDevice::SetGPUTimingEnabled(bool enabled)
{
  if (m_gpu_timing_enabled == enabled)
    return true;
  else if (!m_features.gpu_timing)
    return false;

  m_gpu_timing_enabled = enabled;
  if (m_gpu_timing_enabled)
    CreateTimestampQueries();
  else
    DestroyTimestampQueries();

  return true;
}

float OpenGLDevice::GetAndResetAccumulatedGPUTime()
{
  const float value = m_accumulated_gpu_time;
  m_accumulated_gpu_time = 0.0f;
  return value;
}

void OpenGLDevice::SetActiveTexture(u32 slot)
{
  if (m_last_texture_unit != slot)
  {
    m_last_texture_unit = slot;
    glActiveTexture(GL_TEXTURE0 + slot);
  }
}

void OpenGLDevice::UnbindTexture(GLuint id)
{
  for (u32 slot = 0; slot < MAX_TEXTURE_SAMPLERS; slot++)
  {
    auto& ss = m_last_samplers[slot];
    if (ss.first == id)
    {
      ss.first = 0;

      SetActiveTexture(slot);
      glBindTexture(GL_TEXTURE_2D, 0);
    }
  }
}

void OpenGLDevice::UnbindTexture(OpenGLTexture* tex)
{
  UnbindTexture(tex->GetGLId());

  if (tex->IsRenderTarget() || (m_bind_render_targets_as_images && IsRenderTargetBound(tex) >= 0))
  {
    for (u32 i = 0; i < m_num_current_render_targets; i++)
    {
      if (m_current_render_targets[i] == tex)
      {
        DEV_LOG("Unbinding current RT");
        SetRenderTargets(nullptr, 0, m_current_depth_target);
        break;
      }
    }

    m_framebuffer_manager.RemoveRTReferences(tex);
  }
  else if (tex->IsDepthStencil())
  {
    if (m_current_depth_target == tex)
    {
      DEV_LOG("Unbinding current DS");
      SetRenderTargets(nullptr, 0, nullptr);
    }

    m_framebuffer_manager.RemoveDSReferences(tex);
  }
}

void OpenGLDevice::UnbindTextureBuffer(OpenGLTextureBuffer* tex)
{
  if (m_features.texture_buffers_emulated_with_ssbo)
  {
    const GLuint id = tex->GetBuffer()->GetGLBufferId();
    if (m_last_ssbo == id)
    {
      m_last_ssbo = 0;
      glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    }
  }
  else
  {
    const GLuint tex_id = tex->GetTextureId();
    auto& ss = m_last_samplers[TEXTURE_BUFFER_SLOT];
    if (ss.first == tex_id)
    {
      ss.first = 0;

      SetActiveTexture(TEXTURE_BUFFER_SLOT);
      glBindTexture(GL_TEXTURE_BUFFER, 0);
    }
  }
}

void OpenGLDevice::UnbindSampler(GLuint id)
{
  for (u32 slot = 0; slot < MAX_TEXTURE_SAMPLERS; slot++)
  {
    auto& ss = m_last_samplers[slot];
    if (ss.second == id)
    {
      ss.second = 0;
      glBindSampler(slot, 0);
    }
  }
}

void OpenGLDevice::UnbindPipeline(const OpenGLPipeline* pl)
{
  if (m_current_pipeline == pl)
  {
    m_current_pipeline = nullptr;
    m_last_program = 0;
    glUseProgram(0);
  }
}

void OpenGLDevice::Draw(u32 vertex_count, u32 base_vertex)
{
  s_stats.num_draws++;

  if (glDrawElementsBaseVertex) [[likely]]
  {
    glDrawArrays(m_current_pipeline->GetTopology(), base_vertex, vertex_count);
    return;
  }

  SetVertexBufferOffsets(base_vertex);
  glDrawArrays(m_current_pipeline->GetTopology(), 0, vertex_count);
}

void OpenGLDevice::DrawWithPushConstants(u32 vertex_count, u32 base_vertex, const void* push_constants,
                                         u32 push_constants_size)
{
  PushUniformBuffer(push_constants, push_constants_size);
  Draw(vertex_count, base_vertex);
}

void OpenGLDevice::DrawIndexed(u32 index_count, u32 base_index, u32 base_vertex)
{
  s_stats.num_draws++;

  if (glDrawElementsBaseVertex) [[likely]]
  {
    const void* indices = reinterpret_cast<const void*>(static_cast<uintptr_t>(base_index) * sizeof(u16));
    glDrawElementsBaseVertex(m_current_pipeline->GetTopology(), index_count, GL_UNSIGNED_SHORT, indices, base_vertex);
    return;
  }

  SetVertexBufferOffsets(base_vertex);

  const void* indices = reinterpret_cast<const void*>(static_cast<uintptr_t>(base_index) * sizeof(u16));
  glDrawElements(m_current_pipeline->GetTopology(), index_count, GL_UNSIGNED_SHORT, indices);
}

void OpenGLDevice::DrawIndexedWithPushConstants(u32 index_count, u32 base_index, u32 base_vertex,
                                                const void* push_constants, u32 push_constants_size)
{
  PushUniformBuffer(push_constants, push_constants_size);
  DrawIndexed(index_count, base_index, base_vertex);
}

void OpenGLDevice::Dispatch(u32 threads_x, u32 threads_y, u32 threads_z, u32 group_size_x, u32 group_size_y,
                            u32 group_size_z)
{
  DebugAssert(m_current_pipeline && !m_current_pipeline->GetVAO());
  const bool image_output = m_current_pipeline->GetLayout() == GPUPipeline::Layout::ComputePostProcessing;
  if (image_output)
  {
    DebugAssert(m_bind_render_targets_as_images);
    for (u32 i = 0; i < m_num_current_render_targets; i++)
    {
      CommitClear(m_current_render_targets[i]);
      m_current_render_targets[i]->SetState(GPUTexture::State::Dirty);
    }
  }
  else
  {
    DebugAssert(m_compute_output_buffer);
  }

  const auto& [x, y, z] = GetDispatchCount(threads_x, threads_y, threads_z, group_size_x, group_size_y, group_size_z);
  glDispatchCompute(x, y, z);
  s_stats.num_draws++;

  if (image_output)
  {
    // Publish image writes to later sampling, image accesses, framebuffer operations, and texture transfers
    // (including readback and mipmap generation).
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT |
                    GL_TEXTURE_UPDATE_BARRIER_BIT);
  }
  else
  {
    m_compute_output_buffer->RecordShaderWrite();
  }
}

void OpenGLDevice::MapVertexBuffer(u32 vertex_size, u32 vertex_count, void** map_ptr, u32* map_space,
                                   u32* map_base_vertex)
{
  const auto res = m_vertex_buffer->Map(vertex_size, vertex_size * vertex_count);
  *map_ptr = res.pointer;
  *map_space = res.space_aligned;
  *map_base_vertex = res.index_aligned;
}

void OpenGLDevice::UnmapVertexBuffer(u32 vertex_size, u32 vertex_count)
{
  const u32 size = vertex_size * vertex_count;
  s_stats.buffer_streamed += size;
  m_vertex_buffer->Unmap(size);
}

void OpenGLDevice::MapIndexBuffer(u32 index_count, DrawIndex** map_ptr, u32* map_space, u32* map_base_index)
{
  const auto res = m_index_buffer->Map(sizeof(DrawIndex), sizeof(DrawIndex) * index_count);
  *map_ptr = static_cast<DrawIndex*>(res.pointer);
  *map_space = res.space_aligned;
  *map_base_index = res.index_aligned;
}

void OpenGLDevice::UnmapIndexBuffer(u32 used_index_count)
{
  const u32 size = sizeof(DrawIndex) * used_index_count;
  s_stats.buffer_streamed += size;
  m_index_buffer->Unmap(size);
}

void OpenGLDevice::PushUniformBuffer(const void* data, u32 data_size)
{
  DebugAssert(data_size <= UNIFORM_PUSH_CONSTANTS_SIZE);

  // std140 blocks are padded to a multiple of 16 bytes, and GLES drivers reject draws where the bound range is
  // smaller than the block. So bind the padded size, but only copy what the caller provided.
  const u32 bind_size = Common::AlignUpPow2(data_size, 16);
  const auto res = m_push_constant_buffer->Map(m_uniform_buffer_alignment, bind_size);
  std::memcpy(res.pointer, data, data_size);
  m_push_constant_buffer->Unmap(bind_size);
  s_stats.buffer_streamed += data_size;
  glBindBufferRange(GL_UNIFORM_BUFFER, 1, m_push_constant_buffer->GetGLBufferId(), res.buffer_offset, bind_size);
}

void* OpenGLDevice::MapUniformBuffer(u32 size)
{
  const auto res = m_uniform_buffer->Map(m_uniform_buffer_alignment, Common::AlignUpPow2(size, 16));
  return res.pointer;
}

void OpenGLDevice::UnmapUniformBuffer(u32 size)
{
  // Same as push constants, the bound range has to cover the padded std140 block.
  const u32 bind_size = Common::AlignUpPow2(size, 16);
  const u32 pos = m_uniform_buffer->Unmap(bind_size);
  s_stats.buffer_streamed += size;
  glBindBufferRange(GL_UNIFORM_BUFFER, 0, m_uniform_buffer->GetGLBufferId(), pos, bind_size);
}

void OpenGLDevice::SetRenderTargets(GPUTexture* const* rts, u32 num_rts, GPUTexture* ds,
                                    GPUPipeline::RenderPassFlag feedback_loop)
{
  const bool bind_images = (feedback_loop & GPUPipeline::BindRenderTargetsAsImages) != 0;
  DebugAssert(!bind_images || (m_features.compute_shaders && !ds));
  bool changed = (m_num_current_render_targets != num_rts || m_current_depth_target != ds ||
                  m_bind_render_targets_as_images != bind_images);
  if (m_bind_render_targets_as_images && !bind_images)
  {
    for (u32 i = 0; i < m_num_current_render_targets; i++)
      glBindImageTexture(i, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
  }
  if (bind_images)
  {
    for (u32 i = 0; i < num_rts; i++)
    {
      auto* tex = static_cast<OpenGLTexture*>(rts[i]);
      CommitClear(tex);
      if (!m_bind_render_targets_as_images || i >= m_num_current_render_targets || m_current_render_targets[i] != tex)
      {
        DebugAssert(tex->HasFlag(GPUTexture::Flags::AllowBindAsImage));
        glBindImageTexture(i, tex->GetGLId(), 0, GL_FALSE, 0, GL_READ_WRITE,
                           OpenGLTexture::GetImageFormat(tex->GetFormat()));
      }
    }
    if (m_bind_render_targets_as_images)
    {
      for (u32 i = num_rts; i < m_num_current_render_targets; i++)
        glBindImageTexture(i, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
    }
  }
  m_bind_render_targets_as_images = bind_images;
  bool needs_ds_clear = (ds && ds->IsClearedOrInvalidated());
  bool needs_rt_clear = false;

  m_current_depth_target = static_cast<OpenGLTexture*>(ds);
  for (u32 i = 0; i < num_rts; i++)
  {
    OpenGLTexture* const dt = static_cast<OpenGLTexture*>(rts[i]);
    changed |= m_current_render_targets[i] != dt;
    m_current_render_targets[i] = dt;
    needs_rt_clear |= dt->IsClearedOrInvalidated();
  }
  for (u32 i = num_rts; i < m_num_current_render_targets; i++)
    m_current_render_targets[i] = nullptr;
  m_num_current_render_targets = Truncate8(num_rts);
  if (changed)
  {
    GLuint fbo = 0;
    if (!bind_images && (m_num_current_render_targets > 0 || m_current_depth_target))
    {
      if ((fbo = m_framebuffer_manager.Lookup(rts, num_rts, ds, 0)) == 0)
      {
        ERROR_LOG("Failed to get FBO for {} render targets", num_rts);
        m_current_fbo = 0;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        std::memset(m_current_render_targets.data(), 0, sizeof(m_current_render_targets));
        m_num_current_render_targets = 0;
        m_current_depth_target = nullptr;
        return;
      }
    }

    s_stats.num_render_passes++;
    m_current_fbo = fbo;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);

    // Desktop GL only encodes writes to sRGB targets when it is enabled, GLES always does.
    if (!m_gl_context->IsGLES())
    {
      bool srgb = false;
      for (u32 i = 0; !bind_images && i < num_rts; i++)
        srgb |= (rts[i]->GetFormat() == GPUTextureFormat::SRGBA8);
      if (m_framebuffer_srgb != srgb)
      {
        m_framebuffer_srgb = srgb;
        srgb ? glEnable(GL_FRAMEBUFFER_SRGB) : glDisable(GL_FRAMEBUFFER_SRGB);
      }
    }
  }

  if (needs_rt_clear && !bind_images)
  {
    for (u32 i = 0; i < num_rts; i++)
    {
      OpenGLTexture* const dt = static_cast<OpenGLTexture*>(rts[i]);
      if (dt->IsClearedOrInvalidated())
        CommitRTClearInFB(dt, i);
    }
  }

  if (needs_ds_clear)
    CommitDSClearInFB(static_cast<OpenGLTexture*>(ds));
}

void OpenGLDevice::SetTextureSampler(u32 slot, GPUTexture* texture, GPUSampler* sampler)
{
  DebugAssert(slot < MAX_TEXTURE_SAMPLERS);
  auto& sslot = m_last_samplers[slot];

  OpenGLTexture* T = static_cast<OpenGLTexture*>(texture);
  GLuint Tid;
  if (T)
  {
    Tid = T->GetGLId();
    CommitClear(T);
  }
  else
  {
    Tid = 0;
  }

  if (sslot.first != Tid)
  {
    sslot.first = Tid;

    SetActiveTexture(slot);
    glBindTexture(T ? T->GetGLTarget() : GL_TEXTURE_2D, T ? T->GetGLId() : 0);
  }

  const GLuint Sid = sampler ? static_cast<const OpenGLSampler*>(sampler)->GetID() : 0;
  if (sslot.second != Sid)
  {
    sslot.second = Sid;
    glBindSampler(slot, Sid);
  }
}

void OpenGLDevice::SetTextureBuffer(GPUTextureBuffer* buffer)
{
  const OpenGLTextureBuffer* B = static_cast<const OpenGLTextureBuffer*>(buffer);
  if (!m_features.texture_buffers_emulated_with_ssbo)
  {
    const GLuint Tid = B ? B->GetTextureId() : 0;
    if (m_last_samplers[TEXTURE_BUFFER_SLOT].first != Tid)
    {
      m_last_samplers[TEXTURE_BUFFER_SLOT].first = Tid;
      SetActiveTexture(TEXTURE_BUFFER_SLOT);
      glBindTexture(GL_TEXTURE_BUFFER, Tid);
    }
  }
  else
  {
    const GLuint bid = B ? B->GetBuffer()->GetGLBufferId() : 0;
    if (m_last_ssbo == bid)
      return;

    m_last_ssbo = bid;
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bid);
  }
}

void OpenGLDevice::SetViewport(const GSVector4i rc)
{
  if (m_last_viewport.eq(rc))
    return;

  m_last_viewport = rc;
  UpdateViewport();
}

void OpenGLDevice::SetScissor(const GSVector4i rc)
{
  if (m_last_scissor.eq(rc))
    return;

  m_last_scissor = rc;
  UpdateScissor();
}

void OpenGLDevice::UpdateViewport()
{
  glViewport(m_last_viewport.left, m_last_viewport.top, m_last_viewport.width(), m_last_viewport.height());
}

void OpenGLDevice::UpdateScissor()
{
  glScissor(m_last_scissor.left, m_last_scissor.top, m_last_scissor.width(), m_last_scissor.height());
}

void OpenGLDevice::SetComputeOutputBuffer(GPUDownloadTexture* buffer)
{
  m_compute_output_buffer = static_cast<OpenGLDownloadTexture*>(buffer);
  DebugAssert(!buffer || buffer->IsShaderWritable());
  const GLuint id = m_compute_output_buffer ? m_compute_output_buffer->GetBufferId() : 0;
  if (m_last_ssbo != id)
  {
    m_last_ssbo = id;
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, id);
  }
}
