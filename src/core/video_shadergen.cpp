// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "video_shadergen.h"

VideoShaderGen::VideoShaderGen(RenderAPI render_api, bool supports_dual_source_blend, bool supports_framebuffer_fetch)
  : ShaderGen(render_api, GetShaderLanguageForAPI(render_api), supports_dual_source_blend, supports_framebuffer_fetch)
{
}

VideoShaderGen::~VideoShaderGen() = default;

void VideoShaderGen::WriteDisplayUniformBuffer(std::stringstream& ss) const
{
  DeclareUniformBuffer(ss, {"float4 u_src_size", "float4 u_clamp_rect", "float4 u_params"}, true);

  ss << R"(
float2 ClampUV(float2 uv) {
  return clamp(uv, u_clamp_rect.xy, u_clamp_rect.zw);
})";
}

std::string VideoShaderGen::GenerateDisplayFragmentShader(bool clamp_uv, bool nearest) const
{
  std::stringstream ss;
  WriteHeader(ss);
  WriteDisplayUniformBuffer(ss);
  DeclareTexture(ss, "samp0", 0);
  DeclareFragmentEntryPoint(ss, 0, 1);
  ss << "{\n";

  if (clamp_uv)
    ss << "  float2 uv = ClampUV(v_tex0);\n";
  else
    ss << "  float2 uv = v_tex0;\n";

  // Work around nearest sampling precision issues on AMD graphics cards by adding 1/128 to UVs.
  if (nearest)
    ss << "  o_col0 = float4(LOAD_TEXTURE(samp0, int2((uv * u_src_size.xy) + (1.0 / 128.0)), 0).rgb, 1.0f);\n";
  else
    ss << "  o_col0 = float4(SAMPLE_TEXTURE(samp0, ClampUV(v_tex0)).rgb, 1.0f);\n";

  ss << "}\n";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateDisplaySharpBilinearFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  WriteDisplayUniformBuffer(ss);
  DeclareTexture(ss, "samp0", 0, false);

  // Based on
  // https://github.com/rsn8887/Sharp-Bilinear-Shaders/blob/master/Copy_To_RetroPie/shaders/sharp-bilinear-simple.glsl
  DeclareFragmentEntryPoint(ss, 0, 1);
  ss << R"(
{
  float2 scale = u_params.xy;
  float2 region_range = u_params.zw;

  float2 texel = v_tex0 * u_src_size.xy;
  float2 texel_floored = floor(texel);
  float2 s = frac(texel);

  float2 center_dist = s - 0.5;
  float2 f = (center_dist - clamp(center_dist, -region_range, region_range)) * scale + 0.5;
  float2 mod_texel = texel_floored + f;

  o_col0 = float4(SAMPLE_TEXTURE(samp0, ClampUV(mod_texel * u_src_size.zw)).rgb, 1.0f);
})";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateDisplayHybridBilinearFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  WriteDisplayUniformBuffer(ss);
  DeclareTexture(ss, "samp0", 0, false);

  // Based on
  // https://github.com/rsn8887/Sharp-Bilinear-Shaders/blob/master/Copy_To_RetroPie/shaders/sharp-bilinear-simple.glsl
  // and
  // https://30fps.net/pages/pixelart-scaling/
  DeclareFragmentEntryPoint(ss, 0, 1);
  ss << R"(
{
  float2 scale = u_params.xy;
  float2 region_range = u_params.zw;

  float2 texel = v_tex0 * u_src_size.xy;
  float2 texel_floored = floor(texel);
  float2 s = frac(texel);

  float f_x = s.x;

  float center_dist_y = s.y - 0.5;
  float f_y = (center_dist_y - clamp(center_dist_y, -region_range.y, region_range.y)) * scale.y + 0.5;

  float2 f = float2(f_x, f_y);
  float2 mod_texel = texel_floored + f;

  o_col0 = float4(SAMPLE_TEXTURE(samp0, ClampUV(mod_texel * u_src_size.zw)).rgb, 1.0f);
})";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateDisplayLanczosFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  WriteDisplayUniformBuffer(ss);
  DeclareTexture(ss, "samp0", 0, false);

  ss << R"(
CONSTANT int KERNEL_SIZE = 3;
CONSTANT float PI = 3.14159265359;

