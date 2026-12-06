// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "audio_stream.h"

#include "common/types.h"

#include <array>
#include <optional>
#include <string_view>

enum class AudioSurroundMode : u8
{
  Disabled,
  Quadraphonic,
  Surround51,
  Count
};

/// Zero-latency active matrix decoder, expanding matrix-encoded stereo to surround channels.
/// Steering follows the dominant direction of the smoothed stereo covariance. It is broadband by default, or steered
/// separately in three frequency bands with multi-band enabled, which separates simultaneous sources a little better.
class AudioMatrixDecoder
{
public:
  static const char* GetModeName(AudioSurroundMode mode);
  static const char* GetModeDisplayName(AudioSurroundMode mode);
  static std::optional<AudioSurroundMode> ParseMode(std::string_view name);

  /// Returns the speaker layout produced for the mode.
  static AudioChannelLayout GetOutputLayout(AudioSurroundMode mode, bool lfe);

  void Reset(AudioSurroundMode mode, bool lfe, bool rear_ambience, bool multiband, u32 sample_rate);

  /// Expands num_frames stereo frames at the start of samples, in place, to num_frames output frames.
  /// The buffer must be large enough to hold the output frames. Requires a prior Reset() with surround enabled.
  void Decode(s16* samples, u32 num_frames);

private:
  static constexpr u32 MAX_BANDS = 3;

  /// Biquad filter, transposed direct form II.
  struct Biquad
  {
    float b0;
    float b1;
    float b2;
    float a1;
    float a2;
    float z1;
    float z2;
  };

  /// Linkwitz-Riley crossover splitting one channel into three bands. The low band is passed through an all-pass at
  /// the upper crossover, so that the bands sum to a flat magnitude.
  struct BandSplitter
  {
    std::array<Biquad, 2> low_lp;
    std::array<Biquad, 2> low_hp;
    std::array<Biquad, 2> high_lp;
    std::array<Biquad, 2> high_hp;
    Biquad low_ap;
  };

  struct SteeringState
  {
    float ll;
    float rr;
    float lr;
  };

  enum class FilterType : u8
  {
    LowPass,
    HighPass,
    AllPass,
  };

  /// Second-order Butterworth (Q = 1/sqrt(2)) filter, from the RBJ cookbook.
  static Biquad MakeFilter(FilterType type, float cutoff, float sample_rate);
  static float BiquadProcess(Biquad& b, float x);

  static void SplitBands(BandSplitter& splitter, float x, float* bands);

  float m_alpha = 0.0f;
  std::array<SteeringState, MAX_BANDS> m_steering = {};
  std::array<BandSplitter, 2> m_splitters = {};
  Biquad m_lfe_filter;
  u32 m_num_bands = 1;

  AudioChannelLayout m_layout = AudioChannelLayout::Stereo;
  bool m_lfe = false;
  bool m_rear_ambience = false;
};
