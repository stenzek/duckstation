// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "cpu_test_harness.h"

#include "core/cpu_code_cache.h"
#include "core/cpu_core.h"
#include "core/cpu_core_private.h"
#include "core/cpu_disasm.h"
#include "core/cpu_pgxp.h"

#include "common/small_string.h"
#include "common/xorshift_prng.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace CPUTestHarness;
using namespace Mips::Encoder;

static constexpr u32 NUM_PROGRAMS = 150; // for each combination of settings
static constexpr u32 PROGRAM_LENGTH = 70;
static constexpr u32 PROGRAM_LOOPS = 3;

static constexpr u32 HANDLER_BASE = 0x80000080u;
static constexpr u32 DATA_BASE = 0x80020000u;
static constexpr u32 DATA_SIZE = 0x400u;
static constexpr s16 RESULT_OFFSET = 0x100;
static constexpr s16 STORE_OFFSET = 0x200;
static constexpr s16 HANDLER_RESULT_OFFSET = 0x300;

// Relative to timer 0.
static constexpr s16 I_STAT_OFFSET = -0x90;
static constexpr s16 TIMER2_COUNTER_OFFSET = 0x20;
static constexpr s16 TIMER2_MODE_OFFSET = 0x24;

static constexpr u32 GTE_NCLIP = 0x4B400006u;
static constexpr u32 GTE_RTPS = 0x4A180001u;
static constexpr u32 MFC2_MAC1 = 0x4809C800u;    // mfc2 $t1, $25
static constexpr u32 CFC2_FLAG = 0x4849F800u;    // cfc2 $t1, $31
static constexpr u32 LWC2_S0 = 0xCA000000u;      // lwc2 $0, 0($s0)
static constexpr u32 SWC2_MAC1_S0 = 0xEA190000u; // swc2 $25, 0($s0)

static constexpr std::array<Reg, 8> s_regs = {{Reg::A0, Reg::A1, Reg::A2, Reg::A3, Reg::T0, Reg::T1, Reg::T2, Reg::T3}};

static constexpr std::array<u32, 12> s_interesting_values = {{
  0u,
  0x7FFu,
  0x800u,
  0xFFFFFu,
  0x100000u,
  0x7FFFFFFFu,
  0xFFFFFFFFu,
  0xFFFFF800u,
  0xFFFFF7FFu,
  0xFFF00000u,
  0xFFEFFFFFu,
  0x80000000u,
}};

struct RandomProgram
{
  std::array<u32, s_regs.size()> values;
  std::vector<u32> code;
};

struct RunResult
{
  u32 ticks;
  std::array<u32, DATA_SIZE / sizeof(u32)> data;
};

// Compares the recompiler against the cached interpreter, so it only needs to run once.
class CPURandomPrograms : public ExecutionModeTest
{
protected:
  void SetUp() override
  {
    m_old_settings = g_settings;
    ExecutionModeTest::SetUp();

    // Run events in the middle of programs.
    s_event->SetPeriodAndSchedule(211);
  }

  void TearDown() override
  {
    s_event->SetPeriodAndSchedule(1000000);
    ResetMemory(m_old_settings.cpu_ram_size, m_old_settings.cpu_fastmem_mode);
    g_settings = m_old_settings;
  }

  static RandomProgram Generate(XorShift128PlusPlus& rng, bool memory_exceptions);
  static RunResult Run(const RandomProgram& prog, CPUExecutionMode mode);
  static void Compare(XorShift128PlusPlus& rng);

  Settings m_old_settings;
};

} // namespace

