// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "core/core.h"
#include "core/core_private.h"
#include "core/gpu.h"
#include "core/gpu_backend.h"
#include "core/gpu_sw_rasterizer.h"
#include "core/gpu_types.h"
#include "core/settings.h"
#include "core/shader_cache_version.h"
#include "core/system_private.h"
#include "core/video_thread_commands.h"

#include "util/gpu_device.h"
#include "util/ini_settings_interface.h"
#include "util/postprocessing.h"
#include "util/window_info.h"

#include "common/error.h"
#include "common/types.h"
#include "common/xorshift_prng.h"

#include <gtest/gtest.h>

#include <cctype>
#include <cstring>
#include <new>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

// Compares the hardware renderer against the software renderer, by giving both the same commands. Only covers
// operations which should match exactly at any resolution scale, i.e. VRAM fills/uploads/copies, and flat or
// textured rectangles.

namespace {

// How the hardware renderer tests the mask bit, each of these takes a different path.
enum class MaskMode
{
  Depth,            // Mask bit is stored in the depth buffer.
  DepthMSAA,        // Same, but copies always use the shader.
  FramebufferFetch, // Shader reads the render target.
  ShaderBlend,      // Shader reads the render target with feedback loops or ROVs.
  PGXPDepth,        // Same, but the depth buffer is used for PGXP.
};

constexpr RenderAPI TEST_APIS[] = {
#ifdef _WIN32
  RenderAPI::D3D11,  RenderAPI::D3D12,
#endif
#ifdef __APPLE__
  RenderAPI::Metal,
#endif
#ifdef ENABLE_VULKAN
  RenderAPI::Vulkan,
#endif
#ifdef ENABLE_OPENGL
  RenderAPI::OpenGL,
#endif
};

class CommandList
{
public:
  const std::vector<std::vector<u32>>& GetCommands() const { return m_commands; }

  void SetDrawingArea(const GPUDrawingArea& area)
  {
    GPUBackendSetDrawingAreaCommand& cmd = Add<GPUBackendSetDrawingAreaCommand>(VideoThreadCommandType::SetDrawingArea);
    cmd.new_area = area;
    cmd.vram_height = VRAM_1MB_HEIGHT;
  }

  void Clear() { Add<VideoThreadCommand>(VideoThreadCommandType::ClearVRAM); }

  void Fill(u32 x, u32 y, u32 width, u32 height, u32 color)
  {
    GPUBackendFillVRAMCommand& cmd = Add<GPUBackendFillVRAMCommand>(VideoThreadCommandType::FillVRAM);
    cmd.x = static_cast<u16>(x);
    cmd.y = static_cast<u16>(y);
    cmd.width = static_cast<u16>(width);
    cmd.height = static_cast<u16>(height);
    cmd.color = color;
  }

  void Upload(u32 x, u32 y, u32 width, u32 height, bool set_mask, bool check_mask, XorShift128PlusPlus& rng)
  {
    GPUBackendUpdateVRAMCommand& cmd =
      Add<GPUBackendUpdateVRAMCommand>(VideoThreadCommandType::UpdateVRAM, width * height * sizeof(u16));
    cmd.x = static_cast<u16>(x);
    cmd.y = static_cast<u16>(y);
    cmd.width = static_cast<u16>(width);
    cmd.height = static_cast<u16>(height);
    cmd.set_mask_while_drawing = set_mask;
    cmd.check_mask_before_draw = check_mask;

    // Leave most pixels unmasked, so that masked operations still change something.
    for (u32 i = 0; i < width * height; i++)
    {
      const u64 value = rng.Next();
      cmd.data[i] = static_cast<u16>((value & 0x7FFF) | (((value >> 16) % 8 == 0) ? 0x8000 : 0));
    }
  }

  void Copy(u32 src_x, u32 src_y, u32 dst_x, u32 dst_y, u32 width, u32 height, bool set_mask, bool check_mask)
  {
    GPUBackendCopyVRAMCommand& cmd = Add<GPUBackendCopyVRAMCommand>(VideoThreadCommandType::CopyVRAM);
    cmd.src_x = static_cast<u16>(src_x);
    cmd.src_y = static_cast<u16>(src_y);
    cmd.dst_x = static_cast<u16>(dst_x);
    cmd.dst_y = static_cast<u16>(dst_y);
    cmd.width = static_cast<u16>(width);
    cmd.height = static_cast<u16>(height);
    cmd.set_mask_while_drawing = set_mask;
    cmd.check_mask_before_draw = check_mask;
  }

  void Rectangle(s32 x, s32 y, u32 width, u32 height, u32 color, bool set_mask, bool check_mask)
  {
    GPUBackendDrawRectangleCommand& cmd = Add<GPUBackendDrawRectangleCommand>(VideoThreadCommandType::DrawRectangle);
    cmd.x = x;
    cmd.y = y;
    cmd.width = static_cast<u16>(width);
    cmd.height = static_cast<u16>(height);
    cmd.color = color;
    cmd.set_mask_while_drawing = set_mask;
    cmd.check_mask_before_draw = check_mask;
  }

  void UpdateCLUT(GPUTexturePaletteReg palette, bool clut_is_8bit)
  {
    GPUBackendUpdateCLUTCommand& cmd = Add<GPUBackendUpdateCLUTCommand>(VideoThreadCommandType::UpdateCLUT);
    cmd.reg = palette;
    cmd.clut_is_8bit = clut_is_8bit;
  }

