// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "util/audio_matrix_decoder.h"

#include "common/xorshift_prng.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <numeric>
#include <vector>

namespace {

static constexpr u32 SAMPLE_RATE = 44100;
static constexpr u32 NUM_FRAMES = SAMPLE_RATE;
static constexpr u32 SETTLE_FRAMES = SAMPLE_RATE / 10;

enum : u32
{
  CH51_FL,
  CH51_FR,
  CH51_C,
  CH51_LFE,
  CH51_BL,
  CH51_BR,
};

enum : u32
{
  CHQUAD_FL,
  CHQUAD_FR,
  CHQUAD_BL,
  CHQUAD_BR,
};

// Uniform noise, used as the source signal.
static std::vector<float> GenerateNoise(u64 seed)
{
  XorShift128PlusPlus rng(seed);
  std::vector<float> ret(NUM_FRAMES);
  for (float& v : ret)
    v = static_cast<float>(static_cast<s32>(rng.NextRange(16001u)) - 8000) / 32768.0f;
  return ret;
}

static std::vector<float> GenerateSine(float freq)
{
  std::vector<float> ret(NUM_FRAMES);
  for (u32 i = 0; i < NUM_FRAMES; i++)
    ret[i] = 0.25f * std::sin(2.0f * std::numbers::pi_v<float> * freq * static_cast<float>(i) / SAMPLE_RATE);
  return ret;
}

static std::vector<s16> Encode(const std::vector<float>& left, const std::vector<float>& right)
{
  std::vector<s16> ret(NUM_FRAMES * 2);
  for (u32 i = 0; i < NUM_FRAMES; i++)
  {
    ret[i * 2 + 0] = static_cast<s16>(std::lrint(left[i] * 32767.0f));
    ret[i * 2 + 1] = static_cast<s16>(std::lrint(right[i] * 32767.0f));
  }
  return ret;
}

static std::vector<s16> Encode(const std::vector<float>& source, float left_gain, float right_gain)
{
  std::vector<float> left(NUM_FRAMES), right(NUM_FRAMES);
  for (u32 i = 0; i < NUM_FRAMES; i++)
  {
    left[i] = source[i] * left_gain;
    right[i] = source[i] * right_gain;
  }
  return Encode(left, right);
}

static std::vector<s16> Decode(const std::vector<s16>& stereo, AudioSurroundMode mode, bool lfe, bool rear_ambience,
                               bool multiband = false, u32 chunk_size = NUM_FRAMES)
{
  const u32 channels = AudioStream::GetChannelCount(AudioMatrixDecoder::GetOutputLayout(mode, lfe));
  AudioMatrixDecoder decoder;
  decoder.Reset(mode, lfe, rear_ambience, multiband, SAMPLE_RATE);

  std::vector<s16> ret(NUM_FRAMES * channels);
  std::vector<s16> buffer(chunk_size * channels);
  for (u32 pos = 0; pos < NUM_FRAMES; pos += chunk_size)
  {
    const u32 frames = std::min(chunk_size, NUM_FRAMES - pos);
    std::copy_n(&stereo[pos * 2], frames * 2, buffer.begin());
    decoder.Decode(buffer.data(), frames);
    std::copy_n(buffer.begin(), frames * channels, &ret[pos * channels]);
  }

  return ret;
}

// Power of each channel after the steering has settled.
static std::vector<double> ChannelPower(const std::vector<s16>& samples, u32 channels)
{
  std::vector<double> ret(channels);
  for (u32 i = SETTLE_FRAMES; i < NUM_FRAMES; i++)
  {
    for (u32 j = 0; j < channels; j++)
    {
      const double v = static_cast<double>(samples[i * channels + j]) / 32768.0;
      ret[j] += v * v;
    }
  }
  for (double& v : ret)
    v /= static_cast<double>(NUM_FRAMES - SETTLE_FRAMES);
  return ret;
}

// Amplitude of a tone in one output channel after the steering has settled, independent of its phase.
static double ToneAmplitude(const std::vector<s16>& samples, u32 channels, u32 channel, float freq)
{
  double s = 0.0, c = 0.0;
  for (u32 i = SETTLE_FRAMES; i < NUM_FRAMES; i++)
  {
    const double v = static_cast<double>(samples[i * channels + channel]) / 32768.0;
    const double w = 2.0 * std::numbers::pi * freq * static_cast<double>(i) / SAMPLE_RATE;
    s += v * std::sin(w);
    c += v * std::cos(w);
  }
  return 2.0 * std::sqrt(s * s + c * c) / static_cast<double>(NUM_FRAMES - SETTLE_FRAMES);
}

static double ToDB(double power, double reference)
{
  return 10.0 * std::log10(std::max(power / reference, 1e-12));
}

// Checks that only the expected channels have signal, and returns the per-channel levels relative to the loudest.
static std::vector<double> CheckSeparation(const std::vector<double>& power, std::initializer_list<u32> expected,
                                           double max_leak_db)
{
  const double reference = std::ranges::max(power);
  std::vector<double> ret(power.size());
  for (u32 i = 0; i < power.size(); i++)
  {
    ret[i] = ToDB(power[i], reference);
    if (std::ranges::find(expected, i) == expected.end())
      EXPECT_LT(ret[i], max_leak_db) << "channel " << i;
  }
  return ret;
}

} // namespace