RandomProgram CPURandomPrograms::Generate(XorShift128PlusPlus& rng, bool memory_exceptions)
{
  RandomProgram prog;
  for (u32& value : prog.values)
  {
    value = rng.NextRange(2) ? s_interesting_values[rng.NextRange(s_interesting_values.size())] :
                               static_cast<u32>(rng.Next());
  }

  // Using the same register again makes it more likely that instructions depend on each other.
  Reg last_reg = s_regs[0];
  const auto rand_reg = [&rng, &last_reg]() {
    if (rng.NextRange(2))
      last_reg = s_regs[rng.NextRange(s_regs.size())];
    return last_reg;
  };

  std::vector<u32>& code = prog.code;
  code = {lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)),
          lui(Reg::S0, static_cast<u16>(DATA_BASE >> 16)),
          lui(Reg::S2, static_cast<u16>(CPU::SCRATCHPAD_ADDR >> 16)),
          ori(Reg::S3, Reg::S2, 0x1100),
          mfc0(Reg::S4, 12),
          nop(),
          GTE_NCLIP};

  // Some registers are constants to the recompiler, the rest are loaded.
  for (u32 i = 0; i < s_regs.size(); i++)
  {
    if (rng.NextRange(3) == 0)
    {
      code.push_back(lui(s_regs[i], static_cast<u16>(prog.values[i] >> 16)));
      code.push_back(ori(s_regs[i], s_regs[i], static_cast<u16>(prog.values[i])));
    }
    else
    {
      code.push_back(lw(s_regs[i], static_cast<s16>(i * sizeof(u32)), Reg::S0));
    }
  }
  code.push_back(nop());
  code.push_back(mthi(Reg::A0));
  code.push_back(mtlo(Reg::A1));
  code.push_back(addiu(Reg::S1, Reg::R0, PROGRAM_LOOPS));

  // Timer 2 counts ticks, so reading it checks the timing in the middle of the program.
  code.push_back(sw(Reg::R0, TIMER2_MODE_OFFSET, Reg::S3));

  const size_t loop_start = code.size();
  bool in_delay_slot = false;
  while (code.size() < (loop_start + PROGRAM_LENGTH) || in_delay_slot)
  {
    // The order that arguments are evaluated in depends on the compiler, so generate them all here.
    const Reg rd = rand_reg();
    const Reg rs = rand_reg();
    const Reg rt = rand_reg();
    const u32 offset = rng.NextRange(32);
    const bool alt = (rng.NextRange(2) != 0);
    const u16 imm = static_cast<u16>(rng.Next());
    const s16 word_offset = static_cast<s16>(offset & ~3u);
    const s16 branch_offset = static_cast<s16>(4 + (offset % 6) * sizeof(u32));

    // No branches or exceptions in delay slots.
    const u32 op = rng.NextRange(in_delay_slot ? 30 : 36);
    in_delay_slot = false;
    switch (op)
    {
      case 0:
        code.push_back(mult(rs, rt));
        break;
      case 1:
        code.push_back(multu(rs, rt));
        break;
      case 2:
        code.push_back(div(rs, rt));
        break;
      case 3:
        code.push_back(divu(rs, rt));
        break;
      case 4:
        code.push_back(alt ? mult(Reg::R0, rt) : multu(rs, Reg::R0));
        break;
      case 5:
        code.push_back(mfhi(rd));
        break;
      case 6:
        code.push_back(mflo(rd));
        break;
      case 7:
        code.push_back(alt ? mthi(rs) : mtlo(rs));
        break;
      case 8:
        code.push_back(alt ? GTE_NCLIP : GTE_RTPS);
        break;
      case 9:
        code.push_back(alt ? MFC2_MAC1 : CFC2_FLAG);
        break;
      case 10:
        code.push_back(LWC2_S0 | ((offset % 6) << 16) | static_cast<u16>(word_offset));
        break;
      case 11:
        code.push_back(SWC2_MAC1_S0 | static_cast<u16>(STORE_OFFSET + word_offset));
        break;
      case 12:
        code.push_back(lw(rd, word_offset, Reg::S0));
        break;
      case 13:
        code.push_back(alt ? lb(rd, static_cast<s16>(offset), Reg::S0) : lbu(rd, static_cast<s16>(offset), Reg::S0));
        break;
      case 14:
        code.push_back(alt ? lh(rd, static_cast<s16>(offset & ~1u), Reg::S0) :
                             lhu(rd, static_cast<s16>(offset & ~1u), Reg::S0));
        break;
      case 15:
      case 16:
        code.push_back(alt ? lwl(rd, static_cast<s16>(offset), Reg::S0) : lwr(rd, static_cast<s16>(offset), Reg::S0));
        break;
      case 17:
        code.push_back(sw(rt, STORE_OFFSET + word_offset, Reg::S0));
        break;
      case 18:
        code.push_back(alt ? sb(rt, STORE_OFFSET + static_cast<s16>(offset), Reg::S0) :
                             sh(rt, STORE_OFFSET + static_cast<s16>(offset & ~1u), Reg::S0));
        break;
      case 19:
        code.push_back(alt ? swl(rt, STORE_OFFSET + static_cast<s16>(offset), Reg::S0) :
                             swr(rt, STORE_OFFSET + static_cast<s16>(offset), Reg::S0));
        break;
      case 20:
        code.push_back(lw(rd, word_offset, Reg::S2));
        break;
      case 21:
        code.push_back(sw(rt, word_offset, Reg::S2));
        break;
      case 22:
        code.push_back(lw(rd, alt ? I_STAT_OFFSET : (I_STAT_OFFSET + 4), Reg::S3));
        break;
      case 23:
        code.push_back(lhu(rd, TIMER2_COUNTER_OFFSET, Reg::S3));
        break;
      case 24:
        code.push_back(alt ? addu(rd, rs, rt) : subu(rd, rs, rt));
        break;
      case 25:
        code.push_back(alt ? slt(rd, rs, rt) : xorr(rd, rs, rt));
        break;
      case 26:
        code.push_back(addiu(rd, rs, static_cast<s16>(imm)));
        break;
      case 27:
        code.push_back(alt ? lui(rd, imm) : ori(rd, Reg::R0, imm));
        break;
      case 28:
        code.push_back(mtc0(Reg::S4, 12));
        break;
      case 29:
        code.push_back(nop());
        break;

      case 30:
        code.push_back(beq(rs, alt ? Reg::R0 : rt, branch_offset));
        in_delay_slot = true;
        break;
      case 31:
        code.push_back(bne(rs, rt, branch_offset));
        in_delay_slot = true;
        break;
      case 32:
        code.push_back(alt ? bgez(rs, branch_offset) : bltz(rs, branch_offset));
        in_delay_slot = true;
        break;
      case 33:
        code.push_back(syscall());
        break;

      // The recompiler only checks for these with memory exceptions enabled.
      case 34:
        code.push_back(memory_exceptions ? add(rd, rs, rt) : addu(rd, rs, rt));
        break;
      case 35:
      {
        const s16 access_offset = word_offset + static_cast<s16>(memory_exceptions ? 1 : 0);
        code.push_back(alt ? lw(rd, access_offset, Reg::S0) : sw(rt, STORE_OFFSET + access_offset, Reg::S0));
      }
      break;
    }
  }

  // Branches near the end of the body can land here.
  code.insert(code.end(), 8, nop());
  code.push_back(addiu(Reg::S1, Reg::S1, -1));
  code.push_back(
    bgtz(Reg::S1, static_cast<s16>((static_cast<s32>(loop_start) - static_cast<s32>(code.size()) - 1) * 4)));
  code.push_back(mult(Reg::A0, Reg::A1));

  // Store everything so the results can be compared, the recompiler doesn't write back registers on exit.
  for (u32 i = 0; i < s_regs.size(); i++)
    code.push_back(sw(s_regs[i], static_cast<s16>(RESULT_OFFSET + i * sizeof(u32)), Reg::S0));
  code.push_back(mfhi(Reg::V0));
  code.push_back(mflo(Reg::V1));
  code.push_back(sw(Reg::V0, RESULT_OFFSET + 0x20, Reg::S0));
  code.push_back(sw(Reg::V1, RESULT_OFFSET + 0x24, Reg::S0));
  code.push_back(lhu(Reg::V0, TIMER2_COUNTER_OFFSET, Reg::S3));
  code.push_back(nop());
  code.push_back(sw(Reg::V0, RESULT_OFFSET + 0x28, Reg::S0));
  code.insert(code.end(), 4, nop());

  code.push_back(sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT));
  code.push_back(j(PROGRAM_BASE + static_cast<u32>((code.size() - 1) * sizeof(u32))));
  code.push_back(nop());
  return prog;
}

