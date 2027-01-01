// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "bus.h"
#include "cpu_code_cache_private.h"
#include "cpu_core.h"
#include "cpu_core_private.h"
#include "cpu_disasm.h"
#include "host.h"
#include "settings.h"
#include "system.h"
#include "timing_event.h"

#include "util/page_fault_handler.h"

#include "common/align.h"
#include "common/assert.h"
#include "common/error.h"
#include "common/intrin.h"
#include "common/log.h"
#include "common/memmap.h"

#if defined(__APPLE__) && defined(CPU_ARCH_ARM64)
#include <pthread.h> // pthread_jit_write_protect_np()
#endif

LOG_CHANNEL(CodeCache);

// Enable dumping of recompiled block code size statistics.
// #define DUMP_CODE_SIZE_STATS 1

#ifdef ENABLE_RECOMPILER
#include "cpu_recompiler.h"
#endif

#ifdef ENABLE_RECOMPILER_SIMULATOR
#include "cpu_recompiler_simulator.h"
#endif

#include <atomic>
#include <map>
#include <unordered_map>

#if 0
// Only needed for LogCurrentState()
#include <zlib.h>
#endif

namespace CPU::CodeCache {

using BackpatchMap = std::map<void*, LoadstoreBackpatchInfo, std::less<>>;
using PageProtectionArray = std::array<PageProtectionInfo, Bus::RAM_MAX_CODE_PAGE_COUNT>;
using BlockInstructionInfoPair = std::pair<Instruction, InstructionInfo>;
using BlockInstructionList = std::vector<BlockInstructionInfoPair>;

// Switch to manual protection if we invalidate more than 4 times within 60 frames.
// Fall blocks back to interpreter if we compile them 10 times within 15 frames. Some games only patch code for a short
// time, e.g. every second frame of the first-person view transition in Vagrant Story, and there's no way back.
// The page normally switches to manual protection first, so a block which is constantly getting mutated also adds
// checks to the rest of the page.
static constexpr u32 RECOMPILE_COUNT_FOR_INTERPRETER_FALLBACK = 10;
static constexpr u32 RECOMPILE_FRAMES_FOR_INTERPRETER_FALLBACK = 15;
static constexpr u32 INVALIDATE_COUNT_FOR_MANUAL_PROTECTION = 4;
static constexpr u32 INVALIDATE_FRAMES_FOR_MANUAL_PROTECTION = 60;

#if defined(CPU_ARCH_ARM32)
// Use a smaller code buffer size on AArch32 to have a better chance of being in range.
static constexpr u32 RECOMPILER_CODE_CACHE_SIZE = 16 * 1024 * 1024;
static constexpr u32 RECOMPILER_FAR_CODE_CACHE_SIZE = 4 * 1024 * 1024;
#else
static constexpr u32 RECOMPILER_CODE_CACHE_SIZE = 48 * 1024 * 1024;
static constexpr u32 RECOMPILER_FAR_CODE_CACHE_SIZE = 16 * 1024 * 1024;
#endif

// On Linux ARM32/ARM64, we use a dedicated section in the ELF for storing code. This is because without
// ASLR, or on certain ASLR offsets, the sbrk() heap ends up immediately following the text/data sections,
// which means there isn't a large enough gap to fit within range on ARM32.
#if defined(__linux__) && (defined(CPU_ARCH_ARM32) || defined(CPU_ARCH_ARM64))
#define USE_CODE_BUFFER_SECTION 1

// Amount of the near/far code to allocate on startup, to avoid page faults when first writing to it.
static constexpr u32 NEAR_CODE_PREFAULT_SIZE = 4 * 1024 * 1024;
static constexpr u32 FAR_CODE_PREFAULT_SIZE = 256 * 1024;
#endif

/// JIT write protect for Apple Silicon. Needs to be called prior to writing to any RWX pages.
#if defined(__APPLE__) && defined(CPU_ARCH_ARM64)
#define NEEDS_JIT_WRITE_PROTECT 1
#endif

static void AllocateLUTs();
static void DeallocateLUTs();
static void AllocateLUTTable(u32 table);
static void ResetCodeLUT();
static void SetCodeLUT(u32 pc, const void* function);
static bool HasBreakpointInBlock(const Block* block);
static void SetBlockDispatch(Block* block);
static void UpdateBlockDispatchInTable(u32 table);
static void InvalidateBlock(Block* block, BlockState new_state);
static void ClearBlocks();

static bool IsInCodeBuffer(const void* pc);

static Block* LookupBlock(u32 pc);
static Block* CreateBlock(u32 pc, const BlockInstructionList& instructions, const BlockMetadata& metadata);
static bool IsBlockCodeCurrent(const Block* block);
static bool RevalidateBlock(Block* block);
static PageProtectionMode GetProtectionModeForPC(u32 pc);
static PageProtectionMode GetProtectionModeForBlock(const Block* block);
static bool ReadBlockInstructions(u32 start_pc, BlockInstructionList* instructions, BlockMetadata* metadata,
                                  bool* was_failed_instruction_fetch);
static void DetectVWaitIdleLoop(u32 start_pc, u32 pc, BlockInstructionList* instructions, BlockMetadata* metadata);
static void FillBlockRegInfo(Block* block);
static void CopyRegInfo(InstructionInfo* dst, const InstructionInfo* src);
static void SetRegAccess(InstructionInfo* inst, Reg reg, bool write);
static void AddBlockToPageList(Block* block);
static void RemoveBlockFromPageList(Block* block);
static void AddBlockToTableList(Block* block);
static void RemoveBlockFromTableList(Block* block);

static Block* CreateCachedInterpreterBlock(u32 pc);
[[noreturn]] static void ExecuteCachedInterpreter();
template<PGXPMode pgxp_mode>
[[noreturn]] static void ExecuteCachedInterpreterImpl();

static void BacklinkBlocks(u32 pc, const void* dst);
static void UnlinkBlockExits(Block* block);
static bool CommitCodeBuffer();
static void ResetCodeBuffer();
static void JITWriteProtect(bool enabled);

static void CompileASMFunctions();
static bool CompileBlock(Block* block);
static PageFaultHandler::HandlerResult HandleFastmemException(void* exception_pc, void* fault_address, bool is_write);
static void BackpatchLoadStore(BackpatchMap::iterator iter, FastmemFaultFlags type);
static void BackpatchLaterLoadStores(const Block* block, BackpatchMap::iterator iter, FastmemFaultFlags type,
                                     u32 offset);
static void RemoveBackpatchInfoForRange(const void* host_code, u32 size);

namespace {
struct Locals
{
  const void** lut_unallocated_table = nullptr; // Code table shared by all slots without a table.
  std::vector<u8*> lut_chunks;                  // Backing storage for tables, allocated on demand.
  u32 lut_tables_used = 0;                      // Number of tables handed out from the chunks.

  BlockLinkMap block_links;
  BackpatchMap fastmem_backpatch_info;
  std::unordered_map<u32, FastmemFaultFlags> fastmem_faulting_pcs;

  // for compiling - reuse to avoid allocations
  BlockInstructionList block_instructions;

  u8* code_ptr = nullptr;
  u8* free_code_ptr = nullptr;
  u32 code_size = 0;
  u32 code_used = 0;

  u8* far_code_ptr = nullptr;
  u8* free_far_code_ptr = nullptr;
  u32 far_code_size = 0;
  u32 far_code_used = 0;

#ifndef USE_CODE_BUFFER_SECTION
  u8* code_buffer_ptr = nullptr;
#endif

  std::atomic_flag in_page_fault_handler = ATOMIC_FLAG_INIT;

#ifdef NEEDS_JIT_WRITE_PROTECT
  bool jit_write_protect_enabled = false;
#else
  bool code_buffer_committed = false;
#endif

  u32 cop0_breakpoint_address = 0; // COP0 breakpoint which blocks are redirected for, masked.
  u32 cop0_breakpoint_mask = 0;    // Zero if there isn't one.

#ifdef DUMP_CODE_SIZE_STATS
  u32 total_instructions_compiled = 0;
  u32 total_host_instructions_emitted = 0;
  u32 total_host_code_used_by_instructions = 0;
#endif
};
} // namespace

ALIGN_TO_CACHE_LINE static Locals s_locals;
RecompilerFunctions g_recompiler_functions;

#ifdef ENABLE_RECOMPILER_PROFILING

PerfScope MIPSPerfScope("MIPS");

#endif

// Fast map provides lookup from PC to function
// Function pointers are offset so that you don't need to subtract
ALIGN_TO_CACHE_LINE CodeLUTArray g_code_lut;
ALIGN_TO_CACHE_LINE static BlockLUTArray s_block_lut;
ALIGN_TO_CACHE_LINE static BlockListArray s_block_lists; // First block which starts in each table.
ALIGN_TO_CACHE_LINE static PageProtectionArray s_page_protection = {};

#ifdef USE_CODE_BUFFER_SECTION
#pragma clang section bss = ".jitstorage"
__attribute__((aligned(MAX_HOST_PAGE_SIZE))) static u8 s_code_buffer_storage[RECOMPILER_CODE_CACHE_SIZE];
#pragma clang section bss = ""
#endif

} // namespace CPU::CodeCache

bool CPU::CodeCache::IsUsingRecompiler()
{
  return (g_settings.cpu_execution_mode == CPUExecutionMode::Recompiler);
}

bool CPU::CodeCache::IsUsingFastmem()
{
  return (g_settings.cpu_fastmem_mode != CPUFastmemMode::Disabled);
}

bool CPU::CodeCache::IsInCodeBuffer(const void* pc)
{
#ifdef USE_CODE_BUFFER_SECTION
  return (pc >= s_code_buffer_storage && pc < (s_code_buffer_storage + RECOMPILER_CODE_CACHE_SIZE));
#else
  return (pc >= s_locals.code_buffer_ptr && pc < (s_locals.code_buffer_ptr + RECOMPILER_CODE_CACHE_SIZE));
#endif
}

bool CPU::CodeCache::ProcessStartup(Error* error)
{
#ifdef USE_CODE_BUFFER_SECTION
  const u8* module_base = static_cast<const u8*>(MemMap::GetBaseAddress());
  INFO_LOG("Using JIT buffer section of size {} at {} (0x{:X} bytes / {} MB away)", sizeof(s_code_buffer_storage),
           static_cast<void*>(s_code_buffer_storage),
           std::abs(static_cast<ptrdiff_t>(s_code_buffer_storage - module_base)),
           (std::abs(static_cast<ptrdiff_t>(s_code_buffer_storage - module_base)) + (1024 * 1024 - 1)) / (1024 * 1024));
  const bool code_buffer_allocated =
    MemMap::MemProtect(s_code_buffer_storage, RECOMPILER_CODE_CACHE_SIZE, PageProtect::ReadWriteExecute);
#else
  s_locals.code_buffer_ptr = static_cast<u8*>(MemMap::AllocateJITMemory(RECOMPILER_CODE_CACHE_SIZE));
  const bool code_buffer_allocated = (s_locals.code_buffer_ptr != nullptr);
#endif
  if (!code_buffer_allocated) [[unlikely]]
  {
    Error::SetStringView(error, "Failed to allocate code storage. The log may contain more information, you will need "
                                "to run DuckStation with -earlyconsole in the command line.");
    return false;
  }

  if (!PageFaultHandler::Install(error))
    return false;

#ifdef NEEDS_JIT_WRITE_PROTECT
  // Write protect starts enabled.
  s_locals.jit_write_protect_enabled = true;
#endif

  return true;
}

void CPU::CodeCache::ProcessShutdown()
{
  DeallocateLUTs();

#ifndef USE_CODE_BUFFER_SECTION
  MemMap::ReleaseJITMemory(s_locals.code_buffer_ptr, RECOMPILER_CODE_CACHE_SIZE);
#endif
}

void CPU::CodeCache::Reset()
{
  ClearBlocks();

  if (IsUsingRecompiler())
  {
    // Could be switching to the recompiler while the system is running.
    if (!CommitCodeBuffer()) [[unlikely]]
      Panic("Failed to commit code storage");

    ResetCodeBuffer();
    JITWriteProtect(true);
  }
}

