// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "bus.h"
#include "cpu_types.h"

class Error;

namespace CPU::CodeCache {

/// Returns true if any recompiler is in use.
bool IsUsingRecompiler();

/// Returns true if any recompiler and fastmem is in use.
bool IsUsingFastmem();

/// Allocates resources, call once at startup.
bool ProcessStartup(Error* error);

/// Frees resources, call once at shutdown.
void ProcessShutdown();

/// Runs the system.
[[noreturn]] void Execute();

/// Commits code storage and sets up the lookup tables, call on system initialization.
bool Initialize(Error* error);

/// Flushes the code cache, forcing all blocks to be recompiled.
void Reset();

/// Free all non-persistent resources for the code cache.
void Shutdown();

/// Invalidates all blocks which are in the range of the specified code page.
void InvalidateBlocksWithPageIndex(u32 page_index);

/// Invalidates all blocks in the cache.
void InvalidateAllRAMBlocks();

/// Sends blocks containing the specified address to the interpreter if they have an execution breakpoint, or back to
/// their recompiled code if they no longer do. Call after changing a breakpoint. Address bits not in mask are ignored.
void UpdateBlocksWithBreakpoint(VirtualMemoryAddress address, u32 mask);

/// Sets the address and mask of the COP0 execution breakpoint, and updates blocks if it changed. Zero mask disables it.
void SetCop0Breakpoint(u32 address, u32 mask);

/// Allows code in a RAM range without blocks to be compiled again, after it becomes mapped.
void ResetRAMDispatchRange(PhysicalMemoryAddress start, PhysicalMemoryAddress end);

} // namespace CPU::CodeCache