RunResult CPURandomPrograms::Run(const RandomProgram& prog, CPUExecutionMode mode)
{
  // Exceptions store lo, and continue after the instruction that raised them.
  static constexpr std::array handler = {
    mfc0(Reg::K0, 14), mflo(Reg::K1), nop(), addiu(Reg::K0, Reg::K0, 4), sw(Reg::K1, HANDLER_RESULT_OFFSET, Reg::S0),
    jr(Reg::K0),       rfe()};

  g_settings.cpu_execution_mode = mode;

  u8* const data = &g_bus.unprotected_ram[DATA_BASE & g_bus.ram_mask];
  std::memset(data, 0, DATA_SIZE);
  std::memcpy(data, prog.values.data(), sizeof(prog.values));
  std::memcpy(&g_bus.unprotected_ram[HANDLER_BASE & g_bus.ram_mask], handler.data(), sizeof(handler));
  std::memcpy(&g_bus.unprotected_ram[PROGRAM_BASE & g_bus.ram_mask], prog.code.data(), prog.code.size() * sizeof(u32));
  CPU::g_state.scratchpad.fill(0);
  std::memset(&CPU::g_state.gte_regs, 0, sizeof(CPU::g_state.gte_regs));
  CPU::ClearICache();

  // Only invalidating the blocks falls back to the interpreter after a few programs.
  CPU::CodeCache::Reset();
  DeactivateCRTCEvent();

  // First run warms up the icache, and backpatches loads and stores.
  RunResult result;
  for (u32 i = 0; i < 2; i++)
  {
    // The recompiler doesn't write back registers on exit.
    std::ranges::fill(CPU::g_state.regs.r, 0u);
    CPU::g_state.load_delay_reg = CPU::Reg::count;
    CPU::g_state.next_load_delay_reg = CPU::Reg::count;
    CPU::SetPC(PROGRAM_BASE);

    const u32 start_ticks = static_cast<u32>(TimingEvents::GetGlobalTickCounter()) + CPU::GetPendingTicks();
    CPU::Execute();
    result.ticks = static_cast<u32>(TimingEvents::GetGlobalTickCounter()) + CPU::GetPendingTicks() - start_ticks;
  }

  std::memcpy(result.data.data(), data, DATA_SIZE);
  return result;
}