  void TexturedRectangle(s32 x, s32 y, u32 width, u32 height, u16 texcoord, GPUDrawModeReg draw_mode,
                         GPUTexturePaletteReg palette)
  {
    GPUBackendDrawRectangleCommand& cmd = Add<GPUBackendDrawRectangleCommand>(VideoThreadCommandType::DrawRectangle);
    cmd.x = x;
    cmd.y = y;
    cmd.width = static_cast<u16>(width);
    cmd.height = static_cast<u16>(height);
    cmd.texcoord = texcoord;
    cmd.texture_enable = true;
    cmd.raw_texture_enable = true;
    cmd.draw_mode = draw_mode;
    cmd.palette = palette;
    cmd.window = {{0xFF, 0xFF, 0x00, 0x00}};
  }

  void TexturedTriangle(const std::array<GPUBackendDrawPolygonCommand::Vertex, 3>& vertices, GPUDrawModeReg draw_mode)
  {
    GPUBackendDrawPolygonCommand& cmd =
      Add<GPUBackendDrawPolygonCommand>(VideoThreadCommandType::DrawPolygon, sizeof(vertices));
    cmd.num_vertices = 3;
    cmd.texture_enable = true;
    cmd.raw_texture_enable = true;
    cmd.draw_mode = draw_mode;
    cmd.window = {{0xFF, 0xFF, 0x00, 0x00}};
    for (size_t i = 0; i < vertices.size(); i++)
      cmd.vertices[i] = vertices[i];
  }

  void TexturedQuad(s32 x, s32 y, u32 width, u32 height, u32 u, u32 v, GPUDrawModeReg draw_mode)
  {
    GPUBackendDrawPolygonCommand& cmd = Add<GPUBackendDrawPolygonCommand>(
      VideoThreadCommandType::DrawPolygon, sizeof(GPUBackendDrawPolygonCommand::Vertex) * 4);
    cmd.texture_enable = true;
    cmd.raw_texture_enable = true;
    cmd.quad_polygon = true;
    cmd.num_vertices = 4;
    cmd.draw_mode = draw_mode;
    cmd.window = {{0xFF, 0xFF, 0x00, 0x00}};
    for (u32 i = 0; i < 4; i++)
    {
      const u32 offset_x = (i & 1) ? width : 0;
      const u32 offset_y = (i & 2) ? height : 0;
      cmd.vertices[i].x = x + static_cast<s32>(offset_x);
      cmd.vertices[i].y = y + static_cast<s32>(offset_y);
      cmd.vertices[i].u = static_cast<u8>(u + offset_x);
      cmd.vertices[i].v = static_cast<u8>(v + offset_y);
    }
  }

private:
  template<typename T>
  T& Add(VideoThreadCommandType type, u32 extra_size = 0)
  {
    std::vector<u32>& storage = m_commands.emplace_back((sizeof(T) + extra_size + sizeof(u32) - 1) / sizeof(u32));
    T* const cmd = new (storage.data()) T{};
    cmd->size = static_cast<u32>(storage.size() * sizeof(u32));
    cmd->type = type;
    return *cmd;
  }

  std::vector<std::vector<u32>> m_commands;
};

class GPUHWTestBase
{
protected:
  ~GPUHWTestBase() { DestroyBackends(); }

  /// Creates a device and both renderers. If it can't be done on this system, returns the reason.
  std::string CreateBackends(RenderAPI api, MaskMode mode, u8 resolution_scale)
  {
    m_old_settings = g_gpu_settings;
    m_old_drawing_area = GPU_SW_Rasterizer::g_drawing_area;

    // There isn't a base settings layer in tests, this stops the backend from looking there.
    m_game_settings.SetBoolValue(PostProcessing::Config::INTERNAL_CHAIN_SECTION_NAME, "Enabled", false);
    SetGameSettingsLayer(&m_game_settings);

    g_gpu_settings = GPUSettings();
    g_gpu_settings.gpu_resolution_scale = resolution_scale;
    g_gpu_settings.gpu_multisamples = (mode == MaskMode::DepthMSAA) ? 4 : 1;
    g_gpu_settings.gpu_dithering_mode =
      (mode == MaskMode::ShaderBlend) ? GPUDitheringMode::UnscaledShaderBlend : GPUDitheringMode::Unscaled;
    g_gpu_settings.gpu_pgxp_enable = (mode == MaskMode::PGXPDepth);
    g_gpu_settings.gpu_pgxp_depth_buffer = (mode == MaskMode::PGXPDepth);

    // Framebuffer fetch takes priority over everything else.
    GPUDevice::CreateFlags create_flags = GPUDevice::CreateFlags::DisableShaderCache;
    if (mode != MaskMode::FramebufferFetch)
      create_flags |= GPUDevice::CreateFlags::DisableFramebufferFetch;

    Error error;
    g_gpu_device = GPUDevice::CreateDeviceForAPI(api);
    if (!g_gpu_device || !g_gpu_device->Create({}, create_flags, SHADER_CACHE_VERSION, WindowInfo(),
                                               GPUVSyncMode::Disabled, nullptr, std::nullopt, &error))
    {
      return "No usable device: " + error.GetDescription();
    }

    const GPUDevice::Features features = g_gpu_device->GetFeatures();
    if (mode == MaskMode::FramebufferFetch && !features.framebuffer_fetch)
      return "Framebuffer fetch is not supported.";
    if ((mode == MaskMode::ShaderBlend || mode == MaskMode::PGXPDepth) && !features.feedback_loops &&
        !features.raster_order_views)
    {
      return "Neither feedback loops nor raster order views are supported.";
    }
    if (g_gpu_device->GetMaxMultisamples() < g_gpu_settings.gpu_multisamples)
      return "MSAA is not supported.";

    m_sw_backend = GPUBackend::CreateSoftwareBackend(false);
    m_hw_backend = GPUBackend::CreateHardwareBackend(false);
    for (GPUBackend* const backend : {m_sw_backend.get(), m_hw_backend.get()})
    {
      if (!backend->Initialize(false, &error))
        ADD_FAILURE() << "Failed to initialize backend: " << error.GetDescription();
    }

    return {};
  }

