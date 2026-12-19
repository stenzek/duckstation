// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once
#include "common/types.h"

// Physical memory addresses are 32-bits wide
using PhysicalMemoryAddress = u32;
using VirtualMemoryAddress = u32;

enum class MemoryAccessType : u32
{
  Read,
  Write
};
enum class MemoryAccessSize : u32
{
  Byte,
  HalfWord,
  Word
};

using TickCount = s32;
using GlobalTicks = u64;
using GameHash = u64;

enum class ConsoleRegion : u8
{
  Auto,
  NTSC_J,
  NTSC_U,
  PAL,
  Count
};

enum class DiscRegion : u8
{
  NTSC_J, // SCEI
  NTSC_U, // SCEA
  PAL,    // SCEE
  Other,
  NonPS1,
  Count
};

enum class CPUExecutionMode : u8
{
  Interpreter,
  CachedInterpreter,
  Recompiler,
  Count
};

enum class PGXPMode : u8
{
  Disabled,
  Memory,
  CPU
};

enum class GPURenderer : u8
{
  Automatic,
#ifdef _WIN32
  HardwareD3D11,
  HardwareD3D12,
#endif
#ifdef __APPLE__
  HardwareMetal,
#endif
#ifdef ENABLE_VULKAN
  HardwareVulkan,
#endif
#ifdef ENABLE_OPENGL
  HardwareOpenGL,
#endif
  Software,
  Null, // Drops all commands, used for benchmarking. Not shown in the UI.

  Count,
  VisibleCount = Null,
};

enum class DisplayDeinterlacingMode : u8
{
  Disabled,
  Weave,
  Blend,
  Adaptive,
  Progressive,
  Count
};

enum class GPUTextureFilter : u8
{
  Nearest,
  Bilinear,
  BilinearBinAlpha,
  JINC2,
  JINC2BinAlpha,
  MonotonicCubic,
  MonotonicCubicBinAlpha,
  AdaptiveDiagonal,
  AdaptiveDiagonalBinAlpha,
  DCCI,
  DCCIBinAlpha,
  xBR,
  xBRBinAlpha,
  SharpBilinear,
  Scale2x,
  Scale3x,
  MMPX,
  MMPXEnhanced,
  MMPXAdvanced,
  Count
};

enum class GPUDitheringMode : u8
{
  Unscaled,
  UnscaledShaderBlend,
  Scaled,
  ScaledShaderBlend,
  TrueColor,
  TrueColorFull,

  MaxCount,
};

enum class GPUDownsampleMode : u8
{
  Disabled,
  Box,
  Adaptive,
  Count
};

enum class GPUWireframeMode : u8
{
  Disabled,
  OverlayWireframe,
  OnlyWireframe,
  Count,
};

enum class GPULineDetectMode : u8
{
  Disabled,
  Quads,
  BasicTriangles,
  AggressiveTriangles,
  Count
};

enum class GPUPGXPDepthNormalizationMode : u8
{
  Automatic,
  Disabled,
  DepthBufferOnly,
  Always,
  Count
};

enum class GPUDumpCompressionMode : u8
{
  Disabled,
  ZstLow,
  ZstDefault,
  ZstHigh,
  XZLow,
  XZDefault,
  XZHigh,
  MaxCount
};

enum class DisplayCropMode : u8
{
  None,
  Overscan,
  OverscanUncorrected,
  Borders,
  BordersUncorrected,
  MaxCount
};

enum class DisplayFineCropMode : u8
{
  None,
  VideoResolution,
  InternalResolution,
  WindowResolution,
  MaxCount
};

enum class DisplayAlignment : u8
{
  LeftOrTop,
  Center,
  RightOrBottom,
  Count
};

enum class DisplayRotation : u8
{
  Normal,
  Rotate90,
  Rotate180,
  Rotate270,
  Count
};

enum class DisplayScalingMode : u8
{
  Nearest,
  NearestInteger,
  BilinearSmooth,
  BilinearHybrid,
  BilinearSharp,
  BilinearInteger,
  Lanczos,
  EdgeDirected,
  Count
};

enum class DisplayScreenshotMode : u8
{
  ScreenResolution,
  InternalResolution,
  UncorrectedInternalResolution,
  Count
};

enum class DisplayScreenshotFormat : u8
{
  PNG,
  JPEG,
  WebP,
  Count
};

enum class CaptureFileNameFormat : u8
{
  Timestamp,
  TitleAndTimestamp,
  TimestampInFolder,
  TitleAndTimestampInFolder,
  Count
};