void CPURandomPrograms::Compare(XorShift128PlusPlus& rng)
{
  for (u32 i = 0; i < NUM_PROGRAMS; i++)
  {
    const RandomProgram prog = Generate(rng, g_settings.cpu_recompiler_memory_exceptions);
    const RunResult expected = Run(prog, CPUExecutionMode::CachedInterpreter);
    const RunResult actual = Run(prog, CPUExecutionMode::Recompiler);
    if (expected.ticks == actual.ticks && expected.data == actual.data)
      continue;

    std::string message = fmt::format("Program {}: {} ticks, expected {}\n", i, actual.ticks, expected.ticks);
    for (u32 j = 0; j < expected.data.size(); j++)
    {
      if (expected.data[j] != actual.data[j])
      {
        fmt::format_to(std::back_inserter(message), "0x{:08X}: 0x{:08X}, expected 0x{:08X}\n",
                       DATA_BASE + j * sizeof(u32), actual.data[j], expected.data[j]);
      }
    }
    for (u32 j = 0; j < prog.values.size(); j++)
      fmt::format_to(std::back_inserter(message), "value {}: 0x{:08X}\n", j, prog.values[j]);
    for (u32 j = 0; j < prog.code.size(); j++)
    {
      const u32 pc = PROGRAM_BASE + j * sizeof(u32);
      SmallString disasm;
      CPU::DisassembleInstruction(&disasm, pc, prog.code[j]);
      fmt::format_to(std::back_inserter(message), "{:08X}: {:08X} {}\n", pc, prog.code[j], disasm.view());
    }

    FAIL() << message;
  }
}

// Random programs must take the same number of ticks and produce the same results in the cached interpreter and the
// recompiler, which share the same block timing.
TEST_P(CPURandomPrograms, RecompilerMatchesCachedInterpreter)
{
  XorShift128PlusPlus rng(12345);
  for (const CPUFastmemMode fastmem_mode : FASTMEM_MODES)
  {
    for (const bool memory_exceptions : {false, true})
    {
      // Memory exceptions disable fastmem.
      if (memory_exceptions && fastmem_mode != CPUFastmemMode::Disabled)
        continue;

      for (const PGXPMode pgxp_mode : {PGXPMode::Disabled, PGXPMode::Memory, PGXPMode::CPU})
      {
        for (const bool icache : {false, true})
        {
          SCOPED_TRACE(fmt::format("fastmem={} memory_exceptions={} pgxp={} icache={}",
                                   Settings::GetCPUFastmemModeName(fastmem_mode), memory_exceptions,
                                   static_cast<u32>(pgxp_mode), icache));

          g_settings.cpu_recompiler_memory_exceptions = memory_exceptions;
          g_settings.cpu_recompiler_icache = icache;
          ResetMemory(g_settings.cpu_ram_size, fastmem_mode);
          CPU::g_state.cop0_regs.sr.CE2 = true;
          if (pgxp_mode != PGXPMode::Disabled)
          {
            g_settings.gpu_pgxp_enable = true;
            g_settings.gpu_pgxp_cpu = (pgxp_mode == PGXPMode::CPU);
            CPU::PGXP::Initialize();
          }

          Compare(rng);

          if (pgxp_mode != PGXPMode::Disabled)
          {
            CPU::PGXP::Shutdown();
            g_settings.gpu_pgxp_enable = false;
            g_settings.gpu_pgxp_cpu = false;
          }

          if (HasFatalFailure())
            return;
        }
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, CPURandomPrograms, ::testing::Values(CPUExecutionMode::Recompiler),
                         GetExecutionModeTestName);
