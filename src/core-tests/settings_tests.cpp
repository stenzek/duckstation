// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "core/core.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/ini_settings_interface.h"
#include "util/input_manager.h"

#include <gtest/gtest.h>

#include <limits>
#include <tuple>

TEST(Settings, LoadUsesDefaultsAndClamps)
{
  INISettingsInterface si;
  si.SetUIntValue(Settings::DISPLAY_SECTION_NAME, "ScreenshotQuality", 500);
  si.SetUIntValue(Settings::GPU_SECTION_NAME, "ResolutionScale", 0);
  si.SetStringValue(Settings::GPU_SECTION_NAME, "Renderer", "NotARenderer");

  Settings s;
  s.Load(si, si);
  EXPECT_EQ(s.display_screenshot_quality, 100);
  EXPECT_TRUE(s.gpu_automatic_resolution_scale);
  EXPECT_EQ(s.gpu_renderer, Settings::DEFAULT_GPU_RENDERER);
  EXPECT_EQ(s.gpu_multisamples, 1);
}

// Overclock ratios are reduced, so large numerators can't overflow the SPU's tick divider.
TEST(Settings, LoadReducesOverclockRatio)
{
  for (const auto [numerator, denominator, expected_numerator, expected_denominator] :
       {std::tuple<u32, u32, u32, u32>{16777216, 16777216, 1, 1},
        {30000000, 10000000, 3, 1},
        {16777217, 16777216, 1, 1},
        {4000000000u, 3000000000u, 4, 3},
        {1, 10000000, 1, 10},
        {5, 100, 1, 10}})
  {
    SCOPED_TRACE(numerator);
    INISettingsInterface si;
    si.SetBoolValue(Settings::CPU_SECTION_NAME, "OverclockEnable", true);
    si.SetUIntValue(Settings::CPU_SECTION_NAME, "OverclockNumerator", numerator);
    si.SetUIntValue(Settings::CPU_SECTION_NAME, "OverclockDenominator", denominator);

    Settings s;
    s.Load(si, si);
    EXPECT_EQ(s.cpu_overclock_numerator, expected_numerator);
    EXPECT_EQ(s.cpu_overclock_denominator, expected_denominator);
    EXPECT_LE(static_cast<u64>(s.cpu_overclock_numerator) * 768,
              static_cast<u64>(std::numeric_limits<TickCount>::max()));
  }
}

TEST(Settings, LoadNegativeUnsignedUsesDefault)
{
  INISettingsInterface si;
  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "BufferMS", -1);
  si.SetIntValue(Settings::GPU_SECTION_NAME, "ResolutionScale", -1);

  Settings s;
  s.Load(si, si);
  EXPECT_EQ(s.audio_buffer_ms, Settings::DEFAULT_AUDIO_BUFFER_MS);
  EXPECT_EQ(s.gpu_resolution_scale, 1);

  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "BufferMS", 0);
  s.Load(si, si);
  EXPECT_EQ(s.audio_buffer_ms, 10);
}

TEST(Settings, LoadControllerLayer)
{
  INISettingsInterface si, controller_si;
  si.SetStringValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode", "BothPorts");
  controller_si.SetStringValue(Settings::CONTROLLER_PORTS_SECTION_NAME, "MultitapMode", "Port1Only");

  Settings s;
  s.Load(si, controller_si);
  EXPECT_EQ(s.multitap_mode, MultitapMode::Port1Only);
}

TEST(Settings, ClearRemovesOnlySettingsKeys)
{
  INISettingsInterface si;
  si.SetUIntValue(Settings::GPU_SECTION_NAME, "ResolutionScale", 4);
  si.SetBoolValue(Settings::INTERFACE_SECTION_NAME, "InhibitScreensaver", false);
  si.SetStringValue("Pad1", "Type", "DigitalController");
  si.SetStringValue("Pad1", "Up", "Keyboard/Up");
  si.SetStringValue("GameList", "RecursivePaths", "/games");

  SettingsClearer clearer(si, SettingFlags::None);
  Settings().Serialize(clearer);
  EXPECT_FALSE(si.ContainsValue(Settings::GPU_SECTION_NAME, "ResolutionScale"));
  EXPECT_FALSE(si.ContainsValue(Settings::INTERFACE_SECTION_NAME, "InhibitScreensaver"));
  EXPECT_FALSE(si.ContainsValue("Pad1", "Type"));
  EXPECT_TRUE(si.ContainsValue("Pad1", "Up"));
  EXPECT_TRUE(si.ContainsValue("GameList", "RecursivePaths"));
}

