// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "gpu.h"
#include "video_thread_commands.h"
#include "gpu_types.h"

#include "common/intrin.h"
#include "common/types.h"

#include <array>

namespace GPU_SW_Rasterizer {

enum class TextureModulationMode : u8
{
  Disabled,     // No texturing
  NoModulation, // "Raw Texture"
  Modulate8Bit, // Modulate with 8-bit color
  Modulate5Bit, // Modulate with 5-bit color
};

// this is actually (31 * 255) >> 4) == 494, but to simplify addressing we use the next power of two (512)
inline constexpr u32 DITHER_LUT_SIZE = 512;
using DitherLUT = std::array<std::array<std::array<u8, DITHER_LUT_SIZE>, DITHER_MATRIX_SIZE>, DITHER_MATRIX_SIZE>;
extern const DitherLUT g_dither_lut;

/// Everything except VRAM which is read while drawing, packed together for locality.
struct State
{
  GPUDrawingArea drawing_area;

  /// Addressable VRAM height for drawing and VRAM transfers, i.e. 1024 when 2MB VRAM is present and enabled.
  /// Y coordinates wrap at this height. Updated with the drawing area.
  u32 addressable_vram_height;
  u32 addressable_vram_height_mask;

  u16 clut[GPU_CLUT_SIZE];
  GPUTextureCacheLines texture_cache;
};
ALIGN_TO_CACHE_LINE extern State g_state;

extern void UpdateCLUT(GPUTexturePaletteReg reg, bool clut_is_8bit);
extern void ClearTextureCache();

using DrawRectangleFunction = void (*)(const GPUBackendDrawRectangleCommand* cmd);
typedef const DrawRectangleFunction DrawRectangleFunctionTable[4][2][2];

using DrawTriangleFunction = void (*)(const GPUBackendDrawCommand* cmd, const GPUBackendDrawPolygonCommand::Vertex* v0,
                                      const GPUBackendDrawPolygonCommand::Vertex* v1,
                                      const GPUBackendDrawPolygonCommand::Vertex* v2);
typedef const DrawTriangleFunction DrawTriangleFunctionTable[2][4][2][2];

using DrawLineFunction = void (*)(const GPUBackendDrawCommand* cmd, const GPUBackendDrawLineCommand::Vertex* p0,
                                  const GPUBackendDrawLineCommand::Vertex* p1);
typedef const DrawLineFunction DrawLineFunctionTable[2][2];

using FillVRAMFunction = void (*)(u32 x, u32 y, u32 width, u32 height, u32 color, bool interlaced, u8 active_line_lsb);
using WriteVRAMFunction = void (*)(u32 x, u32 y, u32 width, u32 height, const void* data, bool set_mask,
                                   bool check_mask);
using CopyVRAMFunction = void (*)(u32 src_x, u32 src_y, u32 dst_x, u32 dst_y, u32 width, u32 height, bool set_mask,
                                  bool check_mask);

// Current implementation, selected at runtime.
extern const DrawRectangleFunctionTable* DrawRectangleFunctions;
extern const DrawTriangleFunctionTable* DrawTriangleFunctions;
extern const DrawLineFunctionTable* DrawLineFunctions;
extern FillVRAMFunction FillVRAM;
extern WriteVRAMFunction WriteVRAM;
extern CopyVRAMFunction CopyVRAM;

extern void SelectImplementation();

ALWAYS_INLINE TextureModulationMode GetModulationMode(bool texture_enable, bool raw_texture_enable,
                                                      bool modulation_crop)
{
  return (texture_enable ? (raw_texture_enable ? TextureModulationMode::NoModulation :
                                                 (modulation_crop ? TextureModulationMode::Modulate5Bit :
                                                                    TextureModulationMode::Modulate8Bit)) :
                           TextureModulationMode::Disabled);
}

ALWAYS_INLINE DrawLineFunction GetDrawLineFunction(bool shading_enable, bool transparency_enable)
{
  return (*DrawLineFunctions)[u8(shading_enable)][u8(transparency_enable)];
}

ALWAYS_INLINE DrawRectangleFunction GetDrawRectangleFunction(TextureModulationMode modulation_mode,
                                                             bool transparency_enable, bool texture_cache)
{
  return (*DrawRectangleFunctions)[u8(modulation_mode)][u8(transparency_enable)][u8(texture_cache)];
}

ALWAYS_INLINE DrawTriangleFunction GetDrawTriangleFunction(bool shading_enable, TextureModulationMode modulation_mode,
                                                           bool transparency_enable, bool texture_cache)
{
  return (*DrawTriangleFunctions)[u8(shading_enable)][u8(modulation_mode)][u8(transparency_enable)][u8(texture_cache)];
}

#define DECLARE_ALTERNATIVE_RASTERIZER(isa)                                                                            \
  namespace isa {                                                                                                      \
  extern const DrawRectangleFunctionTable DrawRectangleFunctions;                                                      \
  extern const DrawTriangleFunctionTable DrawTriangleFunctions;                                                        \
  extern const DrawLineFunctionTable DrawLineFunctions;                                                                \
  std::remove_pointer_t<FillVRAMFunction> FillVRAMImpl;                                                                \
  std::remove_pointer_t<WriteVRAMFunction> WriteVRAMImpl;                                                              \
  std::remove_pointer_t<CopyVRAMFunction> CopyVRAMImpl;                                                                \
  }

// Have to define the symbols globally, because clang won't include them otherwise.
#if defined(CPU_ARCH_SSE41)
#define ALTERNATIVE_RASTERIZER_LIST() DECLARE_ALTERNATIVE_RASTERIZER(AVX2)
#else
#define ALTERNATIVE_RASTERIZER_LIST()
#endif

ALTERNATIVE_RASTERIZER_LIST()

#undef DECLARE_ALTERNATIVE_RASTERIZER

} // namespace GPU_SW_Rasterizer