  void DestroyBackends()
  {
    if (!m_old_settings.has_value())
      return;

    m_hw_backend.reset();
    m_sw_backend.reset();
    if (g_gpu_device)
    {
      g_gpu_device->Destroy();
      g_gpu_device.reset();
    }

    SetGameSettingsLayer(nullptr);
    g_gpu_settings = m_old_settings.value();
    GPU_SW_Rasterizer::g_drawing_area = m_old_drawing_area;
    m_old_settings.reset();
  }

  static void SetGameSettingsLayer(SettingsInterface* si)
  {
    std::unique_lock lock = Core::GetSettingsLock();
    Core::SetGameSettingsLayer(si, lock);
  }

  static void RunCommands(GPUBackend* backend, const CommandList& commands)
  {
    for (const std::vector<u32>& cmd : commands.GetCommands())
      backend->HandleCommand(reinterpret_cast<const VideoThreadCommand*>(cmd.data()));
  }

  /// Runs the commands on both renderers, after filling VRAM with noise, and compares the result.
  void RunAndCompare(const CommandList& commands, XorShift128PlusPlus& rng)
  {
    static constexpr u32 VRAM_PIXELS = VRAM_WIDTH * VRAM_1MB_HEIGHT;

    CommandList setup;
    setup.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
    setup.Upload(0, 0, VRAM_WIDTH, VRAM_1MB_HEIGHT, false, false, rng);

    RunCommands(m_sw_backend.get(), setup);
    RunCommands(m_sw_backend.get(), commands);
    const std::vector<u16> expected(g_vram, g_vram + VRAM_PIXELS);

    // Both use the same buffer, so make sure the result can only have come from the readback.
    std::memset(g_vram, 0, VRAM_PIXELS * sizeof(u16));
    RunCommands(m_hw_backend.get(), setup);
    RunCommands(m_hw_backend.get(), commands);

    GPUBackendReadVRAMCommand read_cmd = {};
    read_cmd.type = VideoThreadCommandType::ReadVRAM;
    read_cmd.width = VRAM_WIDTH;
    read_cmd.height = VRAM_1MB_HEIGHT;
    m_hw_backend->HandleCommand(&read_cmd);

    u32 num_mismatches = 0;
    for (u32 i = 0; i < VRAM_PIXELS; i++)
    {
      if (g_vram[i] == expected[i])
        continue;

      if ((num_mismatches++) < 4)
      {
        ADD_FAILURE() << "Mismatch at " << (i % VRAM_WIDTH) << "," << (i / VRAM_WIDTH) << ": expected 0x" << std::hex
                      << expected[i] << ", got 0x" << g_vram[i];
      }
    }

    EXPECT_EQ(num_mismatches, 0u);
  }

  /// Adds random operations. Unmasked copies can be left out, see DISABLED_UnmaskedCopyUpdatesDepth.
  static void AddRandomCommands(CommandList& commands, u32 count, bool unmasked_copies, XorShift128PlusPlus& rng)
  {
    for (u32 i = 0; i < count; i++)
    {
      const u32 x = rng.NextRange<u32>(0, VRAM_WIDTH);
      const u32 y = rng.NextRange<u32>(0, VRAM_1MB_HEIGHT);
      const u32 width = rng.NextRange<u32>(1, (rng.NextRange<u32>(0, 4) == 0) ? (VRAM_WIDTH + 1) : 301);
      const u32 height = rng.NextRange<u32>(1, 65);
      const u32 color = static_cast<u32>(rng.Next()) & 0xFFFFFFu;
      const bool set_mask = (rng.NextRange<u32>(0, 3) == 0);
      const bool check_mask = (rng.NextRange<u32>(0, 2) == 0);

      switch (rng.NextRange<u32>(0, 6))
      {
        case 0:
          commands.Fill(x & ~15u, y, (width + 15) & ~15u, height, color);
          break;

        case 1:
          commands.Upload(x, y, width, height, set_mask, check_mask, rng);
          break;

        case 2:
          commands.Rectangle(static_cast<s32>(x), static_cast<s32>(y), width, height, color, set_mask, check_mask);
          break;

        default:
        {
          // Mostly overlapping, since that's where it gets interesting.
          const u32 dst_x = (x + rng.NextRange<u32>(VRAM_WIDTH - 150, VRAM_WIDTH + 151)) % VRAM_WIDTH;
          const u32 dst_y = (rng.NextRange<u32>(0, 2) == 0) ?
                              y :
                              ((y + rng.NextRange<u32>(VRAM_1MB_HEIGHT - 8, VRAM_1MB_HEIGHT + 9)) % VRAM_1MB_HEIGHT);
          commands.Copy(x, y, dst_x, dst_y, width, height, set_mask, check_mask || !unmasked_copies);
        }
        break;
      }
    }
  }

