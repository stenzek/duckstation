// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "cpu_types.h"
#include "gte_types.h"
#include "types.h"

#include "common/bitfield.h"
#include "common/bitset.h"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class StateWrapper;
class SmallStringBase;

namespace CPU {

enum : VirtualMemoryAddress
{
  RESET_VECTOR = UINT32_C(0xBFC00000)
};
enum : PhysicalMemoryAddress
{
  SCRATCHPAD_ADDR = UINT32_C(0x1F800000),
  SCRATCHPAD_ADDR_MASK = UINT32_C(0x7FFFFC00),
  SCRATCHPAD_OFFSET_MASK = UINT32_C(0x000003FF),
  SCRATCHPAD_SIZE = UINT32_C(0x00000400),
  ICACHE_SIZE = UINT32_C(0x00001000),
  ICACHE_SLOTS = ICACHE_SIZE / sizeof(u32),
  ICACHE_LINE_SIZE = 16,
  ICACHE_LINES = ICACHE_SIZE / ICACHE_LINE_SIZE,
  ICACHE_WORDS_PER_LINE = ICACHE_SLOTS / ICACHE_LINES,
  ICACHE_TAG_ADDRESS_MASK = 0xFFFFFFF0u,
  ICACHE_INVALID_BITS = 0x0Fu,
};

union CacheControl
{
  u32 bits;

  BitField<u32, bool, 0, 1> lock_mode;
  BitField<u32, bool, 1, 1> invalidate_mode;
  BitField<u32, bool, 2, 1> tag_test_mode;
  BitField<u32, bool, 3, 1> dcache_scratchpad;
  BitField<u32, bool, 7, 1> dcache_enable;
  BitField<u32, u8, 8, 2> icache_fill_size; // actually dcache? icache always fills to 16 bytes
  BitField<u32, bool, 11, 1> icache_enable;
};

struct PGXPValue
{
  float x;
  float y;
  float z;
  u32 value;
  u32 flags;

  ALWAYS_INLINE void Validate(u32 psxval)
  {
    // Mismatches are rare in CPU mode. Writing flags every time makes the next read of them wait for the store.
    if (value != psxval) [[unlikely]]
      flags = 0;
  }

  ALWAYS_INLINE float GetValidX(u32 psxval) const
  {
    return (flags & 1) ? x : static_cast<float>(static_cast<s16>(psxval));
  }
  ALWAYS_INLINE float GetValidY(u32 psxval) const
  {
    return (flags & 2) ? y : static_cast<float>(static_cast<s16>(psxval >> 16));
  }
};

struct State
{
  // Memory save states copy everything up to using_debug_dispatcher as a block, so it has to be plain data.
  // ticks the CPU has executed
  u32 downcount = 0;
  u32 pending_ticks = 0;
  u32 gte_completion_tick = 0;
  u32 muldiv_completion_tick = 0;

  Registers regs = {};
  Cop0Registers cop0_regs = {};

  u32 pc = 0;  // at execution time: the address of the next instruction to execute (already fetched)
  u32 npc = 0; // at execution time: the address of the next instruction to fetch

  // address of the instruction currently being executed
  Instruction current_instruction = {};
  u32 current_instruction_pc = 0;
  bool current_instruction_in_branch_delay_slot = false;
  bool current_instruction_was_branch_taken = false;
  bool next_instruction_is_branch_delay_slot = false;
  bool branch_was_taken = false;
  bool exception_raised = false;
  bool bus_error = false;

  // load delays
  Reg load_delay_reg = Reg::count;
  Reg next_load_delay_reg = Reg::count;
  u32 load_delay_value = 0;
  u32 next_load_delay_value = 0;

  Instruction next_instruction = {};
  CacheControl cache_control{0};

  // GTE registers are stored here so we can access them on ARM with a single instruction
  GTE::Regs gte_regs = {};

