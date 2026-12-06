// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "audio_matrix_decoder.h"
#include "translation.h"

#include "common/assert.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>
#include <span>

// Time constant for the steering. Separation is largely insensitive to this between 5 and 50ms.
static constexpr float STEERING_TIME_CONSTANT = 0.02f;

// Leftover L-R sent to the rear channels when rear ambience is enabled, -6dB.
static constexpr float REAR_AMBIENCE_GAIN = 0.5f;

static constexpr float LFE_CUTOFF = 120.0f;

// Crossovers for multi-band steering. More bands made no measurable difference.
static constexpr float MULTIBAND_LOW_CROSSOVER = 300.0f;
static constexpr float MULTIBAND_HIGH_CROSSOVER = 3000.0f;

// Steering preserves power, so dual-mono L = R = x puts sqrt(2) * x in the centre. -3dB on all outputs gives headroom
// for that, but not for peaks raised by the phase response of the multi-band crossovers.
static constexpr float OUTPUT_GAIN = 1.0f / std::numbers::sqrt2_v<float>;

namespace {
enum : u32
{
  OUT_FL,
  OUT_FR,
  OUT_C,
  OUT_BL,
  OUT_BR,
  NUM_OUTPUTS
};

struct Anchor
{
  float angle;
  u32 output;
  float polarity;
};
} // namespace

// Positions on the encoding circle, as the principal axis angle of the L/R covariance in degrees.
// L is 0, C is 45, R is +/-90, and the surrounds use the standard encoding coefficients (0.8718/0.4899).
// The axis at -90 is (0, -1), the opposite of R's encoding, so it is inverted to keep FR's polarity across the wrap.
static constexpr std::array<Anchor, 6> s_anchors_51 = {{
  {-90.0f, OUT_FR, -1.0f},
  {-60.66659f, OUT_BR, 1.0f},
  {-29.33341f, OUT_BL, 1.0f},
  {0.0f, OUT_FL, 1.0f},
  {45.0f, OUT_C, 1.0f},
  {90.0f, OUT_FR, 1.0f},
}};

// Without a centre, panning straight from L to R keeps the original front proportions.
static constexpr std::array<Anchor, 5> s_anchors_quad = {{
  {-90.0f, OUT_FR, -1.0f},
  {-60.66659f, OUT_BR, 1.0f},
  {-29.33341f, OUT_BL, 1.0f},
  {0.0f, OUT_FL, 1.0f},
  {90.0f, OUT_FR, 1.0f},
}};

static constexpr std::array s_mode_names = {
  "Stereo",
  "Quadraphonic",
  "Surround51",
};

const char* AudioMatrixDecoder::GetModeName(AudioSurroundMode mode)
{
  return (static_cast<size_t>(mode) < s_mode_names.size()) ? s_mode_names[static_cast<size_t>(mode)] : "";
}

const char* AudioMatrixDecoder::GetModeDisplayName(AudioSurroundMode mode)
{
  static constexpr std::array names = {
    TRANSLATE_DISAMBIG_NOOP("Settings", "Stereo", "AudioSurroundMode"),
    TRANSLATE_DISAMBIG_NOOP("Settings", "Quadraphonic", "AudioSurroundMode"),
    TRANSLATE_DISAMBIG_NOOP("Settings", "Surround (5.1)", "AudioSurroundMode"),
  };

  return (static_cast<size_t>(mode) < names.size()) ?
           Host::TranslateToCString("Settings", names[static_cast<size_t>(mode)], "AudioSurroundMode") :
           "";
}

std::optional<AudioSurroundMode> AudioMatrixDecoder::ParseMode(std::string_view name)
{
  for (size_t i = 0; i < static_cast<u8>(AudioSurroundMode::Count); i++)
  {
    if (name == s_mode_names[i])
      return static_cast<AudioSurroundMode>(i);
  }

  return std::nullopt;
}

AudioChannelLayout AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode mode, bool lfe)
{
  switch (mode)
  {
    case AudioSurroundMode::Quadraphonic:
      return lfe ? AudioChannelLayout::QuadraphonicLFE : AudioChannelLayout::Quadraphonic;

    case AudioSurroundMode::Surround51:
      return AudioChannelLayout::Surround51;

    default:
      return AudioChannelLayout::Stereo;
  }
}