  INISettingsInterface m_game_settings;
  std::optional<GPUSettings> m_old_settings;
  GPUDrawingArea m_old_drawing_area = {};
  Common::unique_aligned_ptr<GPUBackend> m_sw_backend;
  Common::unique_aligned_ptr<GPUBackend> m_hw_backend;
};

class GPUHW : public GPUHWTestBase, public ::testing::TestWithParam<std::tuple<RenderAPI, MaskMode, u8>>
{
protected:
  void SetUp() override
  {
    const auto [api, mode, resolution_scale] = GetParam();
    if (const std::string reason = CreateBackends(api, mode, resolution_scale); !reason.empty())
      GTEST_SKIP() << reason;
  }

  void TearDown() override { DestroyBackends(); }
};

class GPUHWDepth : public GPUHWTestBase, public ::testing::TestWithParam<RenderAPI>
{
protected:
  void SetUp() override
  {
    if (const std::string reason = CreateBackends(GetParam(), MaskMode::Depth, 1); !reason.empty())
      GTEST_SKIP() << reason;
  }

  void TearDown() override { DestroyBackends(); }
};

constexpr u16 GetTexcoord(u32 u, u32 v)
{
  return static_cast<u16>(u | (v << 8));
}

std::string GetAPIName(RenderAPI api)
{
  std::string name = GPUDevice::RenderAPIToString(api);
  std::erase_if(name, [](char ch) { return !std::isalnum(static_cast<unsigned char>(ch)); });
  return name;
}

std::string GetTestName(const ::testing::TestParamInfo<GPUHW::ParamType>& info)
{
  static constexpr const char* mode_names[] = {"Depth", "DepthMSAA", "FramebufferFetch", "ShaderBlend", "PGXPDepth"};
  return GetAPIName(std::get<0>(info.param)) + "_" + mode_names[static_cast<size_t>(std::get<1>(info.param))] + "_" +
         std::to_string(std::get<2>(info.param)) + "x";
}

} // namespace

TEST_P(GPUHW, CopyVRAM)
{
  struct TestCase
  {
    u32 src_x, src_y, dst_x, dst_y, width, height;
  };
  static constexpr TestCase test_cases[] = {
    {10, 10, 300, 200, 67, 9},    // separate
    {20, 50, 31, 50, 67, 5},      // to the right, overlapping in the same rows
    {31, 60, 20, 60, 300, 5},     // to the left, overlapping in the same rows
    {10, 70, 11, 70, 319, 4},     // to the right, wider than a piece
    {10, 80, 74, 80, 600, 4},     // by half a piece
    {10, 90, 75, 90, 600, 4},     // by more than half a piece
    {10, 100, 137, 100, 600, 4},  // by one pixel less than a piece
    {10, 110, 138, 110, 600, 4},  // by a whole piece
    {10, 120, 210, 120, 700, 4},  // by more than a piece
    {900, 130, 920, 130, 300, 3}, // wrapping around horizontally
    {17, 140, 17, 141, 300, 20},  // straight down
    {17, 171, 17, 170, 300, 20},  // straight up
    {17, 200, 20, 203, 300, 20},  // down and to the right
    {20, 233, 17, 230, 300, 20},  // up and to the left
    {100, 511, 100, 0, 64, 3},    // down, wrapping around vertically
    {1000, 505, 10, 508, 200, 9}, // down, wrapping around both ways
    {0, 1, 0, 0, 1024, 512},      // all of VRAM, up by a row
  };

  XorShift128PlusPlus rng(0x1234);
  for (const TestCase& tc : test_cases)
  {
    for (const bool set_mask : {false, true})
    {
      for (const bool check_mask : {false, true})
      {
        SCOPED_TRACE(::testing::Message()
                     << tc.width << "x" << tc.height << " from " << tc.src_x << "," << tc.src_y << " to " << tc.dst_x
                     << "," << tc.dst_y << ", set mask " << set_mask << ", check mask " << check_mask);
        CommandList commands;
        commands.Copy(tc.src_x, tc.src_y, tc.dst_x, tc.dst_y, tc.width, tc.height, set_mask, check_mask);
        RunAndCompare(commands, rng);
      }
    }
  }
}

TEST_P(GPUHW, RandomOperations)
{
  static constexpr u32 NUM_LISTS = 12;
  static constexpr u32 COMMANDS_PER_LIST = 20;

  const bool unmasked_copies = (std::get<1>(GetParam()) != MaskMode::Depth);
  XorShift128PlusPlus rng(0x5678);
  for (u32 i = 0; i < NUM_LISTS; i++)
  {
    SCOPED_TRACE(::testing::Message() << "List " << i);
    CommandList commands;
    AddRandomCommands(commands, COMMANDS_PER_LIST, unmasked_copies, rng);
    RunAndCompare(commands, rng);
  }
}

