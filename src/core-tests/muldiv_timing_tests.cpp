// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "cpu_test_harness.h"

#include "core/cpu_code_cache.h"
#include "core/cpu_core.h"
#include "core/cpu_core_private.h"

#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace {

using namespace CPUTestHarness;
using namespace Mips::Encoder;

static constexpr u32 DATA_BASE = 0x80020000u;
static constexpr u32 RESULT_OFFSET = 0x100u;
static constexpr u32 PADDING_NOPS = 8;

/// Cycles taken by mult before the result can be read, from the magnitude of rs.
static constexpr u32 MultCycles(u32 rs, bool sign)
{
  const u32 magnitude = (sign && static_cast<s32>(rs) < 0) ? ~rs : rs;
  return (magnitude < 0x800) ? 6 : ((magnitude < 0x100000) ? 9 : 13);
}

static constexpr u32 DIV_CYCLES = 36;

static constexpr std::array<u32, 12> s_interesting_values = {{
  0u,
  0x7FFu,
  0x800u,
  0xFFFFFu,
  0x100000u,
  0x7FFFFFFFu,
  0xFFFFFFFFu, // -1
  0xFFFFF800u, // -2048
  0xFFFFF7FFu, // -2049
  0xFFF00000u, // -1048576
  0xFFEFFFFFu, // -1048577
  0x80000000u,
}};

class MulDivTiming : public ExecutionModeTest
{
protected:
  void SetUp() override
  {
    ExecutionModeTest::SetUp();
    CPU::g_state.cop0_regs.sr.CE2 = true;
  }

  static u32 GetTicks() { return static_cast<u32>(TimingEvents::GetGlobalTickCounter()) + CPU::GetPendingTicks(); }

  static void WriteRAM(u32 address, const void* data, size_t size)
  {
    std::memcpy(&g_bus.unprotected_ram[address & g_bus.ram_mask], data, size);
  }

  /// Runs prologue, then body repeated the specified number of times, returns the number of ticks taken.
  static u32 RunProgram(const std::vector<u32>& prologue, const std::vector<u32>& body, u32 reps)
  {
    std::vector<u32> code;
    code.push_back(lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)));
    code.push_back(lui(Reg::S0, static_cast<u16>(DATA_BASE >> 16)));
    code.insert(code.end(), prologue.begin(), prologue.end());

    // Padding ensures nothing is in flight coming in to or out of the body.
    code.insert(code.end(), PADDING_NOPS, nop());
    for (u32 i = 0; i < reps; i++)
      code.insert(code.end(), body.begin(), body.end());
    code.insert(code.end(), PADDING_NOPS, nop());

    code.push_back(sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT));
    code.push_back(nop());
    code.push_back(nop());

    // Has to fit in the icache, otherwise we're measuring refills.
    EXPECT_LE(code.size() * sizeof(u32), static_cast<size_t>(CPU::ICACHE_SIZE));
    WriteRAM(PROGRAM_BASE, code.data(), code.size() * sizeof(u32));
    CPU::ClearICache();

    // Only invalidating the blocks falls back to the interpreter after a few programs.
    CPU::CodeCache::Reset();
    DeactivateCRTCEvent();

    // First run warms up the icache.
    u32 ticks = 0;
    for (u32 i = 0; i < 2; i++)
    {
      CPU::SetPC(PROGRAM_BASE);
      ticks = GetTicks();
      CPU::Execute();
      ticks = GetTicks() - ticks;
    }

    return ticks;
  }

  /// Returns the number of ticks that each repetition of body takes.
  static u32 TicksPerIteration(const std::vector<u32>& prologue, const std::vector<u32>& body, u32 reps = 16)
  {
    const u32 ticks = RunProgram(prologue, body, reps * 2) - RunProgram(prologue, body, reps);
    EXPECT_EQ(ticks % reps, 0u);
    return ticks / reps;
  }

  /// The operation and the stalling instruction together take the specified number of cycles, any instructions
  /// between them absorb the busy cycles.
  static u32 ExpectedStall(u32 cycles, u32 instructions_between)
  {
    return (cycles > (instructions_between + 2)) ? (cycles - (instructions_between + 2)) : 0;
  }

  /// Sets $a0 = rs and $a1 = 3, either as constants the recompiler can see, or loaded from memory.
  static std::vector<u32> MakeOperandPrologue(u32 rs, bool constant)
  {
    if (constant)
      return {lui(Reg::A0, static_cast<u16>(rs >> 16)), ori(Reg::A0, Reg::A0, static_cast<u16>(rs)),
              ori(Reg::A1, Reg::R0, 3)};

    const u32 values[2] = {rs, 3};
    WriteRAM(DATA_BASE, values, sizeof(values));
    return {lw(Reg::A0, 0, Reg::S0), lw(Reg::A1, 4, Reg::S0), nop()};
  }
};

} // namespace