AudioMatrixDecoder::Biquad AudioMatrixDecoder::MakeFilter(FilterType type, float cutoff, float sample_rate)
{
  const float w0 = 2.0f * std::numbers::pi_v<float> * cutoff / sample_rate;
  const float cos_w0 = std::cos(w0);
  const float alpha = std::sin(w0) / std::numbers::sqrt2_v<float>; // sin(w0) / (2 * Q)
  const float a0 = 1.0f + alpha;

  Biquad ret;
  switch (type)
  {
    case FilterType::LowPass:
      ret.b0 = ((1.0f - cos_w0) * 0.5f) / a0;
      ret.b1 = (1.0f - cos_w0) / a0;
      ret.b2 = ret.b0;
      break;

    case FilterType::HighPass:
      ret.b0 = ((1.0f + cos_w0) * 0.5f) / a0;
      ret.b1 = -(1.0f + cos_w0) / a0;
      ret.b2 = ret.b0;
      break;

    case FilterType::AllPass:
      ret.b0 = (1.0f - alpha) / a0;
      ret.b1 = (-2.0f * cos_w0) / a0;
      ret.b2 = 1.0f;
      break;
  }

  ret.a1 = (-2.0f * cos_w0) / a0;
  ret.a2 = (1.0f - alpha) / a0;
  ret.z1 = 0.0f;
  ret.z2 = 0.0f;

  return ret;
}

float AudioMatrixDecoder::BiquadProcess(Biquad& b, float x)
{
  const float y = b.b0 * x + b.z1;
  b.z1 = b.b1 * x - b.a1 * y + b.z2;
  b.z2 = b.b2 * x - b.a2 * y;
  return y;
}

void AudioMatrixDecoder::SplitBands(BandSplitter& splitter, float x, float* bands)
{
  // Each Linkwitz-Riley filter is two cascaded Butterworth filters. The low band gets the all-pass response of the
  // upper crossover (LR4 low-pass + high-pass), so all three bands have the same phase.
  const float low = BiquadProcess(splitter.low_lp[1], BiquadProcess(splitter.low_lp[0], x));
  const float rest = BiquadProcess(splitter.low_hp[1], BiquadProcess(splitter.low_hp[0], x));
  bands[0] = BiquadProcess(splitter.low_ap, low);
  bands[1] = BiquadProcess(splitter.high_lp[1], BiquadProcess(splitter.high_lp[0], rest));
  bands[2] = BiquadProcess(splitter.high_hp[1], BiquadProcess(splitter.high_hp[0], rest));
}

void AudioMatrixDecoder::Reset(AudioSurroundMode mode, bool lfe, bool rear_ambience, bool multiband, u32 sample_rate)
{
  DebugAssert(mode != AudioSurroundMode::Disabled);

  const float fs = static_cast<float>(sample_rate);
  m_alpha = 1.0f - std::exp(-1.0f / (fs * STEERING_TIME_CONSTANT));
  m_steering = {};
  m_num_bands = multiband ? MAX_BANDS : 1;

  for (BandSplitter& splitter : m_splitters)
  {
    splitter.low_lp.fill(MakeFilter(FilterType::LowPass, MULTIBAND_LOW_CROSSOVER, fs));
    splitter.low_hp.fill(MakeFilter(FilterType::HighPass, MULTIBAND_LOW_CROSSOVER, fs));
    splitter.high_lp.fill(MakeFilter(FilterType::LowPass, MULTIBAND_HIGH_CROSSOVER, fs));
    splitter.high_hp.fill(MakeFilter(FilterType::HighPass, MULTIBAND_HIGH_CROSSOVER, fs));
    splitter.low_ap = MakeFilter(FilterType::AllPass, MULTIBAND_HIGH_CROSSOVER, fs);
  }

  m_lfe_filter = MakeFilter(FilterType::LowPass, LFE_CUTOFF, fs);

  m_layout = GetOutputLayout(mode, lfe);
  m_lfe = lfe;
  m_rear_ambience = rear_ambience;
}