TEST_P(GPUHW, TexturedRectangles)
{
  static constexpr u32 NUM_RECTANGLES = 40;

  // Texture page is at 0,0 with the palette below it, nothing draws over them.
  GPUTexturePaletteReg palette = {};
  palette.y = 500;

  XorShift128PlusPlus rng(0x2468);
  for (const GPUTextureMode texture_mode :
       {GPUTextureMode::Palette4Bit, GPUTextureMode::Palette8Bit, GPUTextureMode::Direct16Bit})
  {
    for (const bool flip_x : {false, true})
    {
      for (const bool flip_y : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << "Texture mode " << static_cast<u32>(texture_mode) << ", flip x " << flip_x
                                          << ", flip y " << flip_y);
        GPUDrawModeReg draw_mode = {};
        draw_mode.texture_mode = texture_mode;
        draw_mode.texture_x_flip = flip_x;
        draw_mode.texture_y_flip = flip_y;

        CommandList commands;
        if (draw_mode.IsUsingPalette())
          commands.UpdateCLUT(palette, texture_mode == GPUTextureMode::Palette8Bit);

        // Some of these are larger than the texture page, or go past the end of it, so the texture repeats.
        for (u32 i = 0; i < NUM_RECTANGLES; i++)
        {
          const s32 x = rng.NextRange<s32>(256, 700);
          const s32 y = rng.NextRange<s32>(0, 200);
          const u32 width = rng.NextRange<u32>(1, 301);
          const u32 height = rng.NextRange<u32>(1, 301);
          commands.TexturedRectangle(x, y, width, height, static_cast<u16>(rng.Next()), draw_mode, palette);
        }
        RunAndCompare(commands, rng);
      }
    }
  }
}

// Ore no Ryouri scales the framebuffer by drawing it over itself, a row at a time. The first three rectangles don't
// read the row between them, but the last one does, after it has been drawn to.
TEST_P(GPUHW, ReadDrawnRowBetweenPreviousReads)
{
  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.TexturedRectangle(64, 238, 128, 1, GetTexcoord(64, 238), draw_mode, {});
  commands.TexturedRectangle(64, 235, 128, 1, GetTexcoord(64, 236), draw_mode, {});
  commands.TexturedRectangle(64, 234, 128, 1, GetTexcoord(64, 234), draw_mode, {});
  commands.TexturedRectangle(64, 233, 128, 1, GetTexcoord(64, 235), draw_mode, {});

  XorShift128PlusPlus rng(0x1357);
  RunAndCompare(commands, rng);
}

// Reads which don't fit in the texture cache have to see the previous draw, even if the texture page doesn't change.
// Castlevania SOTN draws the glow around the moon like this.
TEST_P(GPUHW, LargeRecursiveReads)
{
  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  for (u32 i = 0; i < 4; i++)
    commands.TexturedRectangle(48 + (i * 48), 64, 48, 48, GetTexcoord(i * 48, 64), draw_mode, {});

  XorShift128PlusPlus rng(0x3579);
  RunAndCompare(commands, rng);
}

// Smaller reads can use what's in the texture cache, but not after it has been overwritten by something else.
TEST_P(GPUHW, SmallReadAfterFill)
{
  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.Rectangle(64, 64, 16, 16, 0x0000FF, false, false);
  commands.TexturedRectangle(128, 64, 16, 16, GetTexcoord(64, 64), draw_mode, {});
  commands.Fill(64, 64, 16, 16, 0x00FF00);
  commands.TexturedRectangle(160, 64, 16, 16, GetTexcoord(64, 64), draw_mode, {});

  XorShift128PlusPlus rng(0x468A);
  RunAndCompare(commands, rng);
}

// Resetting while the mask bit is being set shouldn't affect later draws. R4 shows 0x8000 as stripes around its FMVs.
TEST_P(GPUHW, ClearVRAMResetsSetMask)
{
  CommandList commands;
  commands.Rectangle(0, 0, 64, 64, 0x123456, true, false);
  commands.Clear();
  commands.Rectangle(0, 0, 480, 240, 0, false, false);

  XorShift128PlusPlus rng(0x2468);
  RunAndCompare(commands, rng);
}

// Mask bits from after the state was saved shouldn't affect masked draws after loading it, i.e. rewind and runahead.
TEST_P(GPUHW, LoadMemoryStateRestoresMask)
{
  for (const bool masked : {false, true})
  {
    SCOPED_TRACE(::testing::Message() << "Masked in state " << masked);

    std::vector<u8> state_data(1024 * 1024);
    System::MemorySaveState mss = {};
    mss.gpu_state_data = state_data;
    Error error;
    mss.vram_texture = g_gpu_device->FetchTexture(
      VRAM_WIDTH * m_hw_backend->GetResolutionScale(), VRAM_1MB_HEIGHT * m_hw_backend->GetResolutionScale(), 1, 1,
      g_gpu_settings.gpu_multisamples,
      (g_gpu_settings.gpu_multisamples > 1) ? GPUTexture::Type::RenderTarget : GPUTexture::Type::Texture,
      GPUTextureFormat::RGBA8, GPUTexture::Flags::None, nullptr, 0, &error);
    ASSERT_TRUE(mss.vram_texture) << error.GetDescription();

    CommandList commands;
    commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
    commands.Rectangle(64, 200, 32, 8, 0x0000FF, masked, false);
    RunCommands(m_hw_backend.get(), commands);

    GPUBackendDoMemoryStateCommand state_cmd = {};
    state_cmd.type = VideoThreadCommandType::SaveMemoryState;
    state_cmd.memory_save_state = &mss;
    m_hw_backend->HandleCommand(&state_cmd);

    CommandList overwrite_commands;
    overwrite_commands.Rectangle(64, 200, 32, 8, 0x00FF00, !masked, false);
    RunCommands(m_hw_backend.get(), overwrite_commands);
    m_hw_backend->FlushRender();

    state_cmd.type = VideoThreadCommandType::LoadMemoryState;
    m_hw_backend->HandleCommand(&state_cmd);

    CommandList masked_commands;
    masked_commands.Rectangle(64, 200, 32, 8, 0xFF0000, false, true);
    RunCommands(m_hw_backend.get(), masked_commands);

    GPUBackendReadVRAMCommand read_cmd = {};
    read_cmd.type = VideoThreadCommandType::ReadVRAM;
    read_cmd.width = VRAM_WIDTH;
    read_cmd.height = VRAM_1MB_HEIGHT;
    m_hw_backend->HandleCommand(&read_cmd);
    EXPECT_EQ(g_vram[200 * VRAM_WIDTH + 64], masked ? 0x801F : 0x7C00);
  }
}