enum class PresentSkipMode : u8
{
  Disabled,
  WhenVSyncBlocks,
  Always,
};

enum class NotificationLocation : u8
{
  TopLeft,
  TopCenter,
  TopRight,
  BottomLeft,
  BottomCenter,
  BottomRight,
  MaxCount
};

enum class AchievementChallengeIndicatorMode : u8
{
  Disabled,
  PersistentIcon,
  TemporaryIcon,
  Notification,

  MaxCount
};

enum class AchievementProgressIndicatorMode : u8
{
  Disabled,
  Icon,
  IconAndTitle,

  MaxCount
};

enum class ControllerType : u8
{
  None,
  DigitalController,
  AnalogController,
  AnalogJoystick,
  GunCon,
  PlayStationMouse,
  NeGcon,
  NeGconRumble,
  Justifier,
  PopnController,
  DDGoController,
  JogCon,
  Count
};

enum class MemoryCardType : u8
{
  None,
  Shared,
  PerGame,
  PerGameTitle,
  PerGameFileTitle,
  NonPersistent,
  Count
};

enum class MultitapMode : u8
{
  Disabled,
  Port1Only,
  Port2Only,
  BothPorts,
  Count
};

enum : u32
{
  NUM_CONTROLLER_AND_CARD_PORTS = 8,
  NUM_MULTITAPS = 2,
  NUM_CONTROLLER_AND_CARD_PORTS_PER_MULTITAP = NUM_CONTROLLER_AND_CARD_PORTS / NUM_MULTITAPS,
};

enum class CPURAMSize : u8
{
  Default,            // 2MB
  Expanded4MB,        // 4MB
  Expanded4MBForced,  // 4MB, all RAM mapped regardless of RAM_SIZE
  Expanded8MB,        // 8MB
  Expanded8MBForced,  // 8MB, all RAM mapped regardless of RAM_SIZE
  Expanded16MB,       // 16MB
  Expanded16MBForced, // 16MB, all RAM mapped regardless of RAM_SIZE
  Count,
};

enum class GPUVRAMSize : u8
{
  Default,           // 1MB
  Expanded2MB,       // 2MB
  Expanded2MBForced, // 2MB, upper bank addressable regardless of GP1(09h)
  Count,
};

enum class CPUFastmemMode : u8
{
  Disabled,
  MMap,
  LUT,
  Count
};

enum class CDROMMechaconVersion : u8
{
  VC0A,
  VC0B,
  VC1A,
  VC1B,
  VD1,
  VC2,
  VC1,
  VC2J,
  VC2A,
  VC2B,
  VC3A,
  VC3B,
  VC3C,

  Count,
};

enum class SaveStateCompressionMode : u8
{
  Uncompressed,
  DeflateLow,
  DeflateDefault,
  DeflateHigh,
  ZstLow,
  ZstDefault,
  ZstHigh,
  XZLow,
  XZDefault,
  XZHigh,

  Count,
};

enum class ForceVideoTimingMode : u8
{
  Disabled,
  NTSC,
  PAL,
  NTSC120,
  PAL100,

  Count,
};

enum class SettingOverrideMode : u8
{
  Automatic,
  Enabled,
  Disabled,

  Count,
};

enum class PIODeviceType : u8
{
  None,
  XplorerCart,
  MaxCount,
};

enum class AudioStretchMode : u8
{
  Off,
  Resample,
  TimeStretch,
  Count
};

enum class SIOLinkMode : u8
{
  OnDemand, // No cable, until a session is started from the UI.
  Loopback,
  TTY, // Bytes sent are written to the log.
  Server,
  Client,
  RawServer, // Bytes are exchanged with any TCP client as-is, without any synchronization.
  MaxCount,
};

struct DisplayAspectRatio
{
  s16 numerator;
  s16 denominator;

  static constexpr DisplayAspectRatio Auto() { return {0, 0}; }
  static constexpr DisplayAspectRatio Stretch() { return {-1, -1}; }
  static constexpr DisplayAspectRatio PAR1_1() { return {-1, 0}; }

  ALWAYS_INLINE bool operator==(const DisplayAspectRatio& rhs) const
  {
    return (std::memcmp(this, &rhs, sizeof(DisplayAspectRatio)) == 0);
  }
  ALWAYS_INLINE bool operator!=(const DisplayAspectRatio& rhs) const
  {
    return (std::memcmp(this, &rhs, sizeof(DisplayAspectRatio)) != 0);
  }
  ALWAYS_INLINE bool IsValid() const { return (numerator > 0 && denominator > 0); }
};
