// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "common/types.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

class Error;

enum class AudioBackend : u8
{
  Null,
  Cubeb,
  SDL,
#ifdef _WIN32
  XAudio2,
#endif
  Count
};

/// Speaker layout of the output, channels are interleaved in this order.
enum class AudioChannelLayout : u8
{
  Stereo,          // FL FR
  Quadraphonic,    // FL FR BL BR
  QuadraphonicLFE, // FL FR LFE BL BR
  Surround51,      // FL FR C LFE BL BR
  Count
};

class AudioStreamSource
{
public:
  using SampleType = s16;

  virtual void ReadFrames(SampleType* samples, u32 num_frames) = 0;
};

class AudioStream
{
public:
  using SampleType = AudioStreamSource::SampleType;

  static constexpr AudioBackend DEFAULT_BACKEND = AudioBackend::Cubeb;

  struct DeviceInfo
  {
    std::string name;
    std::string display_name;
    u32 minimum_latency_frames;

    DeviceInfo(std::string name_, std::string display_name_, u32 minimum_latency_);
    ~DeviceInfo();
  };

  virtual ~AudioStream();

  static std::optional<AudioBackend> ParseBackendName(std::string_view str);
  static const char* GetBackendName(AudioBackend backend);
  static const char* GetBackendDisplayName(AudioBackend backend);

  static u32 FramesToMS(u32 sample_rate, u32 frames);

  /// Returns the number of interleaved channels in the specified layout.
  static u32 GetChannelCount(AudioChannelLayout layout);

  /// Scales samples by the specified volume, in percent.
  static void ApplyVolume(SampleType* samples, u32 num_samples, u32 volume);

  /// Returns a list of available driver names for the specified backend.
  static std::vector<std::pair<std::string, std::string>> GetDriverNames(AudioBackend backend);

  /// Returns a list of available output devices for the specified backend and driver.
  static std::vector<DeviceInfo> GetOutputDevices(AudioBackend backend, std::string_view driver, u32 sample_rate);

  /// Creates an audio stream with the specified parameters.
  static std::unique_ptr<AudioStream> CreateStream(AudioBackend backend, u32 sample_rate, AudioChannelLayout layout,
                                                   u32 output_latency_frames, bool output_latency_minimal,
                                                   std::string_view driver_name, std::string_view device_name,
                                                   AudioStreamSource* source, bool auto_start, Error* error);

  /// Starts the stream, allowing it to request data.
  virtual bool Start(Error* error) = 0;

  /// Temporarily pauses the stream, preventing it from requesting data.
  virtual bool Stop(Error* error) = 0;

protected:
  AudioStream();

private:
  static std::vector<std::pair<std::string, std::string>> GetCubebDriverNames();
  static std::vector<DeviceInfo> GetCubebOutputDevices(std::string_view driver, u32 sample_rate);
  static std::unique_ptr<AudioStream> CreateCubebAudioStream(u32 sample_rate, AudioChannelLayout layout,
                                                             u32 output_latency_frames, bool output_latency_minimal,
                                                             std::string_view driver_name, std::string_view device_name,
                                                             AudioStreamSource* source, bool auto_start, Error* error);
  static std::unique_ptr<AudioStream> CreateSDLAudioStream(u32 sample_rate, AudioChannelLayout layout,
                                                           u32 output_latency_frames, bool output_latency_minimal,
                                                           AudioStreamSource* source, bool auto_start, Error* error);
#ifdef _WIN32
  static std::vector<DeviceInfo> GetXAudio2OutputDevices(u32 sample_rate);
  static std::unique_ptr<AudioStream> CreateXAudio2AudioStream(u32 sample_rate, AudioChannelLayout layout,
                                                               u32 output_latency_frames, bool output_latency_minimal,
                                                               std::string_view device_name, AudioStreamSource* source,
                                                               bool auto_start, Error* error);
#endif
};