void AudioMatrixDecoder::Decode(s16* samples, u32 num_frames)
{
  // Move the input to the end of the buffer, then expand forwards. Output frame i ends before input frame i+1 starts.
  DebugAssert(m_layout != AudioChannelLayout::Stereo);
  const u32 channels = AudioStream::GetChannelCount(m_layout);
  const bool has_center = (m_layout == AudioChannelLayout::Surround51);
  const bool has_lfe = (m_layout == AudioChannelLayout::QuadraphonicLFE || m_layout == AudioChannelLayout::Surround51);
  const std::span<const Anchor> anchors = has_center ? std::span<const Anchor>(s_anchors_51) : s_anchors_quad;
  const s16* in = samples + (channels - 2) * num_frames;
  std::memmove(samples + (channels - 2) * num_frames, samples, num_frames * 2 * sizeof(s16));

  s16* out = samples;
  for (u32 i = 0; i < num_frames; i++, in += 2)
  {
    // Read the input frame before writing, the output can overlap it.
    const float l = static_cast<float>(in[0]) * (1.0f / 32768.0f);
    const float r = static_cast<float>(in[1]) * (1.0f / 32768.0f);

    std::array<float, MAX_BANDS> band_l, band_r;
    if (m_num_bands == 1)
    {
      band_l[0] = l;
      band_r[0] = r;
    }
    else
    {
      SplitBands(m_splitters[0], l, band_l.data());
      SplitBands(m_splitters[1], r, band_r.data());
    }

    std::array<float, NUM_OUTPUTS> o = {};
    std::array<float, MAX_BANDS> steered, angle;
    for (u32 band = 0; band < m_num_bands; band++)
    {
      const float bl = band_l[band];
      const float br = band_r[band];
      SteeringState& state = m_steering[band];
      state.ll += m_alpha * (bl * bl - state.ll);
      state.rr += m_alpha * (br * br - state.rr);
      state.lr += m_alpha * (bl * br - state.lr);

      // Principal axis of the covariance is the dominant direction, its eigenvalue spread is how dominant it is.
      // There is one direction per band and no lookahead, so simultaneous sources in different directions (e.g.
      // dialogue over a surround effect) reduce dominance and mostly stay in the fronts.
      const float sum = state.ll + state.rr;
      const float diff = state.ll - state.rr;
      const float cross = 2.0f * state.lr;
      const float spread = std::sqrt(diff * diff + cross * cross);
      const float dominance = (sum > 1e-12f) ? std::min(spread / sum, 1.0f) : 0.0f;
      const float phi = 0.5f * std::atan2(cross, diff);
      const float dl = std::cos(phi);
      const float dr = std::sin(phi);
      steered[band] = dominance * (dl * bl + dr * br);
      angle[band] = phi * (180.0f / std::numbers::pi_v<float>);

      // The non-dominant residual stays in the front.
      o[OUT_FL] += bl - dl * steered[band];
      o[OUT_FR] += br - dr * steered[band];
    }

    if (m_rear_ambience)
    {
      const float ambience = REAR_AMBIENCE_GAIN * 0.5f * (o[OUT_FL] - o[OUT_FR]);
      o[OUT_BL] = ambience;
      o[OUT_BR] = -ambience;
    }

    // Constant power pan of the dominant signal between the adjacent anchors.
    for (u32 band = 0; band < m_num_bands; band++)
    {
      const float deg = angle[band];
      for (size_t j = 0; j < anchors.size() - 1; j++)
      {
        const Anchor& a = anchors[j];
        const Anchor& b = anchors[j + 1];
        if (deg <= b.angle)
        {
          const float t =
            std::clamp((deg - a.angle) / (b.angle - a.angle), 0.0f, 1.0f) * (0.5f * std::numbers::pi_v<float>);
          o[a.output] += a.polarity * steered[band] * std::cos(t);
          o[b.output] += b.polarity * steered[band] * std::sin(t);
          break;
        }
      }
    }

    const float lfe = m_lfe ? BiquadProcess(m_lfe_filter, 0.5f * (l + r)) : 0.0f;

    const auto write = [&out](float v) {
      *(out++) = static_cast<s16>(std::clamp(std::lrint(v * (OUTPUT_GAIN * 32768.0f)), -32768l, 32767l));
    };
    write(o[OUT_FL]);
    write(o[OUT_FR]);
    // Written in the order of the layout.
    if (has_center)
      write(o[OUT_C]);
    if (has_lfe)
      write(lfe);
    write(o[OUT_BL]);
    write(o[OUT_BR]);
  }
}