TEST(AudioMatrixDecoder, ModeNames)
{
  for (u32 i = 0; i < static_cast<u32>(AudioSurroundMode::Count); i++)
  {
    const AudioSurroundMode mode = static_cast<AudioSurroundMode>(i);
    EXPECT_EQ(AudioMatrixDecoder::ParseMode(AudioMatrixDecoder::GetModeName(mode)), mode);
  }
  EXPECT_FALSE(AudioMatrixDecoder::ParseMode("Invalid").has_value());
}

TEST(AudioMatrixDecoder, OutputLayout)
{
  EXPECT_EQ(AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode::Disabled, false), AudioChannelLayout::Stereo);
  EXPECT_EQ(AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode::Disabled, true), AudioChannelLayout::Stereo);
  EXPECT_EQ(AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode::Quadraphonic, false),
            AudioChannelLayout::Quadraphonic);
  EXPECT_EQ(AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode::Quadraphonic, true),
            AudioChannelLayout::QuadraphonicLFE);
  EXPECT_EQ(AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode::Surround51, false), AudioChannelLayout::Surround51);
  EXPECT_EQ(AudioMatrixDecoder::GetOutputLayout(AudioSurroundMode::Surround51, true), AudioChannelLayout::Surround51);
}

TEST(AudioMatrixDecoder, Surround51Positions)
{
  static constexpr float H = std::numbers::sqrt2_v<float> * 0.5f;
  const std::vector<float> noise = GenerateNoise(1);

  struct Position
  {
    const char* name;
    float left_gain;
    float right_gain;
    u32 channel;
  };
  static constexpr std::array<Position, 6> positions = {{
    {"L", 1.0f, 0.0f, CH51_FL},
    {"R", 0.0f, 1.0f, CH51_FR},
    {"C", H, H, CH51_C},
    {"LS", 0.8718f, -0.4899f, CH51_BL},
    {"RS", 0.4899f, -0.8718f, CH51_BR},
    {"RS (inverted)", -0.4899f, 0.8718f, CH51_BR},
  }};

  for (const bool multiband : {false, true})
  {
    for (const Position& pos : positions)
    {
      SCOPED_TRACE(pos.name);
      SCOPED_TRACE(multiband);
      const std::vector<s16> out =
        Decode(Encode(noise, pos.left_gain, pos.right_gain), AudioSurroundMode::Surround51, false, false, multiband);
      CheckSeparation(ChannelPower(out, 6), {pos.channel}, -40.0);
    }
  }
}

