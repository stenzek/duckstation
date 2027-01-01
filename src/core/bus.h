// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include "common/bitset.h"

#include <array>
#include <optional>
#include <span>
#include <string_view>

class Error;

class StateWrapper;

namespace Bus {

enum : u32
{
  RAM_BASE = 0x00000000,
  RAM_DEFAULT_SIZE = 0x200000,
  RAM_DEFAULT_MASK = RAM_DEFAULT_SIZE - 1,
  RAM_MAX_SIZE = 0x1000000,
  RAM_MAX_MASK = RAM_MAX_SIZE - 1,
  EXP1_BASE = 0x1F000000,
  EXP1_SIZE = 0x800000,
  EXP1_MASK = EXP1_SIZE - 1,
  HW_BASE = 0x1F801000,
  HW_SIZE = 0x1000,
  MEMCTRL_BASE = 0x1F801000,
  MEMCTRL_SIZE = 0x40,
  MEMCTRL_MASK = MEMCTRL_SIZE - 1,
  PAD_BASE = 0x1F801040,
  PAD_SIZE = 0x10,
  PAD_MASK = PAD_SIZE - 1,
  SIO_BASE = 0x1F801050,
  SIO_SIZE = 0x10,
  SIO_MASK = SIO_SIZE - 1,
  MEMCTRL2_BASE = 0x1F801060,
  MEMCTRL2_SIZE = 0x10,
  MEMCTRL2_MASK = MEMCTRL2_SIZE - 1,
  INTC_BASE = 0x1F801070,
  INTC_SIZE = 0x10,
  INTERRUPT_CONTROLLER_MASK = INTC_SIZE - 1,
  DMA_BASE = 0x1F801080,
  DMA_SIZE = 0x80,
  DMA_MASK = DMA_SIZE - 1,
  TIMERS_BASE = 0x1F801100,
  TIMERS_SIZE = 0x40,
  TIMERS_MASK = TIMERS_SIZE - 1,
  CDROM_BASE = 0x1F801800,
  CDROM_SIZE = 0x10,
  CDROM_MASK = CDROM_SIZE - 1,
  GPU_BASE = 0x1F801810,
  GPU_SIZE = 0x10,
  GPU_MASK = GPU_SIZE - 1,
  MDEC_BASE = 0x1F801820,
  MDEC_SIZE = 0x10,
  MDEC_MASK = MDEC_SIZE - 1,
  SPU_BASE = 0x1F801C00,
  SPU_SIZE = 0x400,
  SPU_MASK = SPU_SIZE - 1,
  SIO2_BASE = 0x1F808000,
  SIO2_SIZE = 0x1000,
  SIO2_MASK = SIO2_SIZE - 1,
  EXP2_BASE = 0x1F802000,
  EXP2_SIZE = 0x2000,
  EXP2_MASK = EXP2_SIZE - 1,
  EXP3_BASE = 0x1FA00000,
  EXP3_SIZE = 0x200000,
  EXP3_MASK = EXP3_SIZE - 1,
  BIOS_BASE = 0x1FC00000,
  BIOS_SIZE = 0x80000,
  BIOS_MIRROR_SIZE = 0x400000,
  BIOS_MASK = 0x7FFFF,
};

enum : u32
{
  MEMCTRL_REG_COUNT = 9
};

enum : TickCount
{
  RAM_READ_TICKS = 6
};

enum : u32
{
  RAM_MAX_CODE_PAGE_COUNT = RAM_MAX_SIZE / MIN_HOST_PAGE_SIZE,

  MEMORY_LUT_PAGE_SIZE = 4096,
  MEMORY_LUT_PAGE_SHIFT = 12,
  MEMORY_LUT_PAGE_MASK = MEMORY_LUT_PAGE_SIZE - 1,

  // Top level of the LUT has a pointer for each 1MB region, to an array of handlers for each 4KB page.
  MEMORY_LUT_REGION_SHIFT = 20,
  MEMORY_LUT_REGION_PAGES = 1 << (MEMORY_LUT_REGION_SHIFT - MEMORY_LUT_PAGE_SHIFT),
  MEMORY_LUT_REGION_PAGE_MASK = MEMORY_LUT_REGION_PAGES - 1,

  FASTMEM_LUT_PAGE_SIZE = 4096,
  FASTMEM_LUT_PAGE_MASK = FASTMEM_LUT_PAGE_SIZE - 1,
  FASTMEM_LUT_PAGE_SHIFT = 12,
  FASTMEM_LUT_SIZE = 0x100000,              // 0x100000000 >> 12
  FASTMEM_LUT_SLOTS = FASTMEM_LUT_SIZE * 2, // [isc]
};

#ifdef ENABLE_MMAP_FASTMEM
// Fastmem region size is 4GB to cover the entire 32-bit address space.
inline constexpr size_t FASTMEM_ARENA_SIZE = UINT64_C(0x100000000);
#endif

struct Globals
{
  u8* ram;             // 2MB-16MB RAM
  u8* unprotected_ram; // RAM without page protection, use for debugger access.
  u8* bios;            // 512K BIOS ROM
  u32 ram_size;        // Active size of RAM.
  u32 ram_mapped_size; // Maximum mapped address for RAM, determined by RAM size register.
  u32 ram_mask;        // Active address bits for RAM.

  BitSet<RAM_MAX_CODE_PAGE_COUNT> ram_code_bits;