TEST_P(MulDivTiming, MultStallOnRead)
{
  for (const bool constant : {false, true})
  {
    for (const bool sign : {true, false})
    {
      for (const u32 rs : s_interesting_values)
      {
        for (const u32 nops : {0u, 1u, 4u, 7u, 10u, 12u})
        {
          std::vector<u32> body = {sign ? mult(Reg::A0, Reg::A1) : multu(Reg::A0, Reg::A1)};
          body.insert(body.end(), nops, nop());
          body.push_back(mflo(Reg::V0));
          body.insert(body.end(), 2, nop());
          EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(rs, constant), body),
                    static_cast<u32>(body.size()) + ExpectedStall(MultCycles(rs, sign), nops))
            << (sign ? "mult" : "multu") << " rs=0x" << std::hex << rs << std::dec << " read after " << nops << " nops"
            << (constant ? " (constant)" : "");
        }
      }
    }
  }
}

TEST_P(MulDivTiming, MultCommutativeUsesRs)
{
  // Only rs determines the timing, even when it is the constant operand and the recompiler swaps them.
  for (const auto [rs, rt] : {std::pair<u32, u32>(0x7FFFFFFFu, 3u), std::pair<u32, u32>(3u, 0x7FFFFFFFu)})
  {
    WriteRAM(DATA_BASE + sizeof(u32), &rt, sizeof(rt));
    const std::vector<u32> prologue = {lui(Reg::A0, static_cast<u16>(rs >> 16)),
                                       ori(Reg::A0, Reg::A0, static_cast<u16>(rs)), lw(Reg::A1, 4, Reg::S0), nop()};
    const std::vector<u32> body = {mult(Reg::A0, Reg::A1), mflo(Reg::V0), nop(), nop()};
    EXPECT_EQ(TicksPerIteration(prologue, body), static_cast<u32>(body.size()) + ExpectedStall(MultCycles(rs, true), 0))
      << "rs=0x" << std::hex << rs << " rt=0x" << rt;
  }
}

TEST_P(MulDivTiming, DivStallOnRead)
{
  for (const bool constant : {false, true})
  {
    for (const bool sign : {true, false})
    {
      for (const u32 nops : {0u, 1u, 10u, 25u})
      {
        std::vector<u32> body = {sign ? div(Reg::A0, Reg::A1) : divu(Reg::A0, Reg::A1)};
        body.insert(body.end(), nops, nop());
        body.push_back(mfhi(Reg::V0));
        body.insert(body.end(), 2, nop());
        EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(1000, constant), body),
                  static_cast<u32>(body.size()) + ExpectedStall(DIV_CYCLES, nops))
          << (sign ? "div" : "divu") << " read after " << nops << " nops" << (constant ? " (constant)" : "");
      }
    }
  }
}

TEST_P(MulDivTiming, StallOnNextOperation)
{
  for (const bool constant : {false, true})
  {
    for (const u32 nops : {0u, 3u, 7u, 12u})
    {
      std::vector<u32> body = {mult(Reg::A0, Reg::A1)};
      body.insert(body.end(), nops, nop());
      EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(0x100000u, constant), body),
                static_cast<u32>(body.size()) + ExpectedStall(13, nops))
        << "mult repeated after " << nops << " nops" << (constant ? " (constant)" : "");
    }
  }
}

TEST_P(MulDivTiming, StallOnWrite)
{
  for (const u32 nops : {0u, 3u})
  {
    for (const bool hi : {false, true})
    {
      std::vector<u32> body = {mult(Reg::A0, Reg::A1)};
      body.insert(body.end(), nops, nop());
      body.push_back(hi ? mthi(Reg::A1) : mtlo(Reg::A1));
      body.insert(body.end(), 2, nop());
      EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(0x800u, false), body),
                static_cast<u32>(body.size()) + ExpectedStall(9, nops))
        << (hi ? "mthi" : "mtlo") << " after " << nops << " nops";
    }
  }
}

// Same thing, but with the operation and the read in different blocks.
TEST_P(MulDivTiming, StallAcrossBranch)
{
  for (const bool constant : {false, true})
  {
    for (const u32 nops : {0u, 2u, 5u, 12u})
    {
      // Constants aren't known after a branch, so they have to be set in each repetition.
      std::vector<u32> prologue = MakeOperandPrologue(0xFFFFFFFFu, constant);
      std::vector<u32> body;
      if (constant)
        body.swap(prologue);

      const size_t op_index = body.size();
      body.push_back(mult(Reg::A0, Reg::A1));
      body.insert(body.end(), nops, nop());
      body.push_back(beq(Reg::R0, Reg::R0, 4));
      body.push_back(nop());
      body.push_back(mflo(Reg::V0));
      body.insert(body.end(), 2, nop());
      EXPECT_EQ(TicksPerIteration(prologue, body), static_cast<u32>(body.size()) + ExpectedStall(6, nops + 2))
        << "mult read across branch after " << nops << " nops" << (constant ? " (constant)" : "");

      body[op_index] = div(Reg::A0, Reg::A1);
      EXPECT_EQ(TicksPerIteration(prologue, body), static_cast<u32>(body.size()) + ExpectedStall(DIV_CYCLES, nops + 2))
        << "div read across branch after " << nops << " nops" << (constant ? " (constant)" : "");
    }
  }
}