  // 5 bytes of padding here on x64
  bool using_interpreter = false;
  bool using_debug_dispatcher = false;
  bool watchpoint_hit = false; // Recompiler should leave the block after the current load/store.

  void* fastmem_base = nullptr;
  void*** memory_handlers = nullptr;

  // Memory save states also copy everything from here up to pgxp_gpr as a block.
  // scratchpad and icache tags are kept near the start, so that recompilers can use short immediate offsets
  std::array<u8, SCRATCHPAD_SIZE> scratchpad = {};

  std::array<u32, ICACHE_LINES> icache_tags = {};
  std::array<u32, ICACHE_LINES * ICACHE_WORDS_PER_LINE> icache_data = {};

  // Memory save states copy all of the PGXP registers as a block.
  PGXPValue pgxp_gpr[static_cast<u8>(Reg::count)] = {};
  PGXPValue pgxp_cop0[32] = {};
  PGXPValue pgxp_gte[64] = {};

  // Words which may have a read or write breakpoint, see GetWatchpointBitmapIndex().
  static constexpr u32 WATCHPOINT_BITMAP_BITS = 4096;
  BitSet<WATCHPOINT_BITMAP_BITS> watchpoint_bitmap = {};

  static constexpr u32 GPRRegisterOffset(u32 index) { return OFFSETOF(State, regs.r) + (sizeof(u32) * index); }
  static constexpr u32 GTERegisterOffset(u32 index) { return OFFSETOF(State, gte_regs.r32) + (sizeof(u32) * index); }
};

extern State g_state;

void Initialize();
void Shutdown();
void Reset();
bool DoState(StateWrapper& sw);
bool DoMemoryState(StateWrapper& sw);
void ClearICache();
void InvalidateICacheAt(VirtualMemoryAddress address);
void InvalidICacheRange(VirtualMemoryAddress start, VirtualMemoryAddress end);
void InvalidateICacheForRAM(PhysicalMemoryAddress address, u32 size);
CPUExecutionMode GetCurrentExecutionMode();
bool UpdateDebugDispatcherFlag();
void UpdateMemoryPointers();

/// Executes interpreter loop.
void Execute();

// Forces an early exit from the CPU dispatcher.
[[noreturn]] void ExitExecution();

ALWAYS_INLINE Registers& GetRegs()
{
  return g_state.regs;
}

ALWAYS_INLINE u32 GetPendingTicks()
{
  return g_state.pending_ticks;
}
ALWAYS_INLINE void ResetPendingTicks()
{
  g_state.gte_completion_tick =
    (g_state.pending_ticks < g_state.gte_completion_tick) ? (g_state.gte_completion_tick - g_state.pending_ticks) : 0;
  g_state.muldiv_completion_tick = (g_state.pending_ticks < g_state.muldiv_completion_tick) ?
                                     (g_state.muldiv_completion_tick - g_state.pending_ticks) :
                                     0;
  g_state.pending_ticks = 0;
}
ALWAYS_INLINE void AddPendingTicks(TickCount ticks)
{
  g_state.pending_ticks += static_cast<u32>(ticks);
}

// state helpers
ALWAYS_INLINE bool InUserMode()
{
  return g_state.cop0_regs.sr.KUc;
}
ALWAYS_INLINE bool InKernelMode()
{
  return !g_state.cop0_regs.sr.KUc;
}

// Memory reads variants which do not raise exceptions.
// These methods do not support writing to MMIO addresses with side effects, and are
// thus safe to call from the UI thread in debuggers, for example.
bool SafeReadMemoryByte(VirtualMemoryAddress addr, u8* value);
bool SafeReadMemoryHalfWord(VirtualMemoryAddress addr, u16* value);
bool SafeReadMemoryWord(VirtualMemoryAddress addr, u32* value);
bool SafeReadMemoryCString(VirtualMemoryAddress addr, SmallStringBase* value, u32 max_length = 1024);
bool SafeReadMemoryBytes(VirtualMemoryAddress addr, void* data, u32 length);
bool SafeWriteMemoryByte(VirtualMemoryAddress addr, u8 value);
bool SafeWriteMemoryHalfWord(VirtualMemoryAddress addr, u16 value);
bool SafeWriteMemoryWord(VirtualMemoryAddress addr, u32 value);
bool SafeWriteMemoryBytes(VirtualMemoryAddress addr, const void* data, u32 length);
bool SafeWriteMemoryBytes(VirtualMemoryAddress addr, const std::span<const u8> data);
bool SafeZeroMemoryBytes(VirtualMemoryAddress addr, u32 length);

// External IRQs
void SetIRQRequest(bool state);

void DisassembleAndPrint(u32 addr);
void DisassembleAndLog(u32 addr);
void DisassembleAndPrint(u32 addr, u32 instructions_before, u32 instructions_after);

// Write to CPU execution log file.
void WriteToExecutionLog(const char* format, ...) PRINTFLIKE(1, 2);

// Trace Routines
bool IsTraceEnabled();
void StartTrace();
void StopTrace();

// Breakpoint types - execute => breakpoint, read/write => watchpoints
enum class BreakpointType : u8
{
  Execute,
  Read,
  Write,
  Count
};

// Breakpoint callback actions
enum class BreakpointCallbackAction : u8
{
  Continue,
  Pause,
  Remove,
};

// Breakpoint callback invoked before pausing. If the callback returns false, the breakpoint will be removed.
using BreakpointCallback = BreakpointCallbackAction (*)(BreakpointType type, VirtualMemoryAddress pc,
                                                        VirtualMemoryAddress memaddr);

struct Breakpoint
{
  VirtualMemoryAddress address;
  BreakpointCallback callback;
  u32 number;
  u32 hit_count;
  BreakpointType type;
  bool auto_clear;
  bool enabled;
};

using BreakpointList = std::vector<Breakpoint>;

// Breakpoints
const char* GetBreakpointTypeName(BreakpointType type);
const char* GetBreakpointTypeDisplayName(BreakpointType type);
std::optional<BreakpointType> ParseBreakpointTypeName(std::string_view sv);
bool HasAnyBreakpoints(bool include_execute);
bool HasBreakpointAtAddress(BreakpointType type, VirtualMemoryAddress address);
bool HasExecutionBreakpointInRange(VirtualMemoryAddress start_pc, u32 num_instructions);
BreakpointList CopyBreakpointList(bool include_auto_clear = false, bool include_callbacks = false);
bool AddBreakpoint(BreakpointType type, VirtualMemoryAddress address, bool auto_clear = false, bool enabled = true);
bool AddBreakpointWithCallback(BreakpointType type, VirtualMemoryAddress address, BreakpointCallback callback);
bool SetBreakpointEnabled(BreakpointType type, VirtualMemoryAddress address, bool enabled);
bool RemoveBreakpoint(BreakpointType type, VirtualMemoryAddress address);
void ClearBreakpoints(bool include_auto_clear = false, bool include_callbacks = false);
bool AddStepOverBreakpoint();
bool AddStepOutBreakpoint(u32 max_instructions_to_search = 1000);
void SetSingleStepFlag();

// Debug register introspection
struct DebuggerRegisterListEntry
{
  const char* name;
  u32* value_ptr;
};

inline constexpr u32 NUM_DEBUGGER_REGISTER_LIST_ENTRIES = 103;
extern const std::array<DebuggerRegisterListEntry, NUM_DEBUGGER_REGISTER_LIST_ENTRIES> g_debugger_register_list;

// Debugger events, calls Host::ReportDebuggerEvent()
enum class DebuggerEvent : u8
{
  Message,
  BreakpointHit,
};

} // namespace CPU

namespace Host {

/// Debugger feedback.
void ReportDebuggerEvent(CPU::DebuggerEvent event, std::string_view message);

} // namespace Host
