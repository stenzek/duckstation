// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include <memory>
#include <string>
#include <tuple>
#include <utility>

class Error;
class CDImage;
class StateWrapper;
class GSVector2i;

namespace CDROM {

bool Initialize(std::unique_ptr<CDImage> disc, DiscRegion disc_region, std::string_view serial, std::string_view title,
                std::string_view save_title, Error* error);
void Shutdown();
void Reset();
bool DoState(StateWrapper& sw);
bool DoMemoryState(StateWrapper& sw);

bool HasMedia();
const std::string& GetMediaPath();
u32 GetCurrentSubImage();
const CDImage* GetMedia();
DiscRegion GetDiscRegion();

bool InsertMedia(std::unique_ptr<CDImage>& media, DiscRegion region, std::string_view serial, std::string_view title,
                 std::string_view save_title, Error* error);
std::unique_ptr<CDImage> RemoveMedia(bool for_disc_swap);
bool PrecacheMedia();
bool HasNonStandardOrReplacementSubQ();

// nullopt = automatic
void SetLidState(bool manual_control, bool manual_state);

void CPUClockChanged(u32 old_numerator, u32 old_denominator, bool old_active);

// I/O
u8 ReadRegister(u32 offset);
void WriteRegister(u32 offset, u8 value);
void DMARead(u32* words, u32 word_count);

// Render statistics debug window.
void DrawDebugWindow(float scale);

void UpdateReadaheadSectors();
void DisableReadSpeedup();

/// Reads a frame from the audio FIFO, used by the SPU. Writes left/right samples, sign-extended to 32 bits.
/// Output parameter rather than return value, because GSVector2i is returned in GPRs on SysV.
void GetAudioFrame(GSVector2i* frame);

} // namespace CDROM
