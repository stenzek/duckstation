// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "system.h"

#include <functional>
#include <span>

class GPUBackend;
struct GPUBackendFramePresentationParameters;
enum class MediaCaptureMode : u8;

namespace System {

/// Memory save states - only for internal use. Data is a slice of the buffer shared by all states.
struct MemorySaveState
{
  std::span<u8> state_data;
  std::unique_ptr<GPUTexture> vram_texture;
  std::span<u8> gpu_state_data;
  u32 state_size;
  u32 gpu_state_size;
};

/// Slot value used when no rewind screenshot should be captured for a frame.
inline constexpr u32 INVALID_REWIND_SLOT = 0xFFFFFFFFu;

/// Renders the current display to the screenshot of the specified rewind slot.
/// The readback is deferred. NOTE: Must be called on the video thread.
void SaveRewindScreenshot(u32 slot);

bool IsRunaheadActive();
void IncrementFrameNumber();
void IncrementInternalFrameNumber();
void FrameDone();

/// Exits CPU execution if the system has been paused/stopped/interrupted. Call after pumping messages mid-frame.
void CheckForAndExitExecution();

/// Returns true if vsync should be used.
GPUVSyncMode GetEffectiveVSyncMode();
PresentSkipMode GetEffectivePresentSkipMode();

/// Retrieves timing information for frame presentation on the GPU thread.
/// Returns false if this frame should not be presented or the command buffer flushed.
bool GetFramePresentationParameters(GPUBackendFramePresentationParameters* frame);

/// Call when host display size changes.
void RenderWindowResized();

/// Updates the internal GTE aspect ratio. Use with "match display" aspect ratio setting.
void UpdateGTEAspectRatio();

/// Updates the resolution scale when it is set to automatic.
void UpdateAutomaticResolutionScale();

/// Recreates the GPU backend, preserving VRAM. enable_2mb_vram keeps the current VRAM size if not set.
void RecreateGPU(GPURenderer renderer, std::optional<bool> enable_2mb_vram = std::nullopt);

/// Called on card read/write, handles fast forwarding.
void OnMemoryCardAccessed();

/// Called when a data sector is delivered to the CPU, used for fast forward while loading.
void OnCDROMDataSectorRead();

/// Immediately terminates the virtual machine, no state is saved.
void AbnormalShutdown(const std::string_view reason);

/// Called on process startup, as early as possible.
bool AllocatePersistentMemory(Error* error);

/// Called on process shutdown.
void ReleasePersistentMemory();

/// Loads global settings.
void LoadSettings(bool display_osd_messages);

} // namespace System

namespace Host {

/// Called after settings are updated.
void OnSettingsReloaded();

/// Called when the VM is starting initialization, but has not been completed yet.
void OnSystemStarting();

/// Called when the VM is created.
void OnSystemStarted(const std::string& disc_path, const std::string& game_serial, const std::string& game_name,
                     GameHash game_hash, const std::string& exe_override);

/// Called when the VM is shutting down.
void OnSystemStopping();

/// Called when the VM is shut down or destroyed.
void OnSystemDestroyed();

/// Called when the VM is paused.
void OnSystemPaused();

/// Called when the VM is resumed after being paused.
void OnSystemResumed();

/// Called when the VM abnormally exits because an error has occurred, and it cannot continue.
void OnSystemAbnormalShutdown(const std::string_view reason);

/// Provided by the host; called when the running game or executable override changes.
void OnSystemGameChanged(const std::string& disc_path, const std::string& game_serial, const std::string& game_name,
                         GameHash game_hash, const std::string& exe_override);

/// Provided by the host; called when the undo save state availability changes.
void OnSystemUndoStateAvailabilityChanged(bool available, u64 timestamp);

/// Called when media capture starts/stops.
void OnMediaCaptureStarted(MediaCaptureMode mode);
void OnMediaCaptureStopped();

/// Called when the serial port starts/stops being a link cable server or client. The peer may not be connected.
void OnLinkCableStarted(SIOLinkMode mode);
void OnLinkCableStopped();

/// Provided by the host, called once per frame at guest vsync with wait_until = 0.
/// If wait_until is non-zero, blocks until at least one event is processed or wait_until (in Timer ticks) is reached.
/// Wakeup precision is that of the host event loop, so the caller should do a final precise sleep if needed.
void PumpMessagesOnCoreThread(u64 wait_until = 0);

/// Requests a specific display window size.
void RequestResizeHostDisplay(s32 width, s32 height);

} // namespace Host