TEST(AudioMatrixDecoder, MultiBandLevel)
{
  // The crossover bands sum flat, so multi-band output has the same level as single-band. Without the phase
  // compensation on the low band, there is a dip of about 0.1dB, largest around 400Hz.
  const std::vector<s16> stereo = Encode(GenerateNoise(15), 1.0f, 0.0f);
  const std::vector<double> single = ChannelPower(Decode(stereo, AudioSurroundMode::Surround51, false, false), 6);
  const std::vector<double> multi = ChannelPower(Decode(stereo, AudioSurroundMode::Surround51, false, false, true), 6);
  EXPECT_NEAR(ToDB(multi[CH51_FL], single[CH51_FL]), 0.0, 0.1);

  for (const float freq : {300.0f, 400.0f, 3000.0f})
  {
    SCOPED_TRACE(freq);
    const std::vector<s16> tone = Encode(GenerateSine(freq), 1.0f, 0.0f);
    const double single_amplitude =
      ToneAmplitude(Decode(tone, AudioSurroundMode::Surround51, false, false), 6, CH51_FL, freq);
    const double multi_amplitude =
      ToneAmplitude(Decode(tone, AudioSurroundMode::Surround51, false, false, true), 6, CH51_FL, freq);
    EXPECT_NEAR(20.0 * std::log10(multi_amplitude / single_amplitude), 0.0, 0.02);
  }
}

TEST(AudioMatrixDecoder, MultiBandSeparatesSources)
{
  // Simultaneous centre bass and surround treble have no single dominant direction, but each dominates its own band.
  static constexpr float H = std::numbers::sqrt2_v<float> * 0.5f;
  std::vector<float> left(NUM_FRAMES), right(NUM_FRAMES);
  for (u32 i = 0; i < NUM_FRAMES; i++)
  {
    const float t = static_cast<float>(i) / SAMPLE_RATE;
    const float bass = 0.25f * std::sin(2.0f * std::numbers::pi_v<float> * 80.0f * t);
    const float treble = 0.25f * std::sin(2.0f * std::numbers::pi_v<float> * 8000.0f * t);
    left[i] = H * bass + 0.8718f * treble;
    right[i] = H * bass - 0.4899f * treble;
  }
  const std::vector<s16> stereo = Encode(left, right);

  const std::vector<double> single = ChannelPower(Decode(stereo, AudioSurroundMode::Surround51, false, false), 6);
  const std::vector<double> multi = ChannelPower(Decode(stereo, AudioSurroundMode::Surround51, false, false, true), 6);
  // Single-band finds no dominant direction, so both stay in the fronts.
  const double single_total = std::accumulate(single.begin(), single.end(), 0.0);
  EXPECT_LT(ToDB(single[CH51_C], single_total), -20.0);
  EXPECT_LT(ToDB(single[CH51_BL], single_total), -40.0);

  // Multi-band steers the bass to the centre and the treble to the left surround, at equal power.
  const double multi_total = std::accumulate(multi.begin(), multi.end(), 0.0);
  EXPECT_NEAR(ToDB(multi[CH51_C], multi_total), -3.0, 0.5);
  EXPECT_NEAR(ToDB(multi[CH51_BL], multi_total), -3.0, 0.5);
  for (const u32 ch : {CH51_FL, CH51_FR, CH51_BR})
    EXPECT_LT(ToDB(multi[ch], multi_total), -40.0) << "channel " << ch;

  // Check each tone went to its own speaker, rather than only the power split. Both are steered at full amplitude
  // (unit-length encodings), with the -3dB output gain.
  const std::vector<s16> out = Decode(stereo, AudioSurroundMode::Surround51, false, false, true);
  const double expected = 0.25 * std::numbers::sqrt2 * 0.5;
  EXPECT_NEAR(20.0 * std::log10(ToneAmplitude(out, 6, CH51_C, 80.0f) / expected), 0.0, 0.5);
  EXPECT_NEAR(20.0 * std::log10(ToneAmplitude(out, 6, CH51_BL, 8000.0f) / expected), 0.0, 0.5);
  EXPECT_LT(20.0 * std::log10(ToneAmplitude(out, 6, CH51_C, 8000.0f) / expected), -40.0);
  EXPECT_LT(20.0 * std::log10(ToneAmplitude(out, 6, CH51_BL, 80.0f) / expected), -40.0);
}

TEST(AudioMatrixDecoder, Surround51CentreSurround)
{
  // Antiphase (e.g. inverted SPU volume) is between the surround anchors, so it should be split evenly.
  static constexpr float H = std::numbers::sqrt2_v<float> * 0.5f;
  const std::vector<s16> out = Decode(Encode(GenerateNoise(2), H, -H), AudioSurroundMode::Surround51, false, false);
  const std::vector<double> levels = CheckSeparation(ChannelPower(out, 6), {CH51_BL, CH51_BR}, -40.0);
  EXPECT_NEAR(levels[CH51_BL], levels[CH51_BR], 0.1);
}