float lanczos(float x)
{
  x = abs(x);

  float px = PI * x;
  float v = (float(KERNEL_SIZE) * sin(px) * sin(px / float(KERNEL_SIZE))) / (px * px);
  v = (x < 0.0001) ? 1.0 : v;
  v = (x > float(KERNEL_SIZE)) ? 0.0 : v;
  return v;
}

)";

  DeclareFragmentEntryPoint(ss, 0, 1);
  ss << R"(
{
  float2 pixel = v_tex0 * u_params.xy;
  float2 src_pixel = pixel * u_params.zw;
  float2 src = floor(src_pixel - 0.5) + 0.5;

  // src_pixel - src is in [0, 1), so the tap at -KERNEL_SIZE always has zero weight.
  // Each axis weight is shared by a whole row or column.
  const int first_tap = 1 - KERNEL_SIZE;
  float2 weights[2 * KERNEL_SIZE];
  FOR_UNROLL (int k = first_tap; k <= KERNEL_SIZE; k++)
  {
    float2 delta = src_pixel - (src + float(k));
    weights[k - first_tap] = float2(lanczos(delta.x), lanczos(delta.y));
  }

  float3 color = float3(0.0, 0.0, 0.0);
  float total_weight = 0.0;
  float3 local_min = float3(1.0, 1.0, 1.0);
  float3 local_max = float3(0.0, 0.0, 0.0);

  FOR_UNROLL (int i = first_tap; i <= KERNEL_SIZE; i++)
  {
    FOR_UNROLL (int j = first_tap; j <= KERNEL_SIZE; j++)
    {
      float2 offset = float2(int2(i, j));
      float2 sample_pos = (src + offset) * u_src_size.zw;
      float weight = weights[i - first_tap].x * weights[j - first_tap].y;
      float3 tap = SAMPLE_TEXTURE_LEVEL(samp0, ClampUV(sample_pos), 0.0).rgb;

      // Bound the result by the four texels surrounding the sample position.
      if (i >= 0 && i <= 1 && j >= 0 && j <= 1)
      {
        local_min = min(local_min, tap);
        local_max = max(local_max, tap);
      }

      color += tap * weight;
      total_weight += weight;
    }
  }

  o_col0 = float4(clamp(color / total_weight, local_min, local_max), 1.0);
})";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateDisplayEdgeDirectedFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  WriteDisplayUniformBuffer(ss);
  DeclareTexture(ss, "samp0", 0, false);
  DeclareFragmentEntryPoint(ss, 0, 1);
  ss << R"(
{
  float2 pixel = v_tex0 * u_src_size.xy - 0.5;
  float2 base = floor(pixel);
  float2 f = pixel - base;
  float3 taps[16];
  float luma[16];
  FOR_UNROLL (int i = 0; i < 16; i++)
  {
    float2 uv = (base + float2(int2(i % 4, i / 4)) - 0.5) * u_src_size.zw;
    taps[i] = SAMPLE_TEXTURE_LEVEL(samp0, ClampUV(uv), 0.0).rgb;
    luma[i] = dot(taps[i], float3(0.299, 0.587, 0.114));
  }

  // Accumulate the structure tensor of the nine overlapping 2x2 cells.
  // Opposite gradients on either side of a thin line reinforce each other.
  float3 tensor = float3(0.0, 0.0, 0.0);
  FOR_UNROLL (int j = 0; j < 9; j++)
  {
    int k = (j / 3) * 4 + j % 3;
    float a = luma[k + 5] - luma[k];
    float b = luma[k + 1] - luma[k + 4];
    float2 g = float2(a + b, a - b);
    float2 w = max(1.5 - abs(float2(int2(j % 3, j / 3)) - 0.5 - f), float2(0.0, 0.0));
    tensor += (w.x * w.y) * float3(g.x * g.x, g.x * g.y, g.y * g.y);
  }

  // The anisotropic part vanishes in flat areas and at corners.
  float2 axis = float2(tensor.x - tensor.z, 2.0 * tensor.y) / (tensor.x + tensor.z + 0.04);
  // Keep a sharper centre where multiple directions compete, e.g. text and fine detail.
  float falloff = lerp(0.78, 0.66, length(axis));
  float3 color = float3(0.0, 0.0, 0.0);
  float total_weight = 0.0;
  float3 lo = float3(1.0, 1.0, 1.0);
  float3 hi = float3(0.0, 0.0, 0.0);
  FOR_UNROLL (int n = 0; n < 16; n++)
  {
    float2 d = float2(int2(n % 4, n / 4)) - 1.0 - f;
    float r2 = dot(d, d);
    float bias = dot(axis, float2(d.x * d.x - d.y * d.y, 2.0 * d.x * d.y));
    // Narrow the filter across an edge and extend its positive lobe along it.
    float window = max(1.0 - 0.25 * r2, 0.0);
    float weight = window * window * window * (1.0 - falloff * r2 - 0.32 * bias);
    color += taps[n] * weight;
    total_weight += weight;

    // Bound the result by all but the corner texels. Using only the centre four
    // causes visible steps along diagonals where the set changes at texel centres.
    if (n != 0 && n != 3 && n != 12 && n != 15)
    {
      lo = min(lo, taps[n]);
      hi = max(hi, taps[n]);
    }
  }

  o_col0 = float4(clamp(color / total_weight, lo, hi), 1.0);
})";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateDeinterlaceWeaveFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  DeclareUniformBuffer(ss, {"uint2 u_src_offset", "uint u_render_field"}, true);
  DeclareTexture(ss, "samp0", 0, false);

  DeclareFragmentEntryPoint(ss, 0, 1, {}, true);
  ss << R"(
{
  uint2 fcoord = uint2(v_pos.xy);
  if ((fcoord.y & 1u) != u_render_field)
    discard;

  uint2 tcoord = u_src_offset + uint2(fcoord.x, (fcoord.y / 2u));
  o_col0 = LOAD_TEXTURE(samp0, int2(tcoord), 0);
})";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateDeinterlaceBlendFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  DeclareTexture(ss, "samp0", 0, false);
  DeclareTexture(ss, "samp1", 1, false);

  DeclareFragmentEntryPoint(ss, 0, 1, {}, true);
  ss << R"(
{
  uint2 uv = uint2(v_pos.xy);
  float4 c0 = LOAD_TEXTURE(samp0, int2(uv), 0);
  float4 c1 = LOAD_TEXTURE(samp1, int2(uv), 0);
  o_col0 = (c0 + c1) * 0.5f;
}
)";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateFastMADReconstructFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  DeclareUniformBuffer(ss, {"uint u_current_field", "uint u_height"}, true);
  DeclareTexture(ss, "samp0", 0, false);
  DeclareTexture(ss, "samp1", 1, false);
  DeclareTexture(ss, "samp2", 2, false);
  DeclareTexture(ss, "samp3", 3, false);

  ss << R"(