TEST(Settings, ClearKeepsUserPreferences)
{
  INISettingsInterface si;
  si.SetBoolValue(Settings::INTERFACE_SECTION_NAME, "StartPaused", true);
  si.SetBoolValue(Settings::INTERFACE_SECTION_NAME, "ShowDebugMenu", true);
  si.SetStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName", "Foo");

  SettingsClearer clearer(si, SettingFlags::UserPreference);
  System::SerializeSettings(clearer);
  EXPECT_FALSE(si.ContainsValue(Settings::INTERFACE_SECTION_NAME, "StartPaused"));
  EXPECT_TRUE(si.ContainsValue(Settings::INTERFACE_SECTION_NAME, "ShowDebugMenu"));
  EXPECT_FALSE(si.ContainsValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName"));
}

TEST(Settings, CopyChangedCopiesPresentKeys)
{
  INISettingsInterface src, dst;
  src.SetUIntValue(Settings::GPU_SECTION_NAME, "ResolutionScale", 4);
  src.SetBoolValue(Settings::INTERFACE_SECTION_NAME, "InhibitScreensaver", false);
  src.SetStringValue("Pad1", "Type", "DigitalController");
  dst.SetUIntValue(Settings::GPU_SECTION_NAME, "Multisamples", 8);
  dst.SetBoolValue(Settings::INTERFACE_SECTION_NAME, "SaveStateOnExit", false);
  dst.SetStringValue("Cheats", "Enable", "Foo");

  Core::CopyGlobalSettings(dst, src, false, false);

  // Present in global settings: copied.
  EXPECT_EQ(dst.GetUIntValue(Settings::GPU_SECTION_NAME, "ResolutionScale", 0), 4u);

  // Not present in global settings: removed, so the game uses the global value.
  EXPECT_FALSE(dst.ContainsValue(Settings::GPU_SECTION_NAME, "Multisamples"));

  // Not applicable to games: left untouched.
  EXPECT_FALSE(dst.ContainsValue(Settings::INTERFACE_SECTION_NAME, "InhibitScreensaver"));
  EXPECT_FALSE(dst.ContainsValue("Pad1", "Type"));
  EXPECT_FALSE(dst.GetBoolValue(Settings::INTERFACE_SECTION_NAME, "SaveStateOnExit", true));

  // Not a setting at all: left untouched.
  EXPECT_TRUE(dst.ContainsValue("Cheats", "Enable"));
}

TEST(Settings, CopyOptionalGroups)
{
  INISettingsInterface src;
  src.SetStringValue("MediaCapture", "VideoCodec", "foo");
  src.SetStringValue("MediaCapture", "FilenameFormat", "bar");
  src.SetStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName", "Foo");
  src.SetBoolValue("PostProcessing", "Enabled", true);
  src.SetUIntValue("PostProcessing", "StageCount", 1);
  src.SetStringValue("PostProcessing/Stage1", "ShaderName", "A");

  INISettingsInterface dst;
  dst.SetStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "ImagePath", "x.png");
  dst.SetUIntValue("PostProcessing", "StageCount", 2);
  dst.SetStringValue("PostProcessing/Stage1", "ShaderName", "B");
  dst.SetStringValue("PostProcessing/Stage1", "Strength", "1.0");
  dst.SetStringValue("PostProcessing/Stage2", "ShaderName", "C");

  // Not requested: left untouched.
  Core::CopyGlobalSettings(dst, src, false, false);
  EXPECT_FALSE(dst.ContainsValue("MediaCapture", "VideoCodec"));
  EXPECT_FALSE(dst.ContainsValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName"));
  EXPECT_TRUE(dst.ContainsValue(Settings::BORDER_OVERLAY_SECTION_NAME, "ImagePath"));
  EXPECT_EQ(dst.GetStringValue("PostProcessing/Stage1", "ShaderName"), "B");

  Core::CopyGlobalSettings(dst, src, true, true);
  EXPECT_EQ(dst.GetStringValue("MediaCapture", "VideoCodec"), "foo");
  EXPECT_FALSE(dst.ContainsValue("MediaCapture", "FilenameFormat"));
  EXPECT_EQ(dst.GetStringValue(Settings::BORDER_OVERLAY_SECTION_NAME, "PresetName"), "Foo");
  EXPECT_FALSE(dst.ContainsValue(Settings::BORDER_OVERLAY_SECTION_NAME, "ImagePath"));
  EXPECT_TRUE(dst.GetBoolValue("PostProcessing", "Enabled", false));
  EXPECT_EQ(dst.GetUIntValue("PostProcessing", "StageCount", 0), 1u);
  EXPECT_EQ(dst.GetStringValue("PostProcessing/Stage1", "ShaderName"), "A");
  EXPECT_FALSE(dst.ContainsValue("PostProcessing/Stage1", "Strength"));
  EXPECT_FALSE(dst.ContainsValue("PostProcessing/Stage2", "ShaderName"));
}

TEST(Settings, DefaultControllerConfigOnlyWritesBindings)
{
  INISettingsInterface si;
  si.SetStringValue("Pad1", "Type", "DigitalController");
  si.SetStringValue("Pad2", "Type", "DigitalController");
  si.SetStringValue("Pad2", "Up", "Keyboard/Up");

  Settings::SetDefaultControllerConfig(si);
  EXPECT_TRUE(si.ContainsValue("Pad1", "Up"));
  EXPECT_TRUE(si.ContainsValue("Pad1", "LUp"));
  EXPECT_FALSE(si.ContainsValue("Pad1", "Type"));
  EXPECT_FALSE(si.ContainsValue("Pad2", "Up"));
  EXPECT_FALSE(si.ContainsValue("Pad2", "Type"));

  Settings s;
  s.Load(si, si);
  EXPECT_EQ(s.controller_types[0], Settings::DEFAULT_CONTROLLER_1_TYPE);
  EXPECT_EQ(s.controller_types[1], Settings::DEFAULT_CONTROLLER_2_TYPE);
}

TEST(Settings, CopyConfigurationOnlyCopiesPresentControllerTypes)
{
  INISettingsInterface src, dst;
  src.SetStringValue("Pad1", "LUp", "Keyboard/W");
  src.SetStringValue("Pad2", "Type", "DigitalController");
  dst.SetStringValue("Pad1", "Type", "DigitalController");

  InputManager::CopyConfiguration(&dst, src, true, false, true, false);
  EXPECT_FALSE(dst.ContainsValue("Pad1", "Type"));
  EXPECT_EQ(dst.GetStringValue("Pad1", "LUp"), "Keyboard/W");
  EXPECT_EQ(dst.GetStringValue("Pad2", "Type"), "DigitalController");
}

TEST(Settings, ParseDisplayAspectRatio)
{
  EXPECT_EQ(Settings::ParseDisplayAspectRatio("16:9"), (DisplayAspectRatio{16, 9}));
  EXPECT_EQ(Settings::ParseDisplayAspectRatio("16 : 9"), (DisplayAspectRatio{16, 9}));
  EXPECT_FALSE(Settings::ParseDisplayAspectRatio("16:9junk").has_value());
  EXPECT_FALSE(Settings::ParseDisplayAspectRatio("16junk:9").has_value());
  EXPECT_FALSE(Settings::ParseDisplayAspectRatio("16:").has_value());
  EXPECT_FALSE(Settings::ParseDisplayAspectRatio("0:9").has_value());
}

TEST(Settings, DisplayScalingAndFMVScalingAreIndependent)
{
  INISettingsInterface si;
  si.SetStringValue(Settings::DISPLAY_SECTION_NAME, "Scaling", "Lanczos");
  si.SetStringValue(Settings::DISPLAY_SECTION_NAME, "Scaling24Bit", "EdgeDirected");

  Settings s;
  s.Load(si, si);
  EXPECT_EQ(s.display_scaling, DisplayScalingMode::Lanczos);
  EXPECT_EQ(s.display_scaling_24bit, DisplayScalingMode::EdgeDirected);
  EXPECT_STREQ(Settings::GetDisplayScalingName(s.display_scaling_24bit), "EdgeDirected");

  si.DeleteValue(Settings::DISPLAY_SECTION_NAME, "Scaling24Bit");
  s.Load(si, si);
  EXPECT_EQ(s.display_scaling, DisplayScalingMode::Lanczos);
  EXPECT_EQ(s.display_scaling_24bit, Settings::DEFAULT_DISPLAY_SCALING);
}

TEST(Settings, LoadAudioStreamSettings)
{
  INISettingsInterface si;
  si.SetStringValue(Settings::AUDIO_SECTION_NAME, "StretchMode", "Resample");
  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "BufferMS", 80);
  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "OutputLatencyMS", 35);
  si.SetBoolValue(Settings::AUDIO_SECTION_NAME, "OutputLatencyMinimal", true);
  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "StretchSequenceLengthMS", 40);
  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "StretchSeekWindowMS", 25);
  si.SetIntValue(Settings::AUDIO_SECTION_NAME, "StretchOverlapMS", 12);
  si.SetBoolValue(Settings::AUDIO_SECTION_NAME, "StretchUseQuickSeek", true);
  si.SetBoolValue(Settings::AUDIO_SECTION_NAME, "StretchUseAAFilter", true);
  si.SetStringValue(Settings::AUDIO_SECTION_NAME, "SurroundMode",
                    AudioMatrixDecoder::GetModeName(AudioSurroundMode::Surround51));
  si.SetBoolValue(Settings::AUDIO_SECTION_NAME, "SurroundLFE", true);
  si.SetBoolValue(Settings::AUDIO_SECTION_NAME, "SurroundRearAmbience", true);
  si.SetBoolValue(Settings::AUDIO_SECTION_NAME, "SurroundMultiBand", true);

  Settings s;
  s.Load(si, si);
  EXPECT_EQ(s.audio_stretch_mode, AudioStretchMode::Resample);
  EXPECT_EQ(s.audio_buffer_ms, 80);
  EXPECT_EQ(s.audio_output_latency_ms, 35);
  EXPECT_TRUE(s.audio_output_latency_minimal);
  EXPECT_EQ(s.audio_stretch_sequence_length_ms, 40);
  EXPECT_EQ(s.audio_stretch_seekwindow_ms, 25);
  EXPECT_EQ(s.audio_stretch_overlap_ms, 12);
  EXPECT_TRUE(s.audio_stretch_use_quickseek);
  EXPECT_TRUE(s.audio_stretch_use_aa_filter);
  EXPECT_EQ(s.audio_surround_mode, AudioSurroundMode::Surround51);
  EXPECT_TRUE(s.audio_surround_lfe);
  EXPECT_TRUE(s.audio_surround_rear_ambience);
  EXPECT_TRUE(s.audio_surround_multiband);
}

TEST(Settings, AudioStretchModeNames)
{
  // Off is stored as "None".
  EXPECT_STREQ(Settings::GetAudioStretchModeName(AudioStretchMode::Off), "None");
  EXPECT_FALSE(Settings::ParseAudioStretchMode("Off").has_value());

  for (u32 i = 0; i < static_cast<u32>(AudioStretchMode::Count); i++)
  {
    const AudioStretchMode mode = static_cast<AudioStretchMode>(i);
    EXPECT_EQ(Settings::ParseAudioStretchMode(Settings::GetAudioStretchModeName(mode)), mode);
  }
}