TEST(AudioMatrixDecoder, QuadraphonicCentre)
{
  // No centre speaker, so centre is split between the fronts at equal power.
  static constexpr float H = std::numbers::sqrt2_v<float> * 0.5f;
  const std::vector<s16> out = Decode(Encode(GenerateNoise(3), H, H), AudioSurroundMode::Quadraphonic, false, false);
  const std::vector<double> levels = CheckSeparation(ChannelPower(out, 4), {CHQUAD_FL, CHQUAD_FR}, -40.0);
  EXPECT_NEAR(levels[CHQUAD_FL], levels[CHQUAD_FR], 0.1);
}

TEST(AudioMatrixDecoder, QuadraphonicSurround)
{
  const std::vector<s16> out =
    Decode(Encode(GenerateNoise(4), 0.8718f, -0.4899f), AudioSurroundMode::Quadraphonic, false, false);
  CheckSeparation(ChannelPower(out, 4), {CHQUAD_BL}, -40.0);
}

TEST(AudioMatrixDecoder, QuadraphonicFrontPan)
{
  // Front pans between L, C and R should keep their proportions and level, since there is no centre to steer to.
  static constexpr float OUTPUT_GAIN = std::numbers::sqrt2_v<float> * 0.5f;
  const std::vector<float> noise = GenerateNoise(14);
  for (const float angle : {22.5f, 67.5f})
  {
    SCOPED_TRACE(angle);
    const float rad = angle * (std::numbers::pi_v<float> / 180.0f);
    const std::vector<s16> stereo = Encode(noise, std::cos(rad), std::sin(rad));
    const std::vector<s16> out = Decode(stereo, AudioSurroundMode::Quadraphonic, false, false);
    u32 errors = 0;
    for (u32 i = SETTLE_FRAMES; i < NUM_FRAMES; i++)
    {
      for (const u32 ch : {CHQUAD_FL, CHQUAD_FR})
      {
        const float expected = static_cast<float>(stereo[i * 2 + ch]) * OUTPUT_GAIN;
        errors += static_cast<u32>(std::abs(static_cast<float>(out[i * 4 + ch]) - expected) > 2.0f);
      }
    }
    EXPECT_EQ(errors, 0u);
  }
}

TEST(AudioMatrixDecoder, UncorrelatedStaysInFront)
{
  // Uncorrelated stereo has no dominant direction, so it should mostly play from the fronts. Short-term random
  // correlation still steers a little elsewhere.
  const std::vector<s16> out =
    Decode(Encode(GenerateNoise(5), GenerateNoise(6)), AudioSurroundMode::Surround51, false, false);
  CheckSeparation(ChannelPower(out, 6), {CH51_FL, CH51_FR, CH51_C}, -30.0);
}

TEST(AudioMatrixDecoder, RearAmbience)
{
  const std::vector<s16> stereo = Encode(GenerateNoise(7), GenerateNoise(8));
  const std::vector<s16> out = Decode(stereo, AudioSurroundMode::Surround51, false, true);
  const std::vector<s16> out_no_ambience = Decode(stereo, AudioSurroundMode::Surround51, false, false);

  // Ambience is the difference of the fronts at -6dB, so about -9dB for uncorrelated input, at opposite polarity.
  std::vector<s16> ambience(NUM_FRAMES * 2);
  for (u32 i = 0; i < NUM_FRAMES; i++)
  {
    ambience[i * 2 + 0] = static_cast<s16>(out[i * 6 + CH51_BL] - out_no_ambience[i * 6 + CH51_BL]);
    ambience[i * 2 + 1] = static_cast<s16>(out[i * 6 + CH51_BR] - out_no_ambience[i * 6 + CH51_BR]);
    EXPECT_NEAR(ambience[i * 2 + 0], -ambience[i * 2 + 1], 1);
  }
  const std::vector<double> power = ChannelPower(out_no_ambience, 6);
  const std::vector<double> ambience_power = ChannelPower(ambience, 2);
  const double front = (power[CH51_FL] + power[CH51_FR]) * 0.5;
  EXPECT_NEAR(ToDB(ambience_power[0], front), -9.0, 1.0);
  EXPECT_NEAR(ToDB(ambience_power[1], front), -9.0, 1.0);

  // Fronts are unchanged by the ambience.
  for (u32 i = 0; i < NUM_FRAMES; i++)
  {
    EXPECT_EQ(out[i * 6 + CH51_FL], out_no_ambience[i * 6 + CH51_FL]);
    EXPECT_EQ(out[i * 6 + CH51_FR], out_no_ambience[i * 6 + CH51_FR]);
    EXPECT_EQ(out[i * 6 + CH51_C], out_no_ambience[i * 6 + CH51_C]);
  }
}