CONSTANT float3 SENSITIVITY = float3(0.08f, 0.08f, 0.08f);
)";

  DeclareFragmentEntryPoint(ss, 0, 1, {}, true);
  ss << R"(
{
  int2 uv = int2(int(v_pos.x), int(v_pos.y) >> 1);
  float3 cur = LOAD_TEXTURE(samp0, uv, 0).rgb;

  float3 hn = LOAD_TEXTURE(samp0, uv + int2(0, -1), 0).rgb;
  float3 cn = LOAD_TEXTURE(samp1, uv, 0).rgb;
  float3 ln = LOAD_TEXTURE(samp0, uv + int2(0, 1), 0).rgb;

  float3 ho = LOAD_TEXTURE(samp2, uv + int2(0, -1), 0).rgb;
  float3 co = LOAD_TEXTURE(samp3, uv, 0).rgb;
  float3 lo = LOAD_TEXTURE(samp2, uv + int2(0, 1), 0).rgb;

  float3 mh = abs(hn.rgb - ho.rgb) - SENSITIVITY;
  float3 mc = abs(cn.rgb - co.rgb) - SENSITIVITY;
  float3 ml = abs(ln.rgb - lo.rgb) - SENSITIVITY;
  float3 mmaxv = max(mh, max(mc, ml));
  float mmax = max(mmaxv.r, max(mmaxv.g, mmaxv.b));

  // Is pixel F [n][ x , y ] present in the Current Field f [n] ?
  uint row = uint(v_pos.y);
  if ((row & 1u) == u_current_field)
  {
    // Directly uses the pixel from the Current Field
    o_col0.rgb = cur;
  }
  else if (row > 0u && row < u_height && mmax > 0.0f)
  {
    // Reconstructs the missing pixel as the average of the same pixel from the line above and the
    // line below it in the Current Field.
    o_col0.rgb = (hn + ln) / 2.0;
  }
  else
  {
    // Reconstructs the missing pixel as the same pixel from the Previous Field.
    o_col0.rgb = cn;
  }
  o_col0.a = 1.0f;
}
)";

  return std::move(ss).str();
}