bool CPU::CodeCache::Initialize(Error* error)
{
  if (IsUsingRecompiler() && !CommitCodeBuffer()) [[unlikely]]
  {
    Error::SetStringView(error, "Failed to commit code storage. The log may contain more information.");
    return false;
  }

  AllocateLUTs();
  Reset();
  return true;
}

void CPU::CodeCache::Shutdown()
{
  ClearBlocks();
  DeallocateLUTs();

  // Free the code memory while there's no system. MAP_JIT memory can't be remapped, so it's kept on Apple Silicon.
#ifndef NEEDS_JIT_WRITE_PROTECT
  if (!s_locals.code_buffer_committed)
    return;

#ifdef USE_CODE_BUFFER_SECTION
  MemMap::MemDiscard(s_code_buffer_storage, RECOMPILER_CODE_CACHE_SIZE);
#else
  MemMap::MemDecommit(s_locals.code_buffer_ptr, RECOMPILER_CODE_CACHE_SIZE);
#endif
  s_locals.code_buffer_committed = false;

  // Nothing left to clear in the next reset.
  s_locals.code_used = 0;
  s_locals.far_code_used = 0;
#endif
}

void CPU::CodeCache::Execute()
{
  if (IsUsingRecompiler())
  {
#ifdef ENABLE_RECOMPILER_SIMULATOR
    RecompilerSimulator::Execute(reinterpret_cast<const void*>(g_recompiler_functions.enter_recompiler),
                                 s_locals.code_buffer_ptr, s_locals.code_buffer_ptr + RECOMPILER_CODE_CACHE_SIZE);
#else
    g_recompiler_functions.enter_recompiler();
    UnreachableCode();
#endif
  }
  else
  {
    ExecuteCachedInterpreter();
  }
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MARK: - Block Management
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

namespace CPU::CodeCache {
static constexpr u32 LUT_CHUNK_SIZE = 1024 * 1024;
} // namespace CPU::CodeCache

void CPU::CodeCache::AllocateLUTs()
{
  // Unallocated table, filled by ResetCodeLUT(), since it's only dispatched by the recompiler.
  if (!s_locals.lut_unallocated_table)
  {
    s_locals.lut_unallocated_table = static_cast<const void**>(std::malloc(sizeof(const void*) * LUT_TABLE_SIZE));
    if (!s_locals.lut_unallocated_table) [[unlikely]]
      Panic("Failed to allocate code LUTs");
  }

  // Tables are allocated when the first block in them is created.
  g_code_lut.fill(s_locals.lut_unallocated_table);
  s_block_lut.fill(nullptr);
  s_locals.lut_tables_used = 0;
}

void CPU::CodeCache::DeallocateLUTs()
{
  g_code_lut.fill(nullptr);
  s_block_lut.fill(nullptr);

  std::free(s_locals.lut_unallocated_table);
  s_locals.lut_unallocated_table = nullptr;

  for (u8* chunk : s_locals.lut_chunks)
    std::free(chunk);
  s_locals.lut_chunks.clear();
  s_locals.lut_tables_used = 0;
}

void CPU::CodeCache::AllocateLUTTable(u32 table)
{
  Assert(!s_block_lut[table]);

  // The recompiler needs a code table along with the block table.
  const bool needs_code_table = IsUsingRecompiler();
  const u32 table_size = sizeof(void*) * LUT_TABLE_SIZE;
  const u32 entry_size = needs_code_table ? (table_size * 2) : table_size;
  const u32 entries_per_chunk = LUT_CHUNK_SIZE / entry_size;
  const u32 chunk_index = s_locals.lut_tables_used / entries_per_chunk;
  if (chunk_index == s_locals.lut_chunks.size())
  {
    u8* const chunk = static_cast<u8*>(std::malloc(LUT_CHUNK_SIZE));
    if (!chunk) [[unlikely]]
      Panic("Failed to allocate code LUT chunk");
    s_locals.lut_chunks.push_back(chunk);
    DEV_LOG("Allocated code LUT chunk {} for table 0x{:04X}", chunk_index, table);
  }

  u8* const entry = s_locals.lut_chunks[chunk_index] + ((s_locals.lut_tables_used % entries_per_chunk) * entry_size);
  s_locals.lut_tables_used++;

  // Chunks are reused after a reset, so they have to be cleared.
  Block** const block_table = reinterpret_cast<Block**>(entry);
  std::memset(block_table, 0, table_size);
  s_block_lut[table] = block_table;

  if (needs_code_table)
  {
    CodeLUT const code_table = reinterpret_cast<CodeLUT>(entry + table_size);
    MemsetPtrs(code_table, g_recompiler_functions.compile_or_revalidate_block, LUT_TABLE_SIZE);
    g_code_lut[table] = code_table;
  }
}

void CPU::CodeCache::ResetCodeLUT()
{
  // Blocks were cleared before this, so only the unallocated table is in use.
  DebugAssert(s_locals.lut_tables_used == 0);
  MemsetPtrs(s_locals.lut_unallocated_table, g_recompiler_functions.compile_or_revalidate_block, LUT_TABLE_SIZE);
}

void CPU::CodeCache::SetCodeLUT(u32 pc, const void* function)
{
  const u32 table = pc >> LUT_TABLE_SHIFT;
  const u32 idx = (pc & 0xFFFF) >> 2;
  if (!s_block_lut[table])
    AllocateLUTTable(table);

  DebugAssert(g_code_lut[table] != s_locals.lut_unallocated_table);
  g_code_lut[table][idx] = function;
}

CPU::CodeCache::Block* CPU::CodeCache::LookupBlock(u32 pc)
{
  const u32 table = pc >> LUT_TABLE_SHIFT;
  if (!s_block_lut[table])
    return nullptr;

  const u32 idx = (pc & 0xFFFF) >> 2;
  return s_block_lut[table][idx];
}

CPU::CodeCache::Block* CPU::CodeCache::CreateBlock(u32 pc, const BlockInstructionList& instructions,
                                                   const BlockMetadata& metadata)
{
  const u32 size = static_cast<u32>(instructions.size());
  const u32 table = pc >> LUT_TABLE_SHIFT;
  if (!s_block_lut[table])
    AllocateLUTTable(table);

  // retain from old block
  const u32 frame_number = System::GetFrameNumber();
  u32 recompile_frame = frame_number;
  u8 recompile_count = 1;

  const u32 idx = (pc & 0xFFFF) >> 2;
  Block* block = s_block_lut[table][idx];
  if (block)
  {
    // shouldn't be in the page list.. since we should come here after invalidating
    Assert(!block->next_block_in_page);

    // A switch to manual protection can recompile or extend a block without changing its existing instructions.
    if (block->protection == PageProtectionMode::WriteProtected && block->size <= size &&
        GetProtectionModeForPC(pc) == PageProtectionMode::ManualCheck && IsBlockCodeCurrent(block))
    {
      recompile_frame = block->compile_frame;
      recompile_count = block->compile_count;
    }
    else if ((frame_number - block->compile_frame) < RECOMPILE_FRAMES_FOR_INTERPRETER_FALLBACK)
    {
      recompile_frame = block->compile_frame;
      recompile_count = block->compile_count + 1;
    }

    // if it has the same number of instructions, we can reuse it
    if (block->size != size)
    {
      // TODO: allocate max size, allow shrink but not grow
      RemoveBlockFromTableList(block);
      block->~Block();
      Common::AlignedFree(block);
      block = nullptr;
    }
  }

  if (!block)
  {
    block = static_cast<Block*>(Common::AlignedMalloc(
      sizeof(Block) + (sizeof(Instruction) * size) + (sizeof(InstructionInfo) * size), alignof(Block)));
    Assert(block);
    new (block) Block();
    block->pc = pc;
    AddBlockToTableList(block);
  }

  block->size = size;
  block->host_code = nullptr;
  block->next_block_in_page = nullptr;
  block->num_exit_links = 0;
  block->state = BlockState::Valid;
  block->flags = metadata.flags;
  block->protection = GetProtectionModeForBlock(block);
  block->uncached_fetch_ticks = metadata.uncached_fetch_ticks;
  block->icache_line_count = metadata.icache_line_count;
  block->host_code_size = 0;
  block->compile_frame = recompile_frame;
  block->compile_count = recompile_count;

  // copy instructions/info
  {
    const std::pair<Instruction, InstructionInfo>* ip = instructions.data();
    Instruction* dsti = block->Instructions();
    InstructionInfo* dstii = block->InstructionsInfo();

    for (u32 i = 0; i < size; i++, ip++, dsti++, dstii++)
    {
      dsti->bits = ip->first.bits;
      *dstii = ip->second;
    }
  }

  s_block_lut[table][idx] = block;

  // if the block is being recompiled too often, leave it in the list, but don't compile it.
  if (recompile_count >= RECOMPILE_COUNT_FOR_INTERPRETER_FALLBACK)
  {
    DEV_LOG("{} recompiles in {} frames to block 0x{:08X}, not caching.", recompile_count,
            frame_number - recompile_frame, pc);
    block->size = 0;
  }

  // Blocks that wrap around the end of physical RAM should be very rare, if they happen at all, so don't cache them.
  if (AddressInRAM(pc) &&
      ((VirtualAddressToPhysical(pc) & g_bus.ram_mask) + (size * sizeof(Instruction))) > g_bus.ram_size) [[unlikely]]
  {
    DEV_LOG("Block 0x{:08X} wraps around the end of physical RAM, not caching.", pc);
    block->size = 0;
  }

  // cached interpreter creates empty blocks when falling back
  if (block->size == 0)
  {
    block->state = BlockState::FallbackToInterpreter;
    block->protection = PageProtectionMode::Unprotected;
    return block;
  }

  // populate backpropogation information for liveness queries
  FillBlockRegInfo(block);

  // add it to the tracking list for its page
  AddBlockToPageList(block);

#if 0
  SmallString disasm;
  u32 disasm_pc = block->pc;
  for (u32 i = 0; i < block->size; i++)
  {
    const Instruction* inst = block->Instructions() + i;
    const InstructionInfo* iinfo = block->InstructionsInfo() + i;
    CPU::DisassembleInstruction(&disasm, disasm_pc, inst->bits);
    DEBUG_LOG("[{} {} 0x{:08X}] {:08X} {}", iinfo->is_branch_delay_slot ? "BD" : "  ",
              iinfo->is_load_delay_slot ? "LD" : "  ", disasm_pc, inst->bits, disasm);
    disasm_pc += sizeof(Instruction);

    disasm.clear();
    for (u32 j = 0; j < static_cast<u32>(std::size(iinfo->read_reg)); j++)
    {
      if (iinfo->read_reg[j] != Reg::zero)
        disasm.append_format("{}{}", disasm.empty() ? "" : ", ", GetRegName(iinfo->read_reg[j]));
    }
    if (!disasm.empty())
      DEBUG_LOG("  Reads: {}", disasm);

    disasm.clear();
    for (u32 j = 0; j < static_cast<u32>(std::size(iinfo->reg_flags)); j++)
    {
      if (iinfo->reg_flags[j] & RI_LIVE)
        disasm.append_format("{}{}", disasm.empty() ? "" : ", ", GetRegName(static_cast<CPU::Reg>(j)));
    }
    if (!disasm.empty())
      DEBUG_LOG("  Live: {}", disasm);

    disasm.clear();
    for (u32 j = 0; j < static_cast<u32>(std::size(iinfo->reg_flags)); j++)
    {
      if (iinfo->reg_flags[j] & RI_USED)
        disasm.append_format("{}{}", disasm.empty() ? "" : ", ", GetRegName(static_cast<CPU::Reg>(j)));
    }
    if (!disasm.empty())
      DEBUG_LOG("  Used: {}", disasm);

    disasm.clear();
    for (u32 j = 0; j < static_cast<u32>(std::size(iinfo->reg_flags)); j++)
    {
      if (iinfo->reg_flags[j] & RI_LASTUSE)
        disasm.append_format("{}{}", disasm.empty() ? "" : ", ", GetRegName(static_cast<CPU::Reg>(j)));
    }
    if (!disasm.empty())
      DEBUG_LOG("  Last-Use: {}", disasm);
  }
#endif

  return block;
}

bool CPU::CodeCache::IsBlockCodeCurrent(const Block* block)
{
  // blocks shouldn't be wrapping..
  const PhysicalMemoryAddress ram_offset = VirtualAddressToPhysical(block->pc) & g_bus.ram_mask;
  DebugAssert((ram_offset + (sizeof(Instruction) * block->size)) <= g_bus.ram_size);

  // can just do a straight memcmp..
  return (std::memcmp(g_bus.ram + ram_offset, block->Instructions(), sizeof(Instruction) * block->size) == 0);
}

bool CPU::CodeCache::RevalidateBlock(Block* block)
{
  DebugAssert(block->state != BlockState::Valid);

  // The whole block must still be mapped, since the RAM window could have shrunk.
  if (block->state >= BlockState::NeedsRecompile ||
      (VirtualAddressToPhysical(block->pc) + (block->size * sizeof(Instruction))) > g_bus.ram_mapped_size)
  {
    return false;
  }

  // Protection may have changed if we didn't execute before it got invalidated again. e.g. THPS2.
  if (block->protection != GetProtectionModeForBlock(block))
    return false;

  if (!IsBlockCodeCurrent(block))
  {
    // changed, needs recompiling
    DEBUG_LOG("Block at PC {:08X} has changed and needs recompiling", block->pc);
    return false;
  }

  AddBlockToPageList(block);
  SetBlockDispatch(block);
  return true;
}

void CPU::CodeCache::AddBlockToPageList(Block* block)
{
  DebugAssert(block->size > 0);
  if (!AddressInRAM(block->pc) || block->protection != PageProtectionMode::WriteProtected)
    return;

  const u32 page_idx = block->StartPageIndex();
  PageProtectionInfo& entry = s_page_protection[page_idx];
  Bus::SetRAMCodePage(page_idx);

  if (entry.last_block_in_page)
  {
    entry.last_block_in_page->next_block_in_page = block;
    entry.last_block_in_page = block;
  }
  else
  {
    entry.first_block_in_page = block;
    entry.last_block_in_page = block;
  }
}

void CPU::CodeCache::RemoveBlockFromPageList(Block* block)
{
  DebugAssert(block->size > 0);
  if (!AddressInRAM(block->pc) || block->protection != PageProtectionMode::WriteProtected)
    return;

  const u32 page_idx = block->StartPageIndex();
  PageProtectionInfo& entry = s_page_protection[page_idx];

  // unlink from list
  Block* prev_block = nullptr;
  Block* cur_block = entry.first_block_in_page;
  while (cur_block)
  {
    if (cur_block != block)
    {
      prev_block = cur_block;
      cur_block = cur_block->next_block_in_page;
      continue;
    }

    if (prev_block)
      prev_block->next_block_in_page = cur_block->next_block_in_page;
    else
      entry.first_block_in_page = cur_block->next_block_in_page;
    if (!cur_block->next_block_in_page)
      entry.last_block_in_page = prev_block;

    cur_block->next_block_in_page = nullptr;
    break;
  }
}

void CPU::CodeCache::AddBlockToTableList(Block* block)
{
  Block*& first_block = s_block_lists[block->pc >> LUT_TABLE_SHIFT];
  block->prev_block_in_table = nullptr;
  block->next_block_in_table = first_block;
  if (first_block)
    first_block->prev_block_in_table = block;
  first_block = block;
}

void CPU::CodeCache::RemoveBlockFromTableList(Block* block)
{
  if (block->prev_block_in_table)
    block->prev_block_in_table->next_block_in_table = block->next_block_in_table;
  else
    s_block_lists[block->pc >> LUT_TABLE_SHIFT] = block->next_block_in_table;

  if (block->next_block_in_table)
    block->next_block_in_table->prev_block_in_table = block->prev_block_in_table;
}

void CPU::CodeCache::InvalidateBlocksWithPageIndex(u32 index)
{
  DebugAssert(index < Bus::RAM_MAX_CODE_PAGE_COUNT);
  Bus::ClearRAMCodePage(index);

  BlockState new_block_state = BlockState::Invalidated;
  PageProtectionInfo& ppi = s_page_protection[index];

  const u32 frame_number = System::GetFrameNumber();
  const u32 frame_delta = frame_number - ppi.invalidate_frame;
  ppi.invalidate_count++;

  if (frame_delta >= INVALIDATE_FRAMES_FOR_MANUAL_PROTECTION)
  {
    ppi.invalidate_count = 1;
    ppi.invalidate_frame = frame_number;
  }
  else if (ppi.invalidate_count > INVALIDATE_COUNT_FOR_MANUAL_PROTECTION)
  {
    DEV_LOG("{} invalidations in {} frames to page {} [0x{:08X} -> 0x{:08X}], switching to manual protection",
            ppi.invalidate_count, frame_delta, index, (index << HOST_PAGE_SHIFT), ((index + 1) << HOST_PAGE_SHIFT));
    ppi.mode = PageProtectionMode::ManualCheck;
    new_block_state = BlockState::NeedsRecompile;
  }

  if (!ppi.first_block_in_page)
    return;

  Block* block = ppi.first_block_in_page;
  while (block)
  {
    InvalidateBlock(block, new_block_state);
    block = std::exchange(block->next_block_in_page, nullptr);
  }

  ppi.first_block_in_page = nullptr;
  ppi.last_block_in_page = nullptr;

  JITWriteProtect(true);
}

CPU::CodeCache::PageProtectionMode CPU::CodeCache::GetProtectionModeForPC(u32 pc)
{
  if (!AddressInRAM(pc))
    return PageProtectionMode::Unprotected;

  const u32 page_idx = Bus::GetRAMCodePageIndex(pc);
  return s_page_protection[page_idx].mode;
}

CPU::CodeCache::PageProtectionMode CPU::CodeCache::GetProtectionModeForBlock(const Block* block)
{
  // if the block has a branch delay slot crossing a page, we must use manual protection.
  // no other way about it.
  if (block->HasFlag(BlockFlags::BranchDelaySpansPages))
    return PageProtectionMode::ManualCheck;

  return GetProtectionModeForPC(block->pc);
}

bool CPU::CodeCache::HasBreakpointInBlock(const Block* block)
{
  // False positives are fine, because InterpretUncachedBlock() checks the exact address.
  if (s_locals.cop0_breakpoint_mask != 0)
  {
    for (u32 i = 0; i < block->size; i++)
    {
      const u32 pc = block->pc + (i * sizeof(Instruction));
      if ((pc & s_locals.cop0_breakpoint_mask) == s_locals.cop0_breakpoint_address)
        return true;
    }
  }

  return CPU::HasExecutionBreakpointInRange(block->pc, block->size);
}

void CPU::CodeCache::SetBlockDispatch(Block* block)
{
  // Breakpoints are checked by the interpreter. The recompiled code is kept for when the breakpoint is removed.
  const bool has_breakpoint = HasBreakpointInBlock(block);
  block->state = has_breakpoint ? BlockState::FallbackToInterpreter : BlockState::Valid;
  if (!IsUsingRecompiler())
    return;

  const void* const function = has_breakpoint ? g_recompiler_functions.interpret_block : block->host_code;
  SetCodeLUT(block->pc, function);
  BacklinkBlocks(block->pc, function);
}

void CPU::CodeCache::UpdateBlockDispatchInTable(u32 table)
{
  for (Block* block = s_block_lists[table]; block; block = block->next_block_in_table)
  {
    // Blocks which aren't cached or failed to compile are always interpreted.
    if (block->size == 0)
      continue;
    else if (IsUsingRecompiler() && !block->host_code)
      continue;

    // Invalidated blocks are checked when they're next compiled or revalidated.
    if (block->state != BlockState::Valid && block->state != BlockState::FallbackToInterpreter)
      continue;

    const bool had_breakpoint = (block->state == BlockState::FallbackToInterpreter);
    if (had_breakpoint != HasBreakpointInBlock(block))
      SetBlockDispatch(block);
  }
}

void CPU::CodeCache::UpdateBlocksWithBreakpoint(VirtualMemoryAddress address, u32 mask)
{
  if (g_settings.cpu_execution_mode == CPUExecutionMode::Interpreter)
    return;

  ForEachBreakpointIndex(address, mask, LUT_TABLE_SHIFT, LUT_TABLE_COUNT, [](u32 table) {
    // Blocks which start in the previous table can run into this one. Assumes that they're never longer than a table.
    UpdateBlockDispatchInTable(table);
    UpdateBlockDispatchInTable((table - 1) % LUT_TABLE_COUNT);
  });

  JITWriteProtect(true);
}

void CPU::CodeCache::SetCop0Breakpoint(u32 address, u32 mask)
{
  address &= mask;
  if (s_locals.cop0_breakpoint_address == address && s_locals.cop0_breakpoint_mask == mask)
    return;

  const u32 old_address = std::exchange(s_locals.cop0_breakpoint_address, address);
  const u32 old_mask = std::exchange(s_locals.cop0_breakpoint_mask, mask);
  if (old_mask != 0)
    UpdateBlocksWithBreakpoint(old_address, old_mask);
  if (mask != 0)
    UpdateBlocksWithBreakpoint(address, mask);
}

void CPU::CodeCache::InvalidateBlock(Block* block, BlockState new_state)
{
  if (block->state == BlockState::Valid || block->state == BlockState::FallbackToInterpreter)
  {
    // Code tables only exist for the recompiler. Check the table, the mode may have changed since it was allocated.
    if (g_code_lut[block->pc >> LUT_TABLE_SHIFT] != s_locals.lut_unallocated_table)
      SetCodeLUT(block->pc, g_recompiler_functions.compile_or_revalidate_block);
    BacklinkBlocks(block->pc, g_recompiler_functions.compile_or_revalidate_block);
  }

  block->state = new_state;
}

void CPU::CodeCache::InvalidateAllRAMBlocks()
{
  // TODO: maybe combine the backlink into one big instruction flush cache?

  // Includes blocks outside the mapped window, since it may be changing.
  for (const VirtualMemoryAddress segment : {0x00000000u, 0x80000000u, 0xA0000000u})
  {
    const u32 start_table = segment >> LUT_TABLE_SHIFT;
    const u32 end_table = (segment + Bus::RAM_MAX_SIZE) >> LUT_TABLE_SHIFT;
    for (u32 table = start_table; table < end_table; table++)
    {
      for (Block* block = s_block_lists[table]; block; block = block->next_block_in_table)
      {
        // Leave blocks which aren't cached in the interpreter, otherwise they'd have to fall back all over again.
        if (block->size == 0)
          continue;

        InvalidateBlock(block, BlockState::Invalidated);
        block->next_block_in_page = nullptr;
      }
    }
  }

  JITWriteProtect(true);

  for (PageProtectionInfo& ppi : s_page_protection)
  {
    ppi.first_block_in_page = nullptr;
    ppi.last_block_in_page = nullptr;
  }

  Bus::ClearRAMCodePageFlags();
}

void CPU::CodeCache::ResetRAMDispatchRange(PhysicalMemoryAddress start, PhysicalMemoryAddress end)
{
  // Code that failed to read has no block, so the LUT and links can still point to the interpreter. No blocks in the
  // range can be valid, so everything can go back through the compiler.
  if (!IsUsingRecompiler())
    return;

  for (const VirtualMemoryAddress segment : {0x00000000u, 0x80000000u, 0xA0000000u})
  {
    const u32 end_table = (segment + end) >> LUT_TABLE_SHIFT;
    for (u32 table = (segment + start) >> LUT_TABLE_SHIFT; table < end_table; table++)
    {
      // Unallocated tables already go through the compiler.
      if (s_block_lut[table])
        MemsetPtrs(g_code_lut[table], g_recompiler_functions.compile_or_revalidate_block, LUT_TABLE_SIZE);
    }

    if (!g_settings.cpu_recompiler_block_linking)
      continue;

    const auto links_end = s_locals.block_links.lower_bound(segment + end);
    for (auto it = s_locals.block_links.lower_bound(segment + start); it != links_end; ++it)
    {
      JITWriteProtect(false);
      EmitJump(it->second, g_recompiler_functions.compile_or_revalidate_block, true);
    }
  }

  JITWriteProtect(true);
}

void CPU::CodeCache::ClearBlocks()
{
  const u32 page_count = Bus::GetRAMCodePageCount();
  for (u32 i = 0; i < page_count; i++)
  {
    PageProtectionInfo& ppi = s_page_protection[i];
    if (ppi.mode == PageProtectionMode::WriteProtected && ppi.first_block_in_page)
      Bus::ClearRAMCodePage(i);

    ppi = {};
  }

  s_locals.fastmem_backpatch_info.clear();
  s_locals.fastmem_faulting_pcs.clear();
  s_locals.block_links.clear();

  // Return all tables to the chunks, they're allocated again on demand.
  for (u32 i = 0; i < LUT_TABLE_COUNT; i++)
  {
    if (s_block_lut[i])
    {
      Block* block = std::exchange(s_block_lists[i], nullptr);
      while (block)
      {
        Block* const next_block = block->next_block_in_table;
        block->~Block();
        Common::AlignedFree(block);
        block = next_block;
      }

      g_code_lut[i] = s_locals.lut_unallocated_table;
      s_block_lut[i] = nullptr;
    }
  }
  s_locals.lut_tables_used = 0;
}

PageFaultHandler::HandlerResult PageFaultHandler::HandlePageFault(void* exception_pc, void* fault_address,
                                                                  bool is_write)
{
  using namespace CPU::CodeCache;

  // Avoid a thread-local recursive guard by checking the calling thread.
  // I previously had this in PageFaultHandler::ExceptionHandler(), but it was causing random strange crashes in XTAJIT
  // (Windows ARM64 x86 emulation layer). Seems like some threads were being created and triggering exceptions before
  // the TLS storage was initialized. Very strange. Anyway, best to just avoid that completely, since apparently you
  // can't guarantee that the TLS will be initialized at the point a VEH runs.
  if (!Host::IsOnCoreThread() || s_locals.in_page_fault_handler.test_and_set(std::memory_order_relaxed))
    return HandlerResult::ExecuteNextHandler;

  if (g_bus.ram && static_cast<const u8*>(fault_address) >= g_bus.ram &&
      static_cast<const u8*>(fault_address) < (g_bus.ram + Bus::RAM_MAX_SIZE))
  {
    // Writes can come from anywhere here (e.g. DMA).
    DebugAssert(is_write);

    const u32 guest_address = static_cast<u32>(static_cast<const u8*>(fault_address) - g_bus.ram);
    const u32 page_index = Bus::GetRAMCodePageIndex(guest_address);
    DEV_LOG("Page fault on protected RAM @ 0x{:08X} (page #{}), invalidating code cache.", guest_address, page_index);
    InvalidateBlocksWithPageIndex(page_index);
    s_locals.in_page_fault_handler.clear(std::memory_order_relaxed);
    return HandlerResult::ContinueExecution;
  }

#ifdef ENABLE_RECOMPILER_SIMULATOR
  // The host PC is inside the simulator, so use the simulated PC instead.
  void* const simulator_pc = CPU::RecompilerSimulator::GetExecutingPC();
  if (simulator_pc)
    exception_pc = simulator_pc;
#endif

  // Fastmem exceptions should only occur within JIT code. Must also be on the core thread.
  // If we're not, get out of here because it's probably a crash.
  const HandlerResult ret = IsInCodeBuffer(exception_pc) ?
                              HandleFastmemException(exception_pc, fault_address, is_write) :
                              HandlerResult::ExecuteNextHandler;
  s_locals.in_page_fault_handler.clear(std::memory_order_relaxed);

#ifdef ENABLE_RECOMPILER_SIMULATOR
  // The simulator already fetched the instruction, returning would repeat the same access instead of the new code.
  if (simulator_pc && ret == HandlerResult::ContinueExecution)
    CPU::RecompilerSimulator::RestartInstruction();
#endif

  return ret;
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MARK: - Cached Interpreter
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

CPU::CodeCache::Block* CPU::CodeCache::CreateCachedInterpreterBlock(u32 pc)
{
  BlockMetadata metadata = {};
  bool was_failed_instruction_fetch;
  if (!ReadBlockInstructions(pc, &s_locals.block_instructions, &metadata, &was_failed_instruction_fetch))
  {
    // Unreadable address, it'll raise an exception in the interpreter. Don't allocate a table for it.
    if (was_failed_instruction_fetch)
      return nullptr;

    // Could be a branch in a delay slot, the interpreter has to execute both. Create an empty block to fall back.
    s_locals.block_instructions.clear();
  }

  // Blocks are created immediately before they're executed, so this is a good place to detect the game starting.
  // Doesn't handle rewinding/runahead to before the game started, but that's not a big deal.
  if (!s_locals.block_instructions.empty() &&
      System::IsGameEntryPoint(pc, s_locals.block_instructions.front().first.bits)) [[unlikely]]
  {
    System::SetGameStarted();
  }

  Block* const block = CreateBlock(pc, s_locals.block_instructions, metadata);
  if (block->size > 0)
    SetBlockDispatch(block);

  return block;
}

template<PGXPMode pgxp_mode>
[[noreturn]] void CPU::CodeCache::ExecuteCachedInterpreterImpl()
{
#define CHECK_DOWNCOUNT()                                                                                              \
  if (g_state.pending_ticks >= g_state.downcount)                                                                      \
    break;

  if (g_state.pending_ticks >= g_state.downcount)
    TimingEvents::RunEvents();

  for (;;)
  {
    for (;;)
    {
#if 0
      LogCurrentState();
#endif
#if 0
      if ((g_state.pending_ticks + TimingEvents::GetGlobalTickCounter()) == 3301006214)
        __debugbreak();
#endif
      // Manually done because we don't want to compile blocks without a LUT.
      const u32 pc = g_state.pc;
      const u32 table = pc >> LUT_TABLE_SHIFT;
      Block* block;
      if (s_block_lut[table])
      {
        const u32 idx = (pc & 0xFFFF) >> 2;
        block = s_block_lut[table][idx];
      }
      else
      {
        // Table is allocated when the block is created.
        block = nullptr;
      }

    reexecute_block:
      if (!block)
      {
        if (!(block = CreateCachedInterpreterBlock(pc)) || block->size == 0) [[unlikely]]
          goto interpret_block;
      }
      else
      {
        if (block->state == BlockState::FallbackToInterpreter) [[unlikely]]
          goto interpret_block;

        if ((block->state != BlockState::Valid && !RevalidateBlock(block)) ||
            (block->protection == PageProtectionMode::ManualCheck && !IsBlockCodeCurrent(block)))
        {
          if (!(block = CreateCachedInterpreterBlock(pc)) || block->size == 0) [[unlikely]]
            goto interpret_block;
        }
      }

      // Blocks which were just created or revalidated can have a breakpoint in them.
      if (block->state == BlockState::FallbackToInterpreter) [[unlikely]]
        goto interpret_block;

      DebugAssert(!(HasPendingInterrupt()));
      if (block->HasFlag(BlockFlags::IsUsingICache))
      {
        CheckAndUpdateICacheTags(block->icache_line_count);
      }
      else if (block->HasFlag(BlockFlags::NeedsDynamicFetchTicks))
      {
        AddPendingTicks(static_cast<TickCount>(
          block->size * static_cast<u32>(*Bus::GetMemoryAccessTimePtr(block->pc & KSEG_MASK, MemoryAccessSize::Word))));
      }
      else
      {
        AddPendingTicks(block->uncached_fetch_ticks);
      }

      if (block->HasFlag(BlockFlags::IsVWaitIdleLoop)) [[unlikely]]
        HLEVWaitIdleLoop(block);
      else
        InterpretCachedBlock<pgxp_mode>(block);

      CHECK_DOWNCOUNT();

      // Handle self-looping blocks
      if (g_state.pc == block->pc)
        goto reexecute_block;
      else
        continue;

    interpret_block:
      InterpretUncachedBlock<pgxp_mode>();
      CHECK_DOWNCOUNT();
      continue;
    }

    TimingEvents::RunEvents();
  }
}

[[noreturn]] void CPU::CodeCache::ExecuteCachedInterpreter()
{
  if (g_settings.gpu_pgxp_enable)
  {
    if (g_settings.gpu_pgxp_cpu)
      ExecuteCachedInterpreterImpl<PGXPMode::CPU>();
    else
      ExecuteCachedInterpreterImpl<PGXPMode::Memory>();
  }
  else
  {
    ExecuteCachedInterpreterImpl<PGXPMode::Disabled>();
  }
}

void CPU::CodeCache::HLEVWaitIdleLoop(const Block* block)
{
  // v_wait(count, timeout) in the PSX SDK is what VSync() uses to wait for vertical blank. It spins until the vblank
  // IRQ handler has incremented Vcount far enough, or a countdown of (timeout << 15) iterations at 16(sp) expires:
  //
  //            addiu v1, zero, -1
  //   loop:    lw v0, 16(sp); nop; addiu v0, v0, -1; sw v0, 16(sp); lw v0, 16(sp); nop; bne v0, v1, compare; nop
  //            <timeout handling>
  //   compare: lui v0, hi(Vcount); lw v0, lo(Vcount)(v0); nop; slt v0, v0, a0; bne v0, zero, loop; nop
  //
  // The block was extended up to the end of the loop, and this is executed in place of it. It always leaves through
  // the first half of an iteration, with the second half and anything outside of the loop running as normal blocks.

  // A load in the delay slot of the branch into the loop completes after its first instruction. Neither the initializer
  // nor the back edge's nop delay slot depend on that, but another branch directly into the loop which loads sp does.
  if (g_state.load_delay_reg != Reg::count)
  {
    g_state.regs.r[static_cast<u8>(g_state.load_delay_reg)] = g_state.load_delay_value;
    g_state.load_delay_reg = Reg::count;
  }

  const Instruction* const compare = block->Instructions() + (block->size - 6);
  const u32 compare_pc = block->pc + ((block->size - 6) * sizeof(Instruction));
  const u32 timeout_address = g_state.regs.sp + 16;
  const u32 vcount_address = (compare[0].bits << 16) + SignExtend32(Truncate16(compare[1].bits));
  const TickCount timeout_ticks = AddressInRAM(timeout_address) ? Bus::RAM_READ_TICKS : 0;
  u32 loop_pc = block->pc;
  u32 timeout = 0, vcount = 0;
  SafeReadMemoryWord(timeout_address, &timeout);
  SafeReadMemoryWord(vcount_address, &vcount);

  if (block->Instructions()->bits == 0x2403ffff)
  {
    g_state.regs.v1 = UINT32_C(0xFFFFFFFF);
    g_state.pending_ticks++;
    loop_pc += sizeof(Instruction);

    // The countdown is in loop iterations, keep the same real-time duration when overclocking.
    // Otherwise it expires before vertical blank, and the game is no longer synchronized to it.
    if (g_settings.cpu_overclock_active && g_settings.cpu_idle_timeout_scale)
      timeout = static_cast<u32>(System::ScaleTicksToOverclock(static_cast<TickCount>(timeout)));
  }

  // Nothing the loop reads can change before the next event runs, so iterations which finish before then only
  // advance the clock and the countdown. Vcount has to be checked, because the IRQ handler which increments it can
  // return to the top of the loop. The second half has to be in the instruction cache for the ticks to be correct.
  static constexpr TickCount COMPARE_TICKS = 6 + Bus::RAM_READ_TICKS;
  const TickCount iteration_ticks = 8 + (2 * timeout_ticks) + COMPARE_TICKS;
  const TickCount ticks = g_state.downcount - g_state.pending_ticks - 1;
  bool can_skip = (ticks >= iteration_ticks && static_cast<s32>(vcount) < static_cast<s32>(g_state.regs.a0));
  if (can_skip && block->HasFlag(BlockFlags::IsUsingICache) && g_settings.cpu_recompiler_icache)
  {
    for (u32 address = compare_pc; address < (compare_pc + (6 * sizeof(Instruction))); address += sizeof(Instruction))
      can_skip &= (g_state.icache_tags[GetICacheLine(address)] == (address & ICACHE_TAG_ADDRESS_MASK));
  }
  if (can_skip)
  {
    // The countdown times out when it is decremented to v1 (normally -1), which is left for below.
    const u32 iterations =
      std::min(static_cast<u32>(ticks) / static_cast<u32>(iteration_ticks), timeout - g_state.regs.v1 - 1);
    timeout -= iterations;
    g_state.pending_ticks += static_cast<TickCount>(iterations) * iteration_ticks;
  }

  timeout--;
  SafeWriteMemoryWord(timeout_address, timeout);
  g_state.regs.v0 = timeout;
  g_state.pending_ticks += 8 + (2 * timeout_ticks);
  g_state.pc = (timeout != g_state.regs.v1) ? compare_pc : (loop_pc + (8 * sizeof(Instruction)));

  // Same state as the interpreter leaves behind after the delay slot, the recompiler does not track it.
  if (g_settings.cpu_execution_mode == CPUExecutionMode::CachedInterpreter)
  {
    g_state.npc = g_state.pc + sizeof(Instruction);
    g_state.current_instruction.bits = 0;
    g_state.current_instruction_pc = loop_pc + (7 * sizeof(Instruction));
    g_state.current_instruction_in_branch_delay_slot = true;
    g_state.current_instruction_was_branch_taken = (g_state.pc == compare_pc);
    g_state.load_delay_value = timeout;
    g_state.next_load_delay_value = timeout;
    g_state.regs.r[static_cast<u8>(Reg::count)] = timeout;
  }
}

#if 0

void CPU::CodeCache::LogCurrentState()
{
#if 0
  if (System::GetGlobalTickCounter() == 2546728915)
    __debugbreak();
#endif
#if 0
  if (System::GetGlobalTickCounter() < 2546729174)
    return;
#endif

  const auto& regs = g_state.regs;
  WriteToExecutionLog(
    "tick=%" PRIu64
    " dc=%u/%u pc=%08X at=%08X v0=%08X v1=%08X a0=%08X a1=%08X a2=%08X a3=%08X t0=%08X t1=%08X t2=%08X t3=%08X t4=%08X "
    "t5=%08X t6=%08X t7=%08X s0=%08X s1=%08X s2=%08X s3=%08X s4=%08X s5=%08X s6=%08X s7=%08X t8=%08X t9=%08X k0=%08X "
    "k1=%08X gp=%08X sp=%08X fp=%08X ra=%08X hi=%08X lo=%08X ldr=%s ldv=%08X cause=%08X sr=%08X gte=%08X\n",
    System::GetGlobalTickCounter(), g_state.pending_ticks, g_state.downcount, g_state.pc, regs.at, regs.v0, regs.v1,
    regs.a0, regs.a1, regs.a2, regs.a3, regs.t0, regs.t1, regs.t2, regs.t3, regs.t4, regs.t5, regs.t6, regs.t7, regs.s0,
    regs.s1, regs.s2, regs.s3, regs.s4, regs.s5, regs.s6, regs.s7, regs.t8, regs.t9, regs.k0, regs.k1, regs.gp, regs.sp,
    regs.fp, regs.ra, regs.hi, regs.lo,
    (g_state.next_load_delay_reg == Reg::count) ? "NONE" : GetRegName(g_state.next_load_delay_reg),
    (g_state.next_load_delay_reg == Reg::count) ? 0 : g_state.next_load_delay_value, g_state.cop0_regs.cause.bits,
    g_state.cop0_regs.sr.bits, static_cast<u32>(crc32(0, (const Bytef*)&g_state.gte_regs, sizeof(g_state.gte_regs))));
}

#endif

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MARK: - Block Compilation: Shared Code
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void CPU::CodeCache::DetectVWaitIdleLoop(u32 start_pc, u32 pc, BlockInstructionList* instructions,
                                         BlockMetadata* metadata)
{
  static constexpr u32 v_wait_loop[] = {
    0x8fa20010, // lw v0, 16(sp)
    0x00000000, // nop
    0x2442ffff, // addiu v0, v0, -1
    0xafa20010, // sw v0, 16(sp)
    0x8fa20010, // lw v0, 16(sp)
    0x00000000, // nop
    0x14430000, // bne v0, v1, <compare>
    0x00000000, // nop
  };
  const size_t v_wait_offset = instructions->size() - std::size(v_wait_loop);
  if ((v_wait_offset != 0 &&
       (v_wait_offset != 1 || instructions->front().first.bits != 0x2403ffff)) || // addiu v1, zero, -1
      !std::equal(instructions->begin() + v_wait_offset, instructions->end(), std::begin(v_wait_loop),
                  [](const BlockInstructionInfoPair& lhs, u32 rhs) {
                    return ((IsBranchInstruction(lhs.first) ? (lhs.first.bits & 0xFFFF0000u) : lhs.first.bits) == rhs);
                  }))
  {
    return;
  }

  // lui v0, hi(Vcount); lw v0, lo(Vcount)(v0); nop; slt v0, v0, a0; bne v0, zero, <loop>; nop
  static constexpr u32 MAX_TIMEOUT_INSTRUCTIONS = 32;
  const u32 compare_offset = (*instructions)[v_wait_offset + 6].first.bits & 0xFFFFu;
  if (compare_offset < 1 || (compare_offset - 1) > MAX_TIMEOUT_INSTRUCTIONS)
    return;

  const u32 count = (compare_offset - 1) + 6;
  u32 extra[MAX_TIMEOUT_INSTRUCTIONS + 6];
  for (u32 i = 0; i < count; i++)
  {
    if (!SafeReadInstruction(pc + (i * sizeof(Instruction)), &extra[i]))
      return;
  }

  const u32* compare = &extra[count - 6];
  if ((compare[0] >> 16) != 0x3c02 || (compare[1] >> 16) != 0x8c42 || compare[2] != 0 || compare[3] != 0x0044102a ||
      compare[4] != (0x14400000 | ((0u - (compare_offset + 12)) & 0xFFFFu)) || compare[5] != 0 ||
      !AddressInRAM((compare[0] << 16) + SignExtend32(Truncate16(compare[1]))))
  {
    return;
  }

  INFO_LOG("Detected v_wait() {} at 0x{:08X}", (v_wait_offset == 0) ? "loop" : "entry", start_pc);
  metadata->flags |= BlockFlags::IsVWaitIdleLoop;

  // Not executed, so no instruction info or fetch ticks.
  InstructionInfo info;
  std::memset(&info, 0, sizeof(info));
  for (u32 i = 0; i < count; i++)
    instructions->emplace_back(Instruction{extra[i]}, info);

  const u32 end_pc = pc + ((count - 1) * sizeof(Instruction));
  if (Bus::GetRAMCodePageIndex(start_pc) != Bus::GetRAMCodePageIndex(end_pc))
    metadata->flags |= BlockFlags::BranchDelaySpansPages;
}

bool CPU::CodeCache::ReadBlockInstructions(u32 start_pc, BlockInstructionList* instructions, BlockMetadata* metadata,
                                           bool* was_failed_instruction_fetch)
{
  // TODO: Jump to other block if it exists at this pc?

  const PageProtectionMode protection = GetProtectionModeForPC(start_pc);
  const bool use_icache = CPU::IsCachedAddress(start_pc);
  const bool dynamic_fetch_ticks =
    (!use_icache && Bus::GetMemoryAccessTimePtr(VirtualAddressToPhysical(start_pc), MemoryAccessSize::Word) != nullptr);
  u32 pc = start_pc;
  bool is_branch_delay_slot = false;
  bool is_load_delay_slot = false;

#if 0
  if (pc == 0x0005aa90)
    __debugbreak();
#endif

  instructions->clear();
  *was_failed_instruction_fetch = false;
  metadata->icache_line_count = 0;
  metadata->uncached_fetch_ticks = 0;
  metadata->flags = use_icache ? BlockFlags::IsUsingICache :
                                 (dynamic_fetch_ticks ? BlockFlags::NeedsDynamicFetchTicks : BlockFlags::None);

  u32 last_cache_line = ICACHE_LINES;
  u32 last_page = (protection == PageProtectionMode::WriteProtected) ? Bus::GetRAMCodePageIndex(start_pc) : 0;

  for (;;)
  {
    if (protection == PageProtectionMode::WriteProtected)
    {
      const u32 this_page = Bus::GetRAMCodePageIndex(pc);
      if (this_page != last_page)
      {
        // if we're just crossing the page and not in a branch delay slot, jump directly to the next block
        if (!is_branch_delay_slot)
        {
          DEV_LOG("Breaking block 0x{:08X} at 0x{:08X} due to page crossing", start_pc, pc);
          metadata->flags |= BlockFlags::SpansPages;
          break;
        }
        else
        {
          // otherwise, we need to use manual protection in case the delay slot changes.
          // may as well keep going then, since we're doing manual check anyways.
          DEV_LOG("Block 0x{:08X} has branch delay slot crossing page at 0x{:08X}, forcing manual protection", start_pc,
                  pc);
          metadata->flags |= BlockFlags::BranchDelaySpansPages;
        }
      }
    }

    Instruction instruction;
    const bool fetched = SafeReadInstruction(pc, &instruction.bits);
    if (!fetched || !IsValidInstruction(instruction))
    {
      // Only the interpreter can raise the exception for an unreadable start address.
      if (!fetched && instructions->empty())
      {
        *was_failed_instruction_fetch = true;
        return false;
      }

      // Away to the int you go!
      ERROR_LOG("Instruction read failed at PC=0x{:08X}, truncating block.", pc);

      // If the last instruction was a branch, we need the delay slot in the block to compile it.
      if (is_branch_delay_slot)
        instructions->pop_back();

      break;
    }

    // Coprocessor branches are left to the interpreter, nothing uses them.
    if (IsCoprocessorBranchInstruction(instruction))
    {
      if (is_branch_delay_slot)
        instructions->pop_back();

      break;
    }

    InstructionInfo info;
    std::memset(&info, 0, sizeof(info));

    info.is_branch_delay_slot = is_branch_delay_slot;
    info.is_load_delay_slot = is_load_delay_slot;
    info.is_branch_instruction = IsBranchInstruction(instruction);
    info.is_direct_branch_instruction = IsDirectBranchInstruction(instruction);
    info.is_unconditional_branch_instruction = IsUnconditionalBranchInstruction(instruction);
    info.is_load_instruction = IsMemoryLoadInstruction(instruction);
    info.is_store_instruction = IsMemoryStoreInstruction(instruction);
    info.has_load_delay = InstructionHasLoadDelay(instruction);

    if (use_icache)
    {
      if (g_settings.cpu_recompiler_icache)
      {
        const u32 icache_line = GetICacheLine(pc);
        if (icache_line != last_cache_line)
        {
          metadata->icache_line_count++;
          last_cache_line = icache_line;
        }
      }
    }
    else if (!dynamic_fetch_ticks)
    {
      metadata->uncached_fetch_ticks += GetInstructionReadTicks(pc);
    }

    if (info.is_load_instruction || info.is_store_instruction)
      metadata->flags |= BlockFlags::ContainsLoadStoreInstructions;

    pc += sizeof(Instruction);

    if (is_branch_delay_slot && info.is_branch_instruction)
    {
      const BlockInstructionInfoPair& prev = instructions->back();
      if (!prev.second.is_unconditional_branch_instruction || !prev.second.is_direct_branch_instruction)
      {
        WARNING_LOG("Conditional or indirect branch delay slot at {:08X}, skipping block", pc);
        return false;
      }
      if (!IsDirectBranchInstruction(instruction))
      {
        WARNING_LOG("Indirect branch in delay slot at {:08X}, skipping block", pc);
        return false;
      }

      // we _could_ fetch the delay slot from the first branch's target, but it's probably in a different
      // page, and that's an invalidation nightmare. so just fallback to the int, this is very rare anyway.
      WARNING_LOG("Direct branch in delay slot at {:08X}, skipping block", pc);
      return false;
    }

    // instruction is decoded now
    instructions->emplace_back(instruction, info);

    // if we're in a branch delay slot, the block is now done
    // except if this is a branch in a branch delay slot, then we grab the one after that, and so on...
    if (is_branch_delay_slot && !info.is_branch_instruction)
      break;

    // if this is a branch, we grab the next instruction (delay slot), and then exit
    is_branch_delay_slot = info.is_branch_instruction;

    // same for load delay
    is_load_delay_slot = info.has_load_delay;

    // is this a non-branchy exit? (e.g. syscall)
    if (IsExitBlockInstruction(instruction))
      break;
  }

  if (instructions->empty())
  {
    WARNING_LOG("Empty block compiled at 0x{:08X}", start_pc);
    return false;
  }

  // Loop in the PSX SDK's v_wait(), or the block which falls into it. The block is extended up to the end of the loop
  // so that all of it is covered by invalidation, and HLEVWaitIdleLoop() is executed instead of the instructions.
  // Blocks are only flagged when the option is enabled, since the loop is too hot for a call which does nothing.
  if (g_settings.cpu_idle_fast_forward && use_icache && AddressInRAM(start_pc))
    DetectVWaitIdleLoop(start_pc, pc, instructions, metadata);

  instructions->back().second.is_last_instruction = true;

#if defined(_DEBUG) || defined(_DEVEL)
  SmallString disasm;
  u32 disasm_pc = start_pc;
  DEBUG_LOG("Block at 0x{:08X}", start_pc);
  DEBUG_LOG(" Uncached fetch ticks: {}", metadata->uncached_fetch_ticks);
  DEBUG_LOG(" ICache line count: {}", metadata->icache_line_count);
  for (const auto& cbi : *instructions)
  {
    CPU::DisassembleInstruction(&disasm, disasm_pc, cbi.first.bits);
    DEBUG_LOG("[{} {} 0x{:08X}] {:08X} {}", cbi.second.is_branch_delay_slot ? "BD" : "  ",
              cbi.second.is_load_delay_slot ? "LD" : "  ", disasm_pc, cbi.first.bits, disasm);
    disasm_pc += sizeof(Instruction);
  }
#endif

  return true;
}

void CPU::CodeCache::CopyRegInfo(InstructionInfo* dst, const InstructionInfo* src)
{
  std::memcpy(dst->reg_flags, src->reg_flags, sizeof(dst->reg_flags));
  std::memcpy(dst->read_reg, src->read_reg, sizeof(dst->read_reg));
}

void CPU::CodeCache::SetRegAccess(InstructionInfo* inst, Reg reg, bool write)
{
  if (reg == Reg::zero)
    return;

  if (!write)
  {
    for (u32 i = 0; i < std::size(inst->read_reg); i++)
    {
      if (inst->read_reg[i] == Reg::zero)
      {
        inst->read_reg[i] = reg;
        break;
      }
    }
  }
  else
  {
#if 0
    for (u32 i = 0; i < std::size(inst->write_reg); i++)
    {
      if (inst->write_reg[i] == Reg::zero)
      {
        inst->write_reg[i] = reg;
        break;
      }
    }
#endif
  }
}

#define BackpropSetReads(reg)                                                                                          \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!(inst->reg_flags[static_cast<u8>(reg)] & RI_USED))                                                            \
      inst->reg_flags[static_cast<u8>(reg)] |= RI_LASTUSE;                                                             \
    if (prev)                                                                                                          \
      prev->reg_flags[static_cast<u8>(reg)] |= RI_LIVE | RI_USED;                                                      \
    inst->reg_flags[static_cast<u8>(reg)] |= RI_USED;                                                                  \
    SetRegAccess(inst, reg, false);                                                                                    \
  } while (0)

#define BackpropSetWrites(reg)                                                                                         \
  do                                                                                                                   \
  {                                                                                                                    \
    if (prev)                                                                                                          \
      prev->reg_flags[static_cast<u8>(reg)] &= ~(RI_LIVE | RI_USED);                                                   \
    if (!(inst->reg_flags[static_cast<u8>(reg)] & RI_USED))                                                            \
      inst->reg_flags[static_cast<u8>(reg)] |= RI_LASTUSE;                                                             \
    inst->reg_flags[static_cast<u8>(reg)] |= RI_USED;                                                                  \
    if (!inst->has_load_delay && (reg) != Reg::zero)                                                                   \
      base_versions[static_cast<u8>(reg)]++;                                                                           \
    SetRegAccess(inst, reg, true);                                                                                     \
  } while (0)

// TODO: memory loads should be delayed one instruction because of stupid load delays.
#define BackpropSetWritesDelayed(reg) BackpropSetWrites(reg)

void CPU::CodeCache::FillBlockRegInfo(Block* block)
{
  const Instruction* iinst = block->Instructions() + (block->size - 1);
  InstructionInfo* const start = block->InstructionsInfo();
  InstructionInfo* inst = start + (block->size - 1);
  std::memset(inst->reg_flags, RI_LIVE, sizeof(inst->reg_flags));
  std::memset(inst->read_reg, 0, sizeof(inst->read_reg));
  // std::memset(inst->write_reg, 0, sizeof(inst->write_reg));

  // Number each distinct value of a base register during the existing backwards pass.
  u32 base_versions[static_cast<u8>(Reg::count)] = {};

  for (;;)
  {
    InstructionInfo* const prev = (inst == start) ? nullptr : inst - 1;
    if (prev)
      CopyRegInfo(prev, inst);

    const Reg rs = iinst->r.rs;
    const Reg rt = iinst->r.rt;

    switch (iinst->op)
    {
      case InstructionOp::funct:
      {
        const Reg rd = iinst->r.rd;

        switch (iinst->r.funct)
        {
          case InstructionFunct::sll:
          case InstructionFunct::srl:
          case InstructionFunct::sra:
            BackpropSetWrites(rd);
            BackpropSetReads(rt);
            break;

          case InstructionFunct::sllv:
          case InstructionFunct::srlv:
          case InstructionFunct::srav:
          case InstructionFunct::add:
          case InstructionFunct::addu:
          case InstructionFunct::sub:
          case InstructionFunct::subu:
          case InstructionFunct::and_:
          case InstructionFunct::or_:
          case InstructionFunct::xor_:
          case InstructionFunct::nor:
          case InstructionFunct::slt:
          case InstructionFunct::sltu:
            BackpropSetWrites(rd);
            BackpropSetReads(rt);
            BackpropSetReads(rs);
            break;

          case InstructionFunct::jr:
            BackpropSetReads(rs);
            break;

          case InstructionFunct::jalr:
            BackpropSetReads(rs);
            BackpropSetWrites(rd);
            break;

          case InstructionFunct::mfhi:
            BackpropSetWrites(rd);
            BackpropSetReads(Reg::hi);
            break;

          case InstructionFunct::mflo:
            BackpropSetWrites(rd);
            BackpropSetReads(Reg::lo);
            break;

          case InstructionFunct::mthi:
            BackpropSetWrites(Reg::hi);
            BackpropSetReads(rs);
            break;

          case InstructionFunct::mtlo:
            BackpropSetWrites(Reg::lo);
            BackpropSetReads(rs);
            break;

          case InstructionFunct::mult:
          case InstructionFunct::multu:
          case InstructionFunct::div:
          case InstructionFunct::divu:
            BackpropSetWrites(Reg::hi);
            BackpropSetWrites(Reg::lo);
            BackpropSetReads(rs);
            BackpropSetReads(rt);
            break;

          case InstructionFunct::syscall:
          case InstructionFunct::break_:
            break;

          default:
            ERROR_LOG("Unknown funct {}", static_cast<u32>(iinst->r.funct.GetValue()));
            break;
        }
      }
      break;

      case InstructionOp::b:
      {
        if ((static_cast<u8>(iinst->i.rt.GetValue()) & u8(0x1E)) == u8(0x10))
          BackpropSetWrites(Reg::ra);
        BackpropSetReads(rs);
      }
      break;

      case InstructionOp::j:
        break;

      case InstructionOp::jal:
        BackpropSetWrites(Reg::ra);
        break;

      case InstructionOp::beq:
      case InstructionOp::bne:
        BackpropSetReads(rs);
        BackpropSetReads(rt);
        break;

      case InstructionOp::blez:
      case InstructionOp::bgtz:
        BackpropSetReads(rs);
        break;

      case InstructionOp::addi:
      case InstructionOp::addiu:
      case InstructionOp::slti:
      case InstructionOp::sltiu:
      case InstructionOp::andi:
      case InstructionOp::ori:
      case InstructionOp::xori:
        BackpropSetWrites(rt);
        BackpropSetReads(rs);
        break;

      case InstructionOp::lui:
        BackpropSetWrites(rt);
        break;

      case InstructionOp::lb:
      case InstructionOp::lh:
      case InstructionOp::lw:
      case InstructionOp::lbu:
      case InstructionOp::lhu:
        BackpropSetWritesDelayed(rt);
        BackpropSetReads(rs);
        break;

      case InstructionOp::lwl:
      case InstructionOp::lwr:
        BackpropSetWritesDelayed(rt);
        BackpropSetReads(rs);
        BackpropSetReads(rt);
        break;

      case InstructionOp::sb:
      case InstructionOp::sh:
      case InstructionOp::swl:
      case InstructionOp::sw:
      case InstructionOp::swr:
        BackpropSetReads(rt);
        BackpropSetReads(rs);
        break;

      case InstructionOp::cop0:
      case InstructionOp::cop2:
      {
        if (iinst->cop.IsCommonInstruction())
        {
          switch (iinst->cop.CommonOp())
          {
            case CopCommonInstruction::mfcn:
            case CopCommonInstruction::cfcn:
              BackpropSetWritesDelayed(rt);
              break;

            case CopCommonInstruction::mtcn:
            case CopCommonInstruction::ctcn:
              BackpropSetReads(rt);
              break;

            case CopCommonInstruction::bcnc:
              break;
          }
        }
        break;
      }

      case InstructionOp::lwc2:
      case InstructionOp::swc2:
        BackpropSetReads(rs);
        break;

      default:
        ERROR_LOG("Unknown op {}", static_cast<u32>(iinst->op.GetValue()));
        break;
    } // end switch

    // Walking backwards, a delayed write separates the delay slot from the instruction after it.
    if (inst->is_load_delay_slot && (iinst - 1)->i.rt != Reg::zero)
      base_versions[static_cast<u8>((iinst - 1)->i.rt.GetValue())]++;

    if (inst->is_load_instruction || inst->is_store_instruction)
    {
      const u32 version = base_versions[static_cast<u8>(rs)] + 1;
      if (version < 128) // Never wrap and match an unrelated value in a long block.
        inst->base_version = static_cast<u8>(version);
    }

    if (inst == start)
      break;

    inst--;
    iinst--;
  } // end for
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MARK: - Recompiler Glue
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void CPU::CodeCache::CompileOrRevalidateBlock(u32 start_pc)
{
  // TODO: this doesn't currently handle when the cache overflows...
  DebugAssert(IsUsingRecompiler());

  Block* block = LookupBlock(start_pc);
  if (block)
  {
    // we should only be here if the block got invalidated
    DebugAssert(block->state != BlockState::Valid);
    if (RevalidateBlock(block))
    {
      DebugAssert(block->host_code);
      JITWriteProtect(true);
      return;
    }

    // remove outward links from this block, since we're recompiling it
    UnlinkBlockExits(block);

    // clean up backpatch info so it doesn't keep growing indefinitely
    if (block->HasFlag(BlockFlags::ContainsLoadStoreInstructions))
      RemoveBackpatchInfoForRange(block->host_code, block->host_code_size);
  }

  BlockMetadata metadata = {};
  bool was_failed_instruction_fetch;
  if (!ReadBlockInstructions(start_pc, &s_locals.block_instructions, &metadata, &was_failed_instruction_fetch))
  {
    // Unreadable address, interpret it to raise the exception. Don't allocate a table for it.
    if (was_failed_instruction_fetch)
    {
      BacklinkBlocks(start_pc, g_recompiler_functions.interpret_block);
      JITWriteProtect(true);
      InterpretUncachedBlock<PGXPMode::Disabled>(); // Fetch fails before executing anything, PGXP is irrelevant.
      return;
    }

    ERROR_LOG("Failed to read block at 0x{:08X}, falling back to uncached interpreter", start_pc);
    SetCodeLUT(start_pc, g_recompiler_functions.interpret_block);
    BacklinkBlocks(start_pc, g_recompiler_functions.interpret_block);
    JITWriteProtect(true);
    return;
  }

  // Ensure we're not going to run out of space while compiling this block.
  // We could definitely do better here...
  const u32 block_size = static_cast<u32>(s_locals.block_instructions.size());
  const u32 free_code_space = GetFreeCodeSpace();
  const u32 free_far_code_space = GetFreeFarCodeSpace();
  const u32 watchpoint_code_space =
    IsCheckingWatchpointsInRecompiler() ? (block_size * Recompiler::MAX_WATCHPOINT_HOST_BYTES_PER_INSTRUCTION) : 0;
  if (free_code_space < (block_size * Recompiler::MAX_NEAR_HOST_BYTES_PER_INSTRUCTION + watchpoint_code_space) ||
      free_code_space < Recompiler::MIN_CODE_RESERVE_FOR_BLOCK ||
      free_far_code_space < (Recompiler::MIN_CODE_RESERVE_FOR_BLOCK + watchpoint_code_space))
  {
    ERROR_LOG("Out of code space while compiling {:08X}. Resetting code cache.", start_pc);
    ClearBlocks();
    ResetCodeBuffer();
  }

  if ((block = CreateBlock(start_pc, s_locals.block_instructions, metadata)) == nullptr || block->size == 0)
  {
    ERROR_LOG("Failed to create block at 0x{:08X}, falling back to uncached interpreter", start_pc);
    SetCodeLUT(start_pc, g_recompiler_functions.interpret_block);
    BacklinkBlocks(start_pc, g_recompiler_functions.interpret_block);
    JITWriteProtect(true);
    return;
  }

  JITWriteProtect(false);
  if (!CompileBlock(block))
  {
    ERROR_LOG("Failed to compile block at 0x{:08X}, falling back to uncached interpreter", start_pc);
    SetCodeLUT(start_pc, g_recompiler_functions.interpret_block);
    BacklinkBlocks(start_pc, g_recompiler_functions.interpret_block);
    JITWriteProtect(true);
    return;
  }

  SetBlockDispatch(block);
  JITWriteProtect(true);
}

void CPU::CodeCache::DiscardAndRecompileBlock(u32 start_pc)
{
  DEV_LOG("Discard block {:08X} with manual protection", start_pc);
  Block* block = LookupBlock(start_pc);
  DebugAssert(block && block->state == BlockState::Valid);
  InvalidateBlock(block, BlockState::NeedsRecompile);
  CompileOrRevalidateBlock(start_pc);
}

const void* CPU::CodeCache::CreateBlockLink(Block* block, void* code, u32 newpc)
{
  // self-linking should be handled by the caller
  DebugAssert(newpc != block->pc);

  const void* dst = g_recompiler_functions.dispatcher;
  if (g_settings.cpu_recompiler_block_linking)
  {
    const Block* next_block = LookupBlock(newpc);
    if (next_block)
    {
      dst = (next_block->state == BlockState::Valid) ? next_block->host_code :
                                                       ((next_block->state == BlockState::FallbackToInterpreter) ?
                                                          g_recompiler_functions.interpret_block :
                                                          g_recompiler_functions.compile_or_revalidate_block);
      DebugAssert(dst);
    }
    else
    {
      dst = g_recompiler_functions.compile_or_revalidate_block;
    }

    BlockLinkMap::iterator iter = s_locals.block_links.emplace(newpc, code);
    DebugAssert(block->num_exit_links < MAX_BLOCK_EXIT_LINKS);
    block->exit_links[block->num_exit_links++] = iter;
  }

  DEBUG_LOG("Linking {} with dst pc {:08X} to {}{}", code, newpc, dst,
            (dst == g_recompiler_functions.compile_or_revalidate_block) ? "[compiler]" : "");
  return dst;
}

const void* CPU::CodeCache::CreateSelfBlockLink(Block* block, void* code, const void* block_start)
{
  const void* dst = g_recompiler_functions.dispatcher;
  if (g_settings.cpu_recompiler_block_linking)
  {
    dst = block_start;

    BlockLinkMap::iterator iter = s_locals.block_links.emplace(block->pc, code);
    DebugAssert(block->num_exit_links < MAX_BLOCK_EXIT_LINKS);
    block->exit_links[block->num_exit_links++] = iter;
  }

  DEBUG_LOG("Self linking {} with dst pc {:08X} to {}", code, block->pc, dst);
  return dst;
}

void CPU::CodeCache::BacklinkBlocks(u32 pc, const void* dst)
{
  if (!g_settings.cpu_recompiler_block_linking)
    return;

  const auto link_range = s_locals.block_links.equal_range(pc);
  for (auto it = link_range.first; it != link_range.second; ++it)
  {
    DEBUG_LOG("Backlinking {} with dst pc {:08X} to {}{}", it->second, pc, dst,
              (dst == g_recompiler_functions.compile_or_revalidate_block) ? "[compiler]" : "");
    JITWriteProtect(false);
    EmitJump(it->second, dst, true);
  }
}

void CPU::CodeCache::UnlinkBlockExits(Block* block)
{
  const u32 num_exit_links = block->num_exit_links;
  for (u32 i = 0; i < num_exit_links; i++)
    s_locals.block_links.erase(block->exit_links[i]);
  block->num_exit_links = 0;
}

bool CPU::CodeCache::CommitCodeBuffer()
{
#ifndef NEEDS_JIT_WRITE_PROTECT
  if (s_locals.code_buffer_committed)
    return true;

#ifdef USE_CODE_BUFFER_SECTION
  MemMap::MemPrefault(s_code_buffer_storage, NEAR_CODE_PREFAULT_SIZE);
  MemMap::MemPrefault(s_code_buffer_storage + (RECOMPILER_CODE_CACHE_SIZE - RECOMPILER_FAR_CODE_CACHE_SIZE),
                      FAR_CODE_PREFAULT_SIZE);
#else
  if (!MemMap::MemCommit(s_locals.code_buffer_ptr, RECOMPILER_CODE_CACHE_SIZE, PageProtect::ReadWriteExecute))
    return false;
#endif

  s_locals.code_buffer_committed = true;
#endif
  return true;
}

void CPU::CodeCache::ResetCodeBuffer()
{
  JITWriteProtect(false);

  if (s_locals.code_used > 0 || s_locals.far_code_used > 0)
  {
    if (s_locals.code_used > 0)
    {
      std::memset(s_locals.code_ptr, 0, s_locals.code_used);
      MemMap::FlushInstructionCache(s_locals.code_ptr, s_locals.code_used);
    }

    if (s_locals.far_code_used > 0)
    {
      std::memset(s_locals.far_code_ptr, 0, s_locals.far_code_used);
      MemMap::FlushInstructionCache(s_locals.far_code_ptr, s_locals.far_code_used);
    }
  }

#ifdef USE_CODE_BUFFER_SECTION
  s_locals.code_ptr = s_code_buffer_storage;
#else
  s_locals.code_ptr = s_locals.code_buffer_ptr;
#endif
  s_locals.free_code_ptr = s_locals.code_ptr;
  s_locals.code_size = RECOMPILER_CODE_CACHE_SIZE - RECOMPILER_FAR_CODE_CACHE_SIZE;
  s_locals.code_used = 0;

  // Use half the far code size when memory exceptions aren't enabled. It's only used for backpatching.
  const u32 far_code_size = (!g_settings.cpu_recompiler_memory_exceptions) ? (RECOMPILER_FAR_CODE_CACHE_SIZE / 2) :
                                                                             RECOMPILER_FAR_CODE_CACHE_SIZE;
  s_locals.far_code_size = far_code_size;
  s_locals.far_code_ptr = (far_code_size > 0) ? (static_cast<u8*>(s_locals.code_ptr) + s_locals.code_size) : nullptr;
  s_locals.free_far_code_ptr = s_locals.far_code_ptr;
  s_locals.far_code_used = 0;

  CompileASMFunctions();
  ResetCodeLUT();
}

ALWAYS_INLINE_RELEASE void CPU::CodeCache::JITWriteProtect(bool enabled)
{
#ifdef NEEDS_JIT_WRITE_PROTECT
  if (enabled == s_locals.jit_write_protect_enabled)
    return;

  s_locals.jit_write_protect_enabled = enabled;
  pthread_jit_write_protect_np(enabled);
#endif
}

u8* CPU::CodeCache::GetFreeCodePointer()
{
  return s_locals.free_code_ptr;
}

u32 CPU::CodeCache::GetFreeCodeSpace()
{
  return s_locals.code_size - s_locals.code_used;
}

void CPU::CodeCache::CommitCode(u32 length)
{
  if (length == 0) [[unlikely]]
    return;

  MemMap::FlushInstructionCache(s_locals.free_code_ptr, length);

  Assert(length <= (s_locals.code_size - s_locals.code_used));
  s_locals.free_code_ptr += length;
  s_locals.code_used += length;
}

u8* CPU::CodeCache::GetFreeFarCodePointer()
{
  return s_locals.free_far_code_ptr;
}

u32 CPU::CodeCache::GetFreeFarCodeSpace()
{
  return s_locals.far_code_size - s_locals.far_code_used;
}

void CPU::CodeCache::CommitFarCode(u32 length)
{
  if (length == 0) [[unlikely]]
    return;

  MemMap::FlushInstructionCache(s_locals.free_far_code_ptr, length);

  Assert(length <= (s_locals.far_code_size - s_locals.far_code_used));
  s_locals.free_far_code_ptr += length;
  s_locals.far_code_used += length;
}

void CPU::CodeCache::AlignCode(u32 alignment)
{
  DebugAssert(Common::IsPow2(alignment));
  const u32 num_padding_bytes =
    std::min(static_cast<u32>(Common::AlignUpPow2(reinterpret_cast<uintptr_t>(s_locals.free_code_ptr), alignment) -
                              reinterpret_cast<uintptr_t>(s_locals.free_code_ptr)),
             GetFreeCodeSpace());

  if (num_padding_bytes > 0)
    EmitAlignmentPadding(s_locals.free_code_ptr, num_padding_bytes);

  s_locals.free_code_ptr += num_padding_bytes;
  s_locals.code_used += num_padding_bytes;
}

const void* CPU::CodeCache::GetInterpretUncachedBlockFunction()
{
  if (g_settings.gpu_pgxp_enable)
  {
    if (g_settings.gpu_pgxp_cpu)
      return reinterpret_cast<const void*>(InterpretUncachedBlock<PGXPMode::CPU>);
    else
      return reinterpret_cast<const void*>(InterpretUncachedBlock<PGXPMode::Memory>);
  }
  else
  {
    return reinterpret_cast<const void*>(InterpretUncachedBlock<PGXPMode::Disabled>);
  }
}

void CPU::CodeCache::CompileASMFunctions()
{
  JITWriteProtect(false);

#ifdef DUMP_CODE_SIZE_STATS
  s_locals.total_instructions_compiled = 0;
  s_locals.total_host_instructions_emitted = 0;
  s_locals.total_host_code_used_by_instructions = 0;
#endif

  const u32 asm_size = EmitASMFunctions(GetFreeCodePointer(), GetFreeCodeSpace());

#ifdef ENABLE_RECOMPILER_PROFILING
  MIPSPerfScope.Register(GetFreeCodePointer(), asm_size, "ASMFunctions");
#endif

  CommitCode(asm_size);
}

bool CPU::CodeCache::CompileBlock(Block* block)
{
  const void* host_code = nullptr;
  u32 host_code_size = 0;
  u32 host_far_code_size = 0;

#ifdef ENABLE_RECOMPILER
  if (g_settings.cpu_execution_mode == CPUExecutionMode::Recompiler)
    host_code = g_compiler->CompileBlock(block, &host_code_size, &host_far_code_size);
#endif

  block->host_code = host_code;
  block->host_code_size = host_code_size;

  if (!host_code)
  {
    ERROR_LOG("Failed to compile host code for block at 0x{:08X}", block->pc);
    block->state = BlockState::FallbackToInterpreter;
    return false;
  }

#ifdef DUMP_CODE_SIZE_STATS
  const u32 host_instructions = GetHostInstructionCount(host_code, host_code_size);
  s_locals.total_instructions_compiled += block->size;
  s_locals.total_host_instructions_emitted += host_instructions;
  s_locals.total_host_code_used_by_instructions += host_code_size;

  DEV_LOG(
    "0x{:08X}: {}/{}b for {}b ({}i), blowup: {:.2f}x, cache: {:.2f}%/{:.2f}%, ipi: {:.2f}/{:.2f}, bpi: {:.2f}/{:.2f}",
    block->pc, host_code_size, host_far_code_size, block->size * 4, block->size,
    static_cast<float>(host_code_size) / static_cast<float>(block->size * 4),
    (static_cast<float>(s_locals.code_used) / static_cast<float>(s_locals.code_size)) * 100.0f,
    (static_cast<float>(s_locals.far_code_used) / static_cast<float>(s_locals.far_code_size)) * 100.0f,
    static_cast<float>(host_instructions) / static_cast<float>(block->size),
    static_cast<float>(s_locals.total_host_instructions_emitted) /
      static_cast<float>(s_locals.total_instructions_compiled),
    static_cast<float>(block->host_code_size) / static_cast<float>(block->size),
    static_cast<float>(s_locals.total_host_code_used_by_instructions) /
      static_cast<float>(s_locals.total_instructions_compiled));
#endif

#if 0
  Log_DebugPrint("***HOST CODE**");
  DisassembleAndLogHostCode(host_code, host_code_size);
#endif

  return true;
}

void CPU::CodeCache::AddLoadStoreInfo(void* code_address, u32 code_size, u32 guest_pc, const void* thunk_address)
{
  DebugAssert(code_size < std::numeric_limits<u8>::max());

  auto iter = s_locals.fastmem_backpatch_info.find(code_address);
  if (iter != s_locals.fastmem_backpatch_info.end())
    s_locals.fastmem_backpatch_info.erase(iter);

  LoadstoreBackpatchInfo info;
  info.thunk_address = thunk_address;
  info.guest_pc = guest_pc;
  info.guest_block = 0;
  info.base_version = 0;
  info.code_size = static_cast<u8>(code_size);
  s_locals.fastmem_backpatch_info.emplace(code_address, info);
}

void CPU::CodeCache::AddLoadStoreInfo(void* code_address, u32 code_size, u32 guest_pc, u32 guest_block, u8 base_version,
                                      TickCount cycles, u32 gpr_bitmask, u8 address_register, u8 data_register,
                                      MemoryAccessSize size, bool is_signed, bool is_load)
{
  DebugAssert(code_size < std::numeric_limits<u8>::max());
  DebugAssert(cycles >= 0 && cycles < std::numeric_limits<u16>::max());

  auto iter = s_locals.fastmem_backpatch_info.find(code_address);
  if (iter != s_locals.fastmem_backpatch_info.end())
    s_locals.fastmem_backpatch_info.erase(iter);

  LoadstoreBackpatchInfo info;
  info.thunk_address = nullptr;
  info.guest_pc = guest_pc;
  info.guest_block = guest_block;
  info.base_version = base_version;
  info.gpr_bitmask = gpr_bitmask;
  info.cycles = static_cast<u16>(cycles);
  info.address_register = address_register;
  info.data_register = data_register;
  info.size = static_cast<u16>(size);
  info.is_signed = is_signed;
  info.is_load = is_load;
  info.code_size = static_cast<u8>(code_size);
  s_locals.fastmem_backpatch_info.emplace(code_address, info);
}

PageFaultHandler::HandlerResult CPU::CodeCache::HandleFastmemException(void* exception_pc, void* fault_address,
                                                                       bool is_write)
{
  PhysicalMemoryAddress guest_address;

#ifdef ENABLE_MMAP_FASTMEM
  if (g_settings.cpu_fastmem_mode == CPUFastmemMode::MMap && !g_state.cop0_regs.sr.Isc)
  {
    if (!g_state.fastmem_base || static_cast<u8*>(fault_address) < static_cast<u8*>(g_state.fastmem_base) ||
        (static_cast<u8*>(fault_address) - static_cast<u8*>(g_state.fastmem_base)) >=
          static_cast<ptrdiff_t>(Bus::FASTMEM_ARENA_SIZE))
    {
      return PageFaultHandler::HandlerResult::ExecuteNextHandler;
    }

    guest_address = static_cast<PhysicalMemoryAddress>(
      static_cast<ptrdiff_t>(static_cast<u8*>(fault_address) - static_cast<u8*>(g_state.fastmem_base)));

    // if we're writing to ram, let it go through a few times, and use manual block protection to sort it out
    // TODO: path for manual protection to return back to read-only pages
    // Mirrors are not mapped in the fastmem arena, so faults there need to be backpatched instead.
    if (GetSegmentForAddress(guest_address) != CPU::Segment::KSEG2 &&
        VirtualAddressToPhysical(guest_address) < Bus::GetUnmirroredRAMSize())
    {
      DebugAssert(is_write);
      DEV_LOG("Ignoring fault due to RAM write @ 0x{:08X}", guest_address);
      InvalidateBlocksWithPageIndex(Bus::GetRAMCodePageIndex(guest_address));
      return PageFaultHandler::HandlerResult::ContinueExecution;
    }
  }
  else
#endif
  {
    // LUT fastmem - we can't compute the address, except for scratchpad pages, which fault in a sentinel page. With
    // the cache isolated, don't rely on the OS reporting the correct fault address for the kernel half.
    guest_address = std::numeric_limits<PhysicalMemoryAddress>::max();
    if (const u8* sentinel = Bus::GetLUTFastmemScratchpadSentinel())
    {
      const uintptr_t offset = reinterpret_cast<uintptr_t>(fault_address) - reinterpret_cast<uintptr_t>(sentinel);
      if (offset < SCRATCHPAD_SIZE)
        guest_address = SCRATCHPAD_ADDR | static_cast<PhysicalMemoryAddress>(offset);
    }
  }

  auto iter = s_locals.fastmem_backpatch_info.find(exception_pc);
  if (iter == s_locals.fastmem_backpatch_info.end())
    return PageFaultHandler::HandlerResult::ExecuteNextHandler;

  DEV_LOG("Page fault handler invoked at PC={} Address={} {}, fastmem offset {:08X}", exception_pc, fault_address,
          is_write ? "(write)" : "(read)", guest_address);

  const LoadstoreBackpatchInfo& info = iter->second;
  DEV_LOG("Backpatching {} at {}[{}] (pc {:08X} addr {:08X}): Bitmask {:08X} Addr {} Data {} Size {} Signed {:02X}",
          info.is_load ? "load" : "store", exception_pc, info.code_size, info.guest_pc, guest_address, info.gpr_bitmask,
          static_cast<unsigned>(info.address_register), static_cast<unsigned>(info.data_register),
          info.AccessSizeInBytes(), static_cast<unsigned>(info.is_signed));

  JITWriteProtect(false);

  const FastmemFaultFlags type = ((guest_address & SCRATCHPAD_ADDR_MASK) == SCRATCHPAD_ADDR) ?
                                   FastmemFaultFlags::Scratchpad :
                                   FastmemFaultFlags::Other;
  BackpatchLoadStore(iter, type);

  Block* block = LookupBlock(info.guest_block);
  if (block)
  {
    if (info.base_version && !g_state.cop0_regs.sr.Isc && !Bus::CanUseFastmemForAddress(guest_address))
    {
      // The arena and sentinel are page-aligned, and unmapped LUT pages fault at the offset within the page.
      BackpatchLaterLoadStores(
        block, iter, type, static_cast<u32>(reinterpret_cast<uintptr_t>(fault_address) & Bus::FASTMEM_LUT_PAGE_MASK));
    }

    // This is a bit annoying, we have to remove it from the page list if it's a RAM block.
    DEV_LOG("Queuing block {:08X} for recompilation due to backpatch", block->pc);
    RemoveBlockFromPageList(block);
    InvalidateBlock(block, BlockState::NeedsRecompile);

    // Need to reset the recompile count, otherwise it'll get trolled into an interpreter fallback for only backpatches.
    block->compile_frame = System::GetFrameNumber();
    block->compile_count = 0;
  }

  JITWriteProtect(true);

  s_locals.fastmem_backpatch_info.erase(iter);
  return PageFaultHandler::HandlerResult::ContinueExecution;
}

CPU::CodeCache::FastmemFaultFlags CPU::CodeCache::GetFastmemFaultFlags(u32 guest_pc)
{
  const auto iter = s_locals.fastmem_faulting_pcs.find(guest_pc);
  return (iter != s_locals.fastmem_faulting_pcs.end()) ? iter->second : FastmemFaultFlags::None;
}

void CPU::CodeCache::BackpatchLoadStore(BackpatchMap::iterator iter, FastmemFaultFlags type)
{
  // Remember the site for recompilation as well as patching the current execution.
  const LoadstoreBackpatchInfo& info = iter->second;
  FastmemFaultFlags& flags = s_locals.fastmem_faulting_pcs[info.guest_pc];
  flags |= type;

  Recompiler::BackpatchLoadStore(iter->first, info, (flags & FastmemFaultFlags::Scratchpad) != FastmemFaultFlags::None);
}

void CPU::CodeCache::BackpatchLaterLoadStores(const Block* block, BackpatchMap::iterator iter, FastmemFaultFlags type,
                                              u32 offset)
{
  const LoadstoreBackpatchInfo& info = iter->second;
  const Instruction fault = block->Instructions()[(info.guest_pc - block->pc) / sizeof(Instruction)];

  const u32 base = offset - fault.i.imm_sext32();
  const u32 limit =
    (type == FastmemFaultFlags::Scratchpad) ? static_cast<u32>(SCRATCHPAD_SIZE) : Bus::FASTMEM_LUT_PAGE_SIZE;
  const void* end = static_cast<const u8*>(block->host_code) + block->host_code_size;
  for (++iter; iter != s_locals.fastmem_backpatch_info.end() && iter->first < end;)
  {
    if (GetFreeFarCodeSpace() < Recompiler::MIN_CODE_RESERVE_FOR_BLOCK)
      break;

    auto candidate = iter++;
    const LoadstoreBackpatchInfo& site = candidate->second;
    if (site.base_version != info.base_version)
      continue;

    const Instruction inst = block->Instructions()[(site.guest_pc - block->pc) / sizeof(Instruction)];
    if (inst.i.rs != fault.i.rs)
      continue;

    // Stay within the faulting page or the scratchpad. Unsigned subtraction also rejects underflow.
    const u32 predicted = base + inst.i.imm_sext32();
    if (predicted >= limit)
      continue;

    BackpatchLoadStore(candidate, type);
    s_locals.fastmem_backpatch_info.erase(candidate);
  }
}

void CPU::CodeCache::RemoveBackpatchInfoForRange(const void* host_code, u32 size)
{
  const u8* start = static_cast<const u8*>(host_code);
  const u8* end = start + size;

  auto start_iter = s_locals.fastmem_backpatch_info.lower_bound(start);
  if (start_iter == s_locals.fastmem_backpatch_info.end())
    return;

  // this might point to another block, so bail out in that case
  if (start_iter->first >= end)
    return;

  // find the end point, or last instruction in the range
  auto end_iter = start_iter;
  do
  {
    ++end_iter;
  } while (end_iter != s_locals.fastmem_backpatch_info.end() && end_iter->first < end);

  // erase the whole range at once
  s_locals.fastmem_backpatch_info.erase(start_iter, end_iter);
}