TEST(AudioMatrixDecoder, LFE)
{
  static constexpr float H = std::numbers::sqrt2_v<float> * 0.5f;
  const std::vector<s16> bass = Encode(GenerateSine(40.0f), H, H);
  const std::vector<s16> treble = Encode(GenerateSine(2000.0f), H, H);

  // Disabled leaves the 5.1 LFE channel silent.
  for (const std::vector<s16>* stereo : {&bass, &treble})
  {
    const std::vector<s16> out = Decode(*stereo, AudioSurroundMode::Surround51, false, false);
    for (u32 i = 0; i < NUM_FRAMES; i++)
      ASSERT_EQ(out[i * 6 + CH51_LFE], 0);
  }

  // Low frequencies pass, high frequencies don't.
  const std::vector<double> bass_power = ChannelPower(Decode(bass, AudioSurroundMode::Surround51, true, false), 6);
  const std::vector<double> treble_power = ChannelPower(Decode(treble, AudioSurroundMode::Surround51, true, false), 6);
  EXPECT_NEAR(ToDB(bass_power[CH51_LFE], bass_power[CH51_C]), -3.0, 1.0);
  EXPECT_LT(ToDB(treble_power[CH51_LFE], treble_power[CH51_C]), -45.0);

  // Quadraphonic with LFE goes in the third channel.
  static constexpr u32 QUAD_LFE = 2;
  const std::vector<double> quad_power = ChannelPower(Decode(bass, AudioSurroundMode::Quadraphonic, true, false), 5);
  EXPECT_NEAR(ToDB(quad_power[QUAD_LFE], quad_power[CHQUAD_FL] * 2.0), -3.0, 1.0);
  EXPECT_LT(ToDB(quad_power[3], quad_power[CHQUAD_FL]), -40.0);
  EXPECT_LT(ToDB(quad_power[4], quad_power[CHQUAD_FL]), -40.0);
}

TEST(AudioMatrixDecoder, HardRightPolarity)
{
  // A quiet left channel crossing zero moves the axis across the +/-90 degree wrap, which must not flip FR's polarity.
  static constexpr u32 FLIP_FRAMES = SAMPLE_RATE / 20;
  static constexpr float EPSILON = 0.002f;
  const std::vector<float> noise = GenerateNoise(11);
  std::vector<float> left(NUM_FRAMES);
  for (u32 i = 0; i < NUM_FRAMES; i++)
    left[i] = noise[i] * (((i / FLIP_FRAMES) & 1u) ? -EPSILON : EPSILON);

  const std::vector<s16> stereo = Encode(left, noise);
  const std::vector<s16> out = Decode(stereo, AudioSurroundMode::Surround51, false, false);
  u32 errors = 0;
  for (u32 i = SETTLE_FRAMES; i < NUM_FRAMES; i++)
  {
    const float expected = static_cast<float>(stereo[i * 2 + 1]) / std::numbers::sqrt2_v<float>;
    errors += static_cast<u32>(std::abs(static_cast<float>(out[i * 6 + CH51_FR]) - expected) > 64.0f);
  }
  EXPECT_EQ(errors, 0u);
}