std::string VideoShaderGen::GenerateChromaSmoothingFragmentShader() const
{
  std::stringstream ss;
  WriteHeader(ss);
  DeclareUniformBuffer(ss, {"uint2 u_sample_offset", "uint2 u_clamp_size"}, true);
  DeclareTexture(ss, "samp0", 0);

  ss << R"(
float3 RGBToYUV(float3 rgb)
{
  return float3(dot(rgb.rgb, float3(0.299f, 0.587f, 0.114f)),
                dot(rgb.rgb, float3(-0.14713f, -0.28886f, 0.436f)),
                dot(rgb.rgb, float3(0.615f, -0.51499f, -0.10001f)));
}

float3 YUVToRGB(float3 yuv)
{
  return float3(dot(yuv, float3(1.0f, 0.0f, 1.13983f)),
                dot(yuv, float3(1.0f, -0.39465f, -0.58060f)),
                dot(yuv, float3(1.0f, 2.03211f, 0.0f)));
}

float3 SampleVRAMAverage2x2(uint2 icoords)
{
  float3 value = LOAD_TEXTURE(samp0, int2(icoords), 0).rgb;
  value += LOAD_TEXTURE(samp0, int2(icoords + uint2(0, 1)), 0).rgb;
  value += LOAD_TEXTURE(samp0, int2(icoords + uint2(1, 0)), 0).rgb;
  value += LOAD_TEXTURE(samp0, int2(icoords + uint2(1, 1)), 0).rgb;
  return value * 0.25;
}
)";

  DeclareFragmentEntryPoint(ss, 0, 1, {}, true);
  ss << R"(
{
  uint2 icoords = uint2(v_pos.xy) + u_sample_offset;
  float3 p = LOAD_TEXTURE(samp0, int2(icoords), 0).rgb;
  float y = RGBToYUV(p).x;
  int2 clip_min = int2(u_sample_offset);
  int2 clip_max = int2(u_clamp_size);
  if (clip_max.x <= clip_min.x || clip_max.y <= clip_min.y)
  {
    o_col0 = float4(p, 1.0);
    return;
  }

  // Clamp both footprints independently, including the second texel of each pair.
  int2 base = int2(icoords) - 1;
  int2 grid = base & ~1;
  int2 last = clip_max - 1;
  uint2 low = uint2(clamp(grid, clip_min, last));
  uint2 high = uint2(clamp(grid + 2, clip_min, last));
  float2 coeff = float2(base & 1) * 0.5 + 0.25;

  float3 p00 = SampleVRAMAverage2x2(low);
  float3 p01 = SampleVRAMAverage2x2(uint2(low.x, high.y));
  float3 p10 = SampleVRAMAverage2x2(uint2(high.x, low.y));
  float3 p11 = SampleVRAMAverage2x2(high);

  // Guide the bilinear weights with full-resolution luma. Keep some contribution
  // from every sample so fine luma detail cannot switch the colour abruptly.
  float4 luma = float4(RGBToYUV(p00).x, RGBToYUV(p10).x, RGBToYUV(p01).x, RGBToYUV(p11).x);
  float4 weights = float4(1.0 - coeff.x, coeff.x, 1.0 - coeff.x, coeff.x) *
                   float4(1.0 - coeff.y, 1.0 - coeff.y, coeff.y, coeff.y);

  // Fall back to bilinear if all four averages are far from the pixel's luma.
  float4 diff = abs(luma - y) * 255.0;
  float closest = min(min(diff.x, diff.y), min(diff.z, diff.w));
  float confidence = 1.0 - smoothstep(12.0, 40.0, closest);
  weights *= 1.0 - 0.85 * confidence * smoothstep(12.0, 64.0, diff);
  float3 s = (p00 * weights.x + p10 * weights.y + p01 * weights.z + p11 * weights.w) /
             dot(weights, float4(1.0, 1.0, 1.0, 1.0));

  float2 uv = RGBToYUV(s).yz;
  o_col0 = float4(YUVToRGB(float3(y, uv)), 1.0);
}
)";

  return std::move(ss).str();
}