  // Save states copy all of the access times as a block.
  std::array<TickCount, 3> exp1_access_time;
  std::array<TickCount, 3> exp2_access_time;
  std::array<TickCount, 3> bios_access_time;
  std::array<TickCount, 3> cdrom_access_time;
  std::array<TickCount, 3> spu_access_time;
};

} // namespace Bus

extern Bus::Globals g_bus;

namespace Bus {

bool AllocateMemory(bool export_shared_memory, Error* error);
void ReleaseMemory();

/// Frees and re-allocates the memory map for the process.
/// This should be called when shared memory exports are enabled.
bool ReallocateMemoryMap(bool export_shared_memory, Error* error);

/// Cleans up/deletes the shared memory object for this process.
/// Should be called when the process crashes, to avoid leaking.
void CleanupMemoryMap();

void Initialize();
void Shutdown();
void Reset();
bool DoState(StateWrapper& sw);

/// Updates the mapped RAM range from the RAM size register and settings.
void UpdateMappedRAMSize();

using MemoryReadHandler = u32 (*)(VirtualMemoryAddress address);
using MemoryWriteHandler = void (*)(VirtualMemoryAddress, u32);

void*** GetMemoryHandlers(bool isolate_cache);

template<typename FP>
ALWAYS_INLINE_RELEASE FP* OffsetHandlerArray(void** region_handlers, MemoryAccessSize size, MemoryAccessType type)
{
  return reinterpret_cast<FP*>(
    region_handlers + (((static_cast<size_t>(size) * 2) + static_cast<size_t>(type)) * MEMORY_LUT_REGION_PAGES));
}

void* GetFastmemBase(bool isc);
const u8* GetLUTFastmemScratchpadSentinel();
void RemapFastmemViews();
bool CanUseFastmemForAddress(VirtualMemoryAddress address);

/// Returns true if the address specified is writable (RAM).
ALWAYS_INLINE bool IsRAMAddress(PhysicalMemoryAddress address)
{
  return (address < RAM_MAX_SIZE);
}

/// Returns the code page index for a RAM address.
ALWAYS_INLINE u32 GetRAMCodePageIndex(PhysicalMemoryAddress address)
{
  return (address & g_bus.ram_mask) >> HOST_PAGE_SHIFT;
}

/// Returns true if the specified page contains code.
ALWAYS_INLINE bool IsRAMCodePage(u32 index)
{
  return g_bus.ram_code_bits[index];
}

/// Returns the number of RAM code pages for the current memory size.
ALWAYS_INLINE u32 GetRAMCodePageCount()
{
  return (g_bus.ram_size >> HOST_PAGE_SHIFT);
}

/// Returns the available RAM size.
ALWAYS_INLINE u32 GetUnmirroredRAMSize()
{
  return (g_bus.ram_mapped_size < g_bus.ram_size) ? g_bus.ram_mapped_size : g_bus.ram_size;
}

/// Flags a RAM region as code, so we know when to invalidate blocks.
void SetRAMCodePage(u32 index);

/// Unflags a RAM region as code, the code cache will no longer be notified when writes occur.
void ClearRAMCodePage(u32 index);

/// Clears all code bits for RAM regions.
void ClearRAMCodePageFlags();

/// Returns true if the specified address is in a code page.
bool IsCodePageAddress(PhysicalMemoryAddress address);

/// Returns true if the range specified overlaps with a code page.
bool HasCodePagesInRange(PhysicalMemoryAddress start_address, u32 size);

/// Returns the number of cycles stolen by DMA RAM access.
ALWAYS_INLINE TickCount GetDMARAMTickCount(u32 word_count)
{
  // DMA is using DRAM Hyper Page mode, allowing it to access DRAM rows at 1 clock cycle per word (effectively around
  // 17 clks per 16 words, due to required row address loading, probably plus some further minimal overload due to
  // refresh cycles). This is making DMA much faster than CPU memory accesses (CPU DRAM access takes 1 opcode cycle
  // plus 6 waitstates, ie. 7 cycles in total).
  return static_cast<TickCount>(word_count + ((word_count + 15) / 16));
}

/// Returns a pointer to the cycle count for a non-RAM memory access.
const TickCount* GetMemoryAccessTimePtr(PhysicalMemoryAddress address, MemoryAccessSize size);

enum class MemoryRegion
{
  RAM,
  EXP1,
  Scratchpad,
  BIOS,
  VRAM,
  SPURAM,
  Count
};

std::optional<MemoryRegion> GetMemoryRegionForAddress(PhysicalMemoryAddress address);
PhysicalMemoryAddress GetMemoryRegionStart(MemoryRegion region);
PhysicalMemoryAddress GetMemoryRegionEnd(MemoryRegion region);
bool IsMemoryRegionWritable(MemoryRegion region);
u8* GetMemoryRegionPointer(MemoryRegion region);
std::optional<PhysicalMemoryAddress> SearchMemory(PhysicalMemoryAddress start_address, const u8* pattern,
                                                  const u8* mask, u32 pattern_length);

// TTY Logging.
void AddTTYCharacter(char ch);
void AddTTYString(std::string_view str);

/// Injects a PS-EXE into memory at its specified load location. If set_pc is set, execution will be redirected.
bool InjectExecutable(std::span<const u8> buffer, bool set_pc, Error* error);

} // namespace Bus