TEST(AudioMatrixDecoder, DualMonoHeadroom)
{
  // Loud centred content is steered to a single speaker, which must not clip.
  static constexpr float AMPLITUDE = 0.95f;
  std::vector<float> sine(NUM_FRAMES);
  for (u32 i = 0; i < NUM_FRAMES; i++)
    sine[i] = AMPLITUDE * std::sin(2.0f * std::numbers::pi_v<float> * 440.0f * static_cast<float>(i) / SAMPLE_RATE);

  const std::vector<s16> out = Decode(Encode(sine, sine), AudioSurroundMode::Surround51, false, false);
  s32 peak = 0;
  for (u32 i = SETTLE_FRAMES; i < NUM_FRAMES; i++)
    peak = std::max(peak, std::abs(static_cast<s32>(out[i * 6 + CH51_C])));
  EXPECT_LT(peak, 32767);
  EXPECT_NEAR(peak, AMPLITUDE * 32767.0f, 0.01f * 32767.0f);
}

TEST(AudioMatrixDecoder, MixedSources)
{
  // Simultaneous equal-power centre and surround have no dominant direction, so without ambience both mostly stay in
  // the fronts. This is a limitation of broadband steering, the test only guards against it getting worse.
  static constexpr float H = std::numbers::sqrt2_v<float> * 0.5f;
  const std::vector<float> centre = GenerateNoise(12);
  const std::vector<float> surround = GenerateNoise(13);
  std::vector<float> left(NUM_FRAMES), right(NUM_FRAMES);
  for (u32 i = 0; i < NUM_FRAMES; i++)
  {
    left[i] = H * (centre[i] + surround[i]);
    right[i] = H * (centre[i] - surround[i]);
  }

  const std::vector<s16> stereo = Encode(left, right);
  const std::vector<double> power = ChannelPower(Decode(stereo, AudioSurroundMode::Surround51, false, false), 6);
  const double front = (power[CH51_FL] + power[CH51_FR]) * 0.5;
  EXPECT_LT(ToDB(power[CH51_C], front), -30.0);
  EXPECT_LT(ToDB(power[CH51_BL], front), -30.0);
  EXPECT_LT(ToDB(power[CH51_BR], front), -30.0);

  // Ambience sends the surround part to the rears, without pulling the centre out of the fronts.
  const std::vector<s16> out = Decode(stereo, AudioSurroundMode::Surround51, false, true);
  const std::vector<double> ambience_power = ChannelPower(out, 6);
  EXPECT_LT(ToDB(ambience_power[CH51_C], front), -30.0);
  EXPECT_NEAR(ToDB(ambience_power[CH51_BL], front), -9.0, 1.0);
  EXPECT_NEAR(ToDB(ambience_power[CH51_BR], front), -9.0, 1.0);

  // Check the rears are the surround source, not the centre.
  const auto correlation = [&out](u32 channel, const std::vector<float>& source) {
    double xy = 0.0, xx = 0.0, yy = 0.0;
    for (u32 i = SETTLE_FRAMES; i < NUM_FRAMES; i++)
    {
      const double x = static_cast<double>(out[i * 6 + channel]);
      const double y = static_cast<double>(source[i]);
      xy += x * y;
      xx += x * x;
      yy += y * y;
    }
    return xy / std::sqrt(xx * yy);
  };
  EXPECT_GT(correlation(CH51_BL, surround), 0.95);
  EXPECT_LT(correlation(CH51_BR, surround), -0.95);
  EXPECT_NEAR(correlation(CH51_BL, centre), 0.0, 0.05);
  EXPECT_NEAR(correlation(CH51_BR, centre), 0.0, 0.05);
}

TEST(AudioMatrixDecoder, ChunkSizeIndependent)
{
  // Output should not depend on how the callback splits the stream.
  const std::vector<s16> stereo = Encode(GenerateNoise(9), GenerateNoise(10));
  const std::vector<s16> whole = Decode(stereo, AudioSurroundMode::Surround51, true, true);
  const std::vector<s16> whole_multiband = Decode(stereo, AudioSurroundMode::Surround51, true, true, true);
  for (const u32 chunk_size : {1u, 7u, 256u, 1023u})
  {
    SCOPED_TRACE(chunk_size);
    EXPECT_EQ(Decode(stereo, AudioSurroundMode::Surround51, true, true, false, chunk_size), whole);
    EXPECT_EQ(Decode(stereo, AudioSurroundMode::Surround51, true, true, true, chunk_size), whole_multiband);
  }
}