INSTANTIATE_TEST_SUITE_P(, GPUHW,
                         ::testing::Combine(::testing::ValuesIn(TEST_APIS),
                                            ::testing::Values(MaskMode::Depth, MaskMode::DepthMSAA,
                                                              MaskMode::FramebufferFetch, MaskMode::ShaderBlend,
                                                              MaskMode::PGXPDepth),
                                            ::testing::Values(u8(1), u8(3))),
                         GetTestName);

// Every masked operation needs a new depth value, and there's only 16 bits of them. Rectangles are the fastest way to
// use most of them up. A copy going down by one row is split into rows, so it goes past the end.
TEST_P(GPUHWDepth, MaskedCopiesExhaustDepth)
{
  CommandList commands;
  for (u32 i = 0; i < 65200; i++)
    commands.Rectangle(1000, 500, 1, 1, i, false, true);
  commands.Copy(0, 0, 0, 1, 4, 511, false, true);
  commands.Copy(100, 0, 300, 0, 64, 32, true, true);
  commands.Copy(200, 0, 300, 0, 64, 32, false, true);

  XorShift128PlusPlus rng(0x9ABC);
  RunAndCompare(commands, rng);
}

// Same for uploads. There's no draws after the rectangles, so only the uploads can notice that it has run out.
TEST_P(GPUHWDepth, MaskedUploadsExhaustDepth)
{
  XorShift128PlusPlus rng(0xBCDE);
  CommandList commands;
  for (u32 i = 0; i < 65200; i++)
    commands.Rectangle(1000, 500, 1, 1, i, false, true);
  for (u32 i = 0; i < 1000; i++)
    commands.Upload(rng.NextRange<u32>(0, 64), rng.NextRange<u32>(0, 64), 16, 16, false, true, rng);

  RunAndCompare(commands, rng);
}

// Starting a render pass for each copy is very slow on mobile GPUs. Dino Crisis 2 does this when opening the menu.
TEST_P(GPUHWDepth, OverlappingCopiesDoNotStartRenderPasses)
{
  static constexpr u32 NUM_COPIES = 50;

  CommandList commands;
  for (u32 i = 0; i < NUM_COPIES; i++)
    commands.Copy(0, 100, 1 + (i % 8), 100, 319 - (i % 8), 1, false, false);

  const u32 old_render_passes = GPUDevice::GetStatistics().num_render_passes;
  RunCommands(m_hw_backend.get(), commands);
  EXPECT_LE(GPUDevice::GetStatistics().num_render_passes - old_render_passes, 1u);
}

// Each rectangle reads a row which hasn't been drawn to, so VRAM only has to be copied for the first few.
TEST_P(GPUHWDepth, ReadingUndrawnRowsDoesNotCopyVRAM)
{
  static constexpr u32 NUM_ROWS = 100;

  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  for (u32 i = 0; i < NUM_ROWS; i++)
  {
    const u32 src_y = 238 - (i * 2);
    commands.TexturedRectangle(64, static_cast<s32>(src_y - (i % 2)), 128, 1, GetTexcoord(64, src_y), draw_mode, {});
  }

  const u32 old_copies = GPUDevice::GetStatistics().num_copies;
  RunCommands(m_hw_backend.get(), commands);
  EXPECT_LE(GPUDevice::GetStatistics().num_copies - old_copies, 4u);

  XorShift128PlusPlus rng(0x3579);
  RunAndCompare(commands, rng);
}

// Each rectangle reads what the previous one drew, but it all fits in the texture cache, so the GPU wouldn't see it.
// Copying VRAM for every polygon is very slow on mobile GPUs. Crash Team Racing does this with distant effects.
TEST_P(GPUHWDepth, SmallRecursiveReadsDoNotCopyVRAM)
{
  static constexpr u32 NUM_RECTANGLES = 100;

  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  for (u32 i = 0; i < NUM_RECTANGLES; i++)
  {
    const u32 x = 64 + (i % 12);
    const u32 y = 64 + (i % 5);
    commands.TexturedRectangle(static_cast<s32>(x + 1), static_cast<s32>(y), 2, 2, GetTexcoord(x, y), draw_mode, {});
  }

  const u32 old_copies = GPUDevice::GetStatistics().num_copies;
  RunCommands(m_hw_backend.get(), commands);
  EXPECT_LE(GPUDevice::GetStatistics().num_copies - old_copies, 4u);
}

