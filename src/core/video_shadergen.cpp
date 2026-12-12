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

std::string VideoShaderGen::GenerateFMVFragmentShader(bool chroma_smoothing, bool deblocking) const
{
  std::stringstream ss;
  WriteHeader(ss);
  DefineMacro(ss, "CHROMA_SMOOTHING", chroma_smoothing);
  DefineMacro(ss, "DEBLOCKING", deblocking);
  DeclareUniformBuffer(ss, {"uint2 u_sample_offset", "uint2 u_clamp_size", "int4 u_video_rect", "uint2 u_quantization"},
                       true);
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

#if DEBLOCKING
float3 SampleYUV(int2 pos)
{
  return RGBToYUV(LOAD_TEXTURE(samp0, pos, 0).rgb) * 255.0;
}

#if CHROMA_SMOOTHING
// Signed correction for each pixel of a pair sharing one chroma sample.
float ChromaTap(int offset)
{
  int d = offset < 0 ? -1 - offset : offset;
  float tap = d < 2 ? 0.375 : (d < 4 ? 0.125 : 0.0);
  return offset < 0 ? tap : -tap;
}
#endif

// Luma differences on opposite sides of the centre, in 8-bit units.
float2 LumaPair(int2 pos, int2 axis, int2 lo, int2 hi, float y)
{
  return float2(SampleYUV(clamp(pos - axis, lo, hi)).x, SampleYUV(clamp(pos + axis, lo, hi)).x) - y;
}

// A compressed step can leave a small overshoot one pixel beyond the edge.
// Only reduce local extrema inside the same transform block as the step.
float Dering(float2 adjacent, float2 outer, int phase, float limit)
{
  float amplitude = max(abs(adjacent.x), abs(adjacent.y));
  if (phase == 0 || phase == 7 || adjacent.x * adjacent.y <= 0.0 || amplitude >= limit)
    return 0.0;

  // The strong edge and the overshoot must have the same polarity.
  float2 steps = sign(adjacent.x) * (outer - adjacent);
  float step_y = max(phase >= 2 ? steps.x : 0.0, phase <= 5 ? steps.y : 0.0);
  float confidence = smoothstep(32.0, 80.0, step_y) * (1.0 - smoothstep(0.5 * limit, limit, amplitude));
  return sign(adjacent.x) * min(abs(adjacent.x), abs(adjacent.y)) * confidence;
}

float FilterLuma(int2 pos, int2 phase, int2 lo, int2 hi, float y, float limit)
{
  float2 h = LumaPair(pos, int2(1, 0), lo, hi, y);
  float2 v = LumaPair(pos, int2(0, 1), lo, hi, y);
  float2 h2 = LumaPair(pos, int2(2, 0), lo, hi, y);
  float2 v2 = LumaPair(pos, int2(0, 2), lo, hi, y);
  float cap = min(6.0, 0.2 * limit);
  float ringing = Dering(h, h2, phase.x & 7, limit) + Dering(v, v2, phase.y & 7, limit);
  ringing = clamp(0.75 * ringing, -cap, cap);

  // Smooth mosquito noise along directions where both neighbours resemble the
  // centre. Account for the overshoot correction before estimating the noise.
  float2 d = LumaPair(pos, int2(1, 1), lo, hi, y);
  float2 e = LumaPair(pos, int2(1, -1), lo, hi, y);
  float4 a = float4(h.x, v.x, d.x, e.x) - ringing;
  float4 b = float4(h.y, v.y, d.y, e.y) - ringing;
  float4 diff = max(abs(a), abs(b));
  float q = float(u_quantization.x);
  float range_limit = min(32.0, 5.0 + 1.15 * q);
  float4 weights = (1.0 - smoothstep(0.25 * range_limit, range_limit, diff)) * float4(1.0, 1.0, 0.7, 0.7);
  float support = dot(weights, float4(1.0, 1.0, 1.0, 1.0));

  // Require a nearby strong edge and support from multiple directions.
  // Reduce smoothing if one direction already follows a continuous line.
  float2 distant = max(abs(h2 - ringing), abs(v2 - ringing));
  float contrast = max(max(distant.x, distant.y), max(max(diff.x, diff.y), max(diff.z, diff.w)));
  float closest = min(min(diff.x, diff.y), min(diff.z, diff.w));
  float strength = smoothstep(32.0, 72.0, contrast) * smoothstep(0.55, 1.7, support) *
                   lerp(0.55, 1.0, smoothstep(0.0, 0.2 * range_limit, closest));
  float noise = dot(weights, a + b) * 0.5 / (support + 0.6);
  float bound = min(8.0, 1.0 + 0.32 * q);
  return ringing + strength * clamp(noise, -bound, bound);
}

// Reconstruct a ramp between two flat half-blocks only if the gradient continues
// across a neighbouring boundary. A single isolated step may be an actual edge.
float RampConfidence(int2 edge, int2 axis, int2 lo, int2 hi, float p, float q, float activity)
{
  float jump = q - p;
  float magnitude = abs(jump);
  if (activity >= 2.0 || magnitude <= 4.0 || magnitude >= 20.0)
    return 0.0;

  int2 start = edge - 9 * axis;
  int2 end = edge + 8 * axis;
  if (start.x < lo.x || start.y < lo.y || end.x > hi.x || end.y > hi.y)
    return 0.0;

  float left = SampleYUV(edge - 4 * axis).x;
  float right = SampleYUV(edge + 3 * axis).x;
  float variation = max(activity, max(abs(left - p), abs(right - q)));
  float flatness = 1.0 - smoothstep(0.75, 2.0, variation);
  float prev = left - SampleYUV(start).x;
  float next = SampleYUV(end).x - right;
  float error = min(abs(prev - jump), abs(next - jump));
  // Small steps already round to a smooth transition with the short kernel.
  float strength = smoothstep(4.0, 8.0, magnitude) * (1.0 - smoothstep(14.0, 20.0, magnitude));
  return strength * flatness * (1.0 - smoothstep(0.25, 0.85, error / magnitude));
}

// The same six-tap decision runs on the 8x8 luma grid and the half-resolution chroma grid.
// Use symmetric corrections and subtract the local slope to preserve continuous ramps.
float3 Deblock(int2 pos, int2 axis, int phase, int stride, float limit, int2 lo, int2 hi)
{
  int period = 8 * stride;
  bool after = phase < 4 * stride;
  int distance_px = after ? phase : period - 1 - phase;
  bool reconstruct = stride == 1 && u_quantization.x >= 12u;
  int radius = stride == 1 ? (reconstruct ? 4 : 2) : (CHROMA_SMOOTHING != 0 ? 6 : 4);
  if (distance_px >= radius)
    return float3(0.0, 0.0, 0.0);

  int2 edge = pos + axis * (after ? -phase : period - phase);
  int2 step_axis = axis * stride;
  int2 low = edge - 3 * step_axis;
  int2 high = edge + 2 * step_axis;
  if (low.x < lo.x || low.y < lo.y || high.x > hi.x || high.y > hi.y)
    return float3(0.0, 0.0, 0.0);

  float3 p2 = SampleYUV(low);
  float3 p1 = SampleYUV(edge - 2 * step_axis);
  float3 p0 = SampleYUV(edge - step_axis);
  float3 q0 = SampleYUV(edge);
  float3 q1 = SampleYUV(edge + step_axis);
  float3 q2 = SampleYUV(high);

  float3 jump = q0 - p0;
  float3 activity = max(max(abs(p2 - p1), abs(p1 - p0)), max(abs(q2 - q1), abs(q1 - q0)));
  float3 weight = (1.0 - smoothstep(0.5 * limit, limit, abs(jump))) *
                  (1.0 - smoothstep(0.12 * limit, 0.45 * limit, activity));
  if (stride == 2)
  {
    // Keep the two colour channels together and protect high-contrast luma edges.
    float contrast = max(abs(jump.x), activity.x);
    float confidence = min(weight.y, weight.z) * (1.0 - smoothstep(12.0, 40.0, contrast));
    weight.yz = float2(confidence, confidence);
  }
  float3 slope = 0.5 * ((p0 - p1) + (q1 - q0));
  float3 delta = sign(jump) * min(max(abs(jump) - sign(jump) * slope, 0.0), abs(jump));
  float tap = distance_px < stride ? 0.375 : 0.125;
  if (reconstruct)
  {
    // A linear ramp spans eight pixels between block centres. Symmetric taps
    // preserve the pair's mean and replace the short deblocking kernel.
    float ramp = RampConfidence(edge, axis, lo, hi, p0.x, q0.x, activity.x);
    tap = lerp(distance_px < 2 ? tap : 0.0, (3.5 - float(distance_px)) / 8.0, ramp);
  }
  tap *= after ? -1.0 : 1.0;
#if CHROMA_SMOOTHING
  // The existing upsampler pairs pixels in display space. Interpolate the correction
  // on that same grid, even when cropping has shifted the MDEC edge by one pixel.
  if (stride == 2)
  {
    int coord = axis.x != 0 ? pos.x : pos.y;
    int base = (coord - 1) & ~1;
    int offset = base - (axis.x != 0 ? edge.x : edge.y);
    float a = ChromaTap(offset) + ChromaTap(offset + 1);
    float b = ChromaTap(offset + 2) + ChromaTap(offset + 3);
    tap = 0.5 * lerp(a, b, (coord & 1) == 0 ? 0.75 : 0.25);
  }
#endif
  return delta * weight * tap;
}
#endif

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
  float3 correction = float3(0.0, 0.0, 0.0);
  int2 clip_min = int2(u_sample_offset);
  int2 clip_max = int2(u_clamp_size);
#if DEBLOCKING
  if (u_quantization.x != 0u)
  {
    int2 pos = int2(icoords);
    int2 origin = u_video_rect.xy;
    clip_min = max(clip_min, origin);
    clip_max = min(clip_max, u_video_rect.zw - 1);
    if (pos.x < clip_min.x || pos.y < clip_min.y || pos.x > clip_max.x || pos.y > clip_max.y)
    {
      o_col0 = float4(p, 1.0);
      return;
    }

    int2 phase = (pos - origin) & 15;
    float2 limit = min(float2(48.0, 28.0), 6.0 + 1.5 * float2(u_quantization));
    correction.x = Deblock(pos, int2(1, 0), phase.x & 7, 1, limit.x, clip_min, clip_max).x +
                   Deblock(pos, int2(0, 1), phase.y & 7, 1, limit.x, clip_min, clip_max).x;
    correction.x += FilterLuma(pos, phase, clip_min, clip_max, y * 255.0, limit.x);
    correction.yz = Deblock(pos, int2(1, 0), phase.x, 2, limit.y, clip_min, clip_max).yz +
                    Deblock(pos, int2(0, 1), phase.y, 2, limit.y, clip_min, clip_max).yz;
    correction /= 255.0;
  }
#endif
#if CHROMA_SMOOTHING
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

  y += correction.x;
  float2 uv = RGBToYUV(s).yz + correction.yz;
  o_col0 = float4(YUVToRGB(float3(y, uv)), 1.0);
#else
  o_col0 = float4(p + YUVToRGB(correction), 1.0);
#endif
}
)";

  return std::move(ss).str();
}