// Same thing, but with the operation in a branch delay slot.
TEST_P(MulDivTiming, StallFromDelaySlot)
{
  for (const bool constant : {false, true})
  {
    for (const u32 nops : {0u, 2u})
    {
      std::vector<u32> prologue = MakeOperandPrologue(0x7FFFFFFFu, constant);
      std::vector<u32> body;
      if (constant)
        body.swap(prologue);

      body.push_back(beq(Reg::R0, Reg::R0, 4));
      body.push_back(mult(Reg::A0, Reg::A1));
      body.insert(body.end(), nops, nop());
      body.push_back(mflo(Reg::V0));
      body.insert(body.end(), 2, nop());
      EXPECT_EQ(TicksPerIteration(prologue, body), static_cast<u32>(body.size()) + ExpectedStall(13, nops))
        << "mult in delay slot, read after " << nops << " nops" << (constant ? " (constant)" : "");
    }
  }

  // The longest that the next block can have to wait for, so check either side of the last cycle.
  for (const u32 nops : {33u, 34u})
  {
    std::vector<u32> body = {beq(Reg::R0, Reg::R0, 4), div(Reg::A0, Reg::A1)};
    body.insert(body.end(), nops, nop());
    body.push_back(mfhi(Reg::V0));
    body.insert(body.end(), 2, nop());
    EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(1000, false), body, 8),
              static_cast<u32>(body.size()) + ExpectedStall(DIV_CYCLES, nops))
      << "div in delay slot, read after " << nops << " nops";
  }
}

// Without fastmem, the ticks for loads are added at runtime, and both loads and stores write back the cycle count.
TEST_P(MulDivTiming, StallAcrossLoadStore)
{
  const CPUFastmemMode old_fastmem_mode = g_settings.cpu_fastmem_mode;
  for (const CPUFastmemMode fastmem_mode : FASTMEM_MODES)
  {
    ResetMemory(g_settings.cpu_ram_size, fastmem_mode);
    for (const bool store : {false, true})
    {
      for (const u32 nops : {0u, 5u, 20u})
      {
        std::vector<u32> body = {div(Reg::A0, Reg::A1)};
        body.insert(body.end(), nops, nop());
        body.push_back(store ? sw(Reg::R0, RESULT_OFFSET, Reg::S0) : lw(Reg::V1, RESULT_OFFSET, Reg::S0));
        body.push_back(mfhi(Reg::V0));
        body.insert(body.end(), 2, nop());

        const u32 read_ticks = store ? 0 : static_cast<u32>(Bus::RAM_READ_TICKS);
        EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(1000, false), body),
                  static_cast<u32>(body.size()) + read_ticks + ExpectedStall(DIV_CYCLES, nops + 1 + read_ticks))
          << "div, " << (store ? "store" : "load") << " after " << nops << " nops, fastmem mode "
          << Settings::GetCPUFastmemModeName(fastmem_mode);
      }
    }
  }

  ResetMemory(g_settings.cpu_ram_size, old_fastmem_mode);
}

// Same thing, but with the operation and the read either side of an exception. add only overflows with the larger
// operand, with the smaller one the recompiler still generates the exception path, which shouldn't affect the read.
TEST_P(MulDivTiming, StallAcrossException)
{
  const std::array handler = {mfc0(Reg::K0, 14), nop(), addiu(Reg::K0, Reg::K0, 4), jr(Reg::K0), rfe()};
  WriteRAM(0x80000080u, handler.data(), sizeof(handler));

  for (const u32 rs : {1000u, 0x7FFFFFFFu})
  {
    for (const u32 inst : {syscall(), add(Reg::V1, Reg::A0, Reg::A1)})
    {
      for (const u32 nops : {0u, 5u, 20u})
      {
        std::vector<u32> body = {div(Reg::A0, Reg::A1)};
        body.insert(body.end(), nops, nop());
        body.push_back(inst);
        body.push_back(mfhi(Reg::V0));
        body.insert(body.end(), 2, nop());

        const bool exception = (inst == syscall() || rs == 0x7FFFFFFFu);
        const u32 handler_ticks = exception ? static_cast<u32>(handler.size()) : 0;
        EXPECT_EQ(TicksPerIteration(MakeOperandPrologue(rs, false), body),
                  static_cast<u32>(body.size()) + handler_ticks + ExpectedStall(DIV_CYCLES, nops + 1 + handler_ticks))
          << "div, " << ((inst == syscall()) ? "syscall" : "add") << " after " << nops << " nops, rs=0x" << std::hex
          << rs;
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, MulDivTiming, ::testing::ValuesIn(EXECUTION_MODES), GetExecutionModeTestName);
