// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "common/small_string.h"
#include "common/thirdparty/SmallVector.h"
#include "common/types.h"

#include <array>

class GPUBackend;

struct PerformanceStat
{
  const char* label;
  TinyString value;
};

/// List of statistics to display in the performance overlay.
struct PerformanceStatList : llvm::SmallVector<PerformanceStat, 16>
{
};

namespace PerformanceCounters {

inline constexpr u32 NUM_FRAME_TIME_SAMPLES = 152;
using FrameTimeHistory = std::array<float, NUM_FRAME_TIME_SAMPLES>;

float GetFPS();
float GetVPS();
float GetEmulationSpeed();
float GetAverageFrameTime();
float GetMinimumFrameTime();
float GetMaximumFrameTime();
float GetCoreThreadUsage();
float GetCoreThreadAverageTime();
float GetVideoThreadUsage();
float GetVideoThreadAverageTime();
float GetGPUUsage();
float GetGPUAverageTime();

/// Both histories share the same position, which is the oldest sample. Samples which haven't been recorded are zero.
const FrameTimeHistory& GetFrameTimeHistory();
const FrameTimeHistory& GetGameFPSHistory();
u32 GetFrameTimeHistoryPos();

void Clear();
void Reset();
void Update(GPUBackend* gpu, u32 frame_number, u32 internal_frame_number);
void AccumulateGPUTime();

} // namespace PerformanceCounters

namespace Host {

/// Called when performance metrics are updated, approximately once a second.
void OnPerformanceCountersUpdated(const GPUBackend* gpu_backend);

} // namespace Host
