// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "common/types.h"

class StateWrapper;
struct PerformanceStatList;
struct Settings;

namespace SIO {

void Initialize();
void Shutdown();
void Reset();
bool DoState(StateWrapper& sw);
bool DoMemoryState(StateWrapper& sw);
void RescheduleAfterStateLoad();
void UpdateSettings(const Settings& old_settings);

/// Returns true if a link cable peer or raw TCP client is connected. Safe to call from the video thread.
bool IsLinkConnected();

/// Returns the transfer rates for the OSD, for use when connected. Should be called on the video thread.
void GetLinkStats(PerformanceStatList& stats);

/// Returns true if the port is a link cable server or client, or a raw TCP server, even if the peer isn't
/// connected.
bool IsLinkCableActive();

u32 ReadRegister(u32 offset, u32 read_size);
void WriteRegister(u32 offset, u32 value);

void DrawDebugStateWindow(float scale);

} // namespace SIO