// Same as above, but the off-screen vertices have a U of 255, so the UV range is much larger than what is drawn. Crash
// Team Racing does this when the effects are at the left of the screen.
TEST_P(GPUHWDepth, SmallRecursivePolygonsWithLargeUVRangeDoNotCopyVRAM)
{
  static constexpr u32 NUM_POLYGONS = 100;

  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  for (u32 i = 0; i < NUM_POLYGONS; i++)
  {
    const s32 x = 4 + static_cast<s32>(i % 6);
    const s32 y = 64 + static_cast<s32>(i % 5);
    std::array<GPUBackendDrawPolygonCommand::Vertex, 3> vertices = {};
    vertices[0].x = -3;
    vertices[0].y = y;
    vertices[0].texcoord = GetTexcoord(255, y);
    vertices[1].x = x;
    vertices[1].y = y;
    vertices[1].texcoord = GetTexcoord(x, y);
    vertices[2].x = x;
    vertices[2].y = y + 8;
    vertices[2].texcoord = GetTexcoord(x, y + 8);
    commands.TexturedTriangle(vertices, draw_mode);
  }

  const u32 old_copies = GPUDevice::GetStatistics().num_copies;
  RunCommands(m_hw_backend.get(), commands);
  EXPECT_LE(GPUDevice::GetStatistics().num_copies - old_copies, 4u);
}

// The second textured rectangle can't use the texture cache, while the first is still waiting to be drawn.
TEST_P(GPUHWDepth, ReadDrawnRowAfterTextureCacheBatch)
{
  g_gpu_settings.gpu_texture_cache = true;
  m_hw_backend.reset();
  m_hw_backend = GPUBackend::CreateHardwareBackend(false);
  Error error;
  ASSERT_TRUE(m_hw_backend->Initialize(false, &error)) << error.GetDescription();

  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.Rectangle(64, 235, 128, 1, 0x123456, false, false);
  commands.TexturedRectangle(512, 10, 128, 1, GetTexcoord(64, 10), draw_mode, {});
  commands.TexturedRectangle(512, 20, 128, 1, GetTexcoord(64, 235), draw_mode, {});

  XorShift128PlusPlus rng(0x579B);
  RunAndCompare(commands, rng);
}

// UV limits are only needed for nearest filtering when PGXP is on, even if the other filter always needs them.
TEST_P(GPUHWDepth, DisablePGXPWithDifferentSpriteFilter)
{
  g_gpu_settings.gpu_texture_filter = GPUTextureFilter::Bilinear;
  g_gpu_settings.gpu_sprite_texture_filter = GPUTextureFilter::Nearest;
  g_gpu_settings.gpu_pgxp_enable = true;
  m_hw_backend.reset();
  m_hw_backend = GPUBackend::CreateHardwareBackend(false);
  Error error;
  ASSERT_TRUE(m_hw_backend->Initialize(false, &error)) << error.GetDescription();

  const GPUSettings old_settings = g_gpu_settings;
  g_gpu_settings.gpu_pgxp_enable = false;
  ASSERT_TRUE(m_hw_backend->UpdateSettings(old_settings, &error)) << error.GetDescription();

  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList commands;
  commands.TexturedRectangle(512, 10, 128, 64, GetTexcoord(64, 10), draw_mode, {});

  XorShift128PlusPlus rng(0x68AC);
  RunAndCompare(commands, rng);
}

// Changing settings shouldn't lose track of the texture page having been drawn to.
TEST_P(GPUHWDepth, ReadDrawnRowAfterSettingsChange)
{
  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  // The first quad doesn't read the drawn rows, so VRAM still has to be copied for the second one.
  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  commands.TexturedRectangle(512, 300, 16, 16, GetTexcoord(0, 0), draw_mode, {});
  commands.Rectangle(64, 200, 64, 16, 0x123456, false, false);
  commands.TexturedQuad(512, 10, 32, 16, 64, 10, draw_mode);
  RunCommands(m_hw_backend.get(), commands);

  const GPUSettings old_settings = g_gpu_settings;
  g_gpu_settings.display_show_gpu_stats = !old_settings.display_show_gpu_stats;
  Error error;
  ASSERT_TRUE(m_hw_backend->UpdateSettings(old_settings, &error)) << error.GetDescription();

  CommandList quad_commands;
  quad_commands.TexturedQuad(512, 80, 32, 16, 64, 200, draw_mode);
  RunCommands(m_hw_backend.get(), quad_commands);

  GPUBackendReadVRAMCommand read_cmd = {};
  read_cmd.type = VideoThreadCommandType::ReadVRAM;
  read_cmd.width = VRAM_WIDTH;
  read_cmd.height = VRAM_1MB_HEIGHT;
  m_hw_backend->HandleCommand(&read_cmd);

  const u16 expected = g_vram[200 * VRAM_WIDTH + 64];
  EXPECT_NE(expected, 0);
  EXPECT_EQ(g_vram[80 * VRAM_WIDTH + 512], expected);
  EXPECT_EQ(g_vram[95 * VRAM_WIDTH + 543], expected);
}

// Software renderer needs the current palette when it's enabled, even if other settings were changed beforehand.
TEST_P(GPUHWDepth, EnableSoftwareReadbacksReloadsCLUT)
{
  GPUTexturePaletteReg palette = {};
  palette.y = 500;
  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Palette4Bit;

  XorShift128PlusPlus rng(0x4242);
  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  commands.Upload(0, 0, VRAM_WIDTH, VRAM_1MB_HEIGHT, false, false, rng);
  commands.TexturedRectangle(512, 80, 32, 8, 0, draw_mode, palette);
  RunCommands(m_hw_backend.get(), commands);
  std::memset(g_gpu_clut, 0, sizeof(g_gpu_clut));

  Error error;
  GPUSettings old_settings = g_gpu_settings;
  g_gpu_settings.display_show_gpu_stats = !old_settings.display_show_gpu_stats;
  ASSERT_TRUE(m_hw_backend->UpdateSettings(old_settings, &error)) << error.GetDescription();

  old_settings = g_gpu_settings;
  g_gpu_settings.gpu_use_software_renderer_for_readbacks = true;
  ASSERT_TRUE(m_hw_backend->UpdateSettings(old_settings, &error)) << error.GetDescription();

  EXPECT_EQ(std::memcmp(g_gpu_clut, &g_vram[palette.y * VRAM_WIDTH], sizeof(u16) * 16), 0);
}

// Drawing with the same texture page and palette has to go back to reading VRAM once the texture cache is disabled.
TEST_P(GPUHWDepth, DisableTextureCacheWithSameTexturePage)
{
  static constexpr u32 WIDTH = 32;

  g_gpu_settings.gpu_texture_cache = true;
  m_hw_backend.reset();
  m_hw_backend = GPUBackend::CreateHardwareBackend(false);
  Error error;
  ASSERT_TRUE(m_hw_backend->Initialize(false, &error)) << error.GetDescription();

  GPUTexturePaletteReg palette = {};
  palette.y = 500;
  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Palette4Bit;

  XorShift128PlusPlus rng(0x8ACE);
  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  commands.Upload(0, 0, VRAM_WIDTH, VRAM_1MB_HEIGHT, false, false, rng);
  commands.TexturedRectangle(512, 10, WIDTH, 8, 0, draw_mode, palette);
  RunCommands(m_hw_backend.get(), commands);

  const GPUSettings old_settings = g_gpu_settings;
  g_gpu_settings.gpu_texture_cache = false;
  ASSERT_TRUE(m_hw_backend->UpdateSettings(old_settings, &error)) << error.GetDescription();

  // Same as the video thread does after updating settings, this binds the VRAM texture again.
  m_hw_backend->RestoreDeviceContext();

  // Both rectangles have the same texture, so they should look the same.
  CommandList draw_commands;
  draw_commands.TexturedRectangle(512, 40, WIDTH, 8, 0, draw_mode, palette);
  RunCommands(m_hw_backend.get(), draw_commands);

  GPUBackendReadVRAMCommand read_cmd = {};
  read_cmd.type = VideoThreadCommandType::ReadVRAM;
  read_cmd.width = VRAM_WIDTH;
  read_cmd.height = VRAM_1MB_HEIGHT;
  m_hw_backend->HandleCommand(&read_cmd);
  EXPECT_EQ(std::memcmp(&g_vram[10 * VRAM_WIDTH + 512], &g_vram[40 * VRAM_WIDTH + 512], WIDTH * sizeof(u16)), 0);
}

// The rectangle which gets dropped by loading the state shouldn't stop the one after it from being tracked.
TEST_P(GPUHWDepth, LoadStateWithPendingDraw)
{
  CommandList commands;
  commands.SetDrawingArea({0, 0, VRAM_WIDTH - 1, VRAM_1MB_HEIGHT - 1});
  commands.Rectangle(64, 200, 64, 16, 0x0000FF, false, false);
  RunCommands(m_hw_backend.get(), commands);

  const size_t state_size = sizeof(GPUBackendLoadStateCommand) + m_hw_backend->GetVRAMSizeInBytes();
  std::vector<u32> state_storage((state_size + sizeof(u32) - 1) / sizeof(u32));
  GPUBackendLoadStateCommand* const state_cmd = new (state_storage.data()) GPUBackendLoadStateCommand{};
  state_cmd->type = VideoThreadCommandType::LoadState;
  m_hw_backend->HandleCommand(state_cmd);

  GPUDrawModeReg draw_mode = {};
  draw_mode.texture_mode = GPUTextureMode::Direct16Bit;

  CommandList draw_commands;
  draw_commands.Rectangle(64, 200, 32, 8, 0x123456, false, false);
  draw_commands.TexturedRectangle(512, 80, 32, 8, GetTexcoord(64, 200), draw_mode, {});
  RunCommands(m_hw_backend.get(), draw_commands);

  GPUBackendReadVRAMCommand read_cmd = {};
  read_cmd.type = VideoThreadCommandType::ReadVRAM;
  read_cmd.width = VRAM_WIDTH;
  read_cmd.height = VRAM_1MB_HEIGHT;
  m_hw_backend->HandleCommand(&read_cmd);

  const u16 expected = g_vram[200 * VRAM_WIDTH + 64];
  EXPECT_NE(expected, 0);
  EXPECT_EQ(g_vram[80 * VRAM_WIDTH + 512], expected);
}

// Known issue, see the note in GPU_HW::CopyVRAM(). Unmasked copies can leave the old mask in the depth buffer.
TEST_P(GPUHWDepth, DISABLED_UnmaskedCopyUpdatesDepth)
{
  CommandList commands;
  commands.Copy(0, 0, 300, 0, 64, 64, false, false);
  commands.Copy(300, 0, 500, 0, 64, 64, false, false);
  commands.Copy(700, 0, 500, 0, 64, 64, false, true);

  XorShift128PlusPlus rng(0xDEF0);
  RunAndCompare(commands, rng);
}

INSTANTIATE_TEST_SUITE_P(, GPUHWDepth, ::testing::ValuesIn(TEST_APIS),
                         [](const ::testing::TestParamInfo<RenderAPI>& info) { return GetAPIName(info.param); });
