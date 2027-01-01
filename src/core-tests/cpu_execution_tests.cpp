// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_test_harness.h"

#include "core/cpu_call_stack.h"
#include "core/cpu_code_cache.h"
#include "core/cpu_code_cache_private.h"
#include "core/cpu_core.h"
#include "core/cpu_core_private.h"
#include "core/cpu_pgxp.h"
#include "core/save_state_version.h"
#include "core/system.h"
#include "core/system_private.h"

#include "util/state_wrapper.h"

#include <array>
#include <initializer_list>
#include <iomanip>

namespace {

using namespace CPUTestHarness;
using namespace Mips::Encoder;

class CPUExecution : public ExecutionModeTest
{
};

class CPUCop0Breakpoints : public ExecutionModeTest
{
protected:
  void SetUp() override
  {
    ExecutionModeTest::SetUp();
    CPU::CodeCache::Reset(); // Blocks which are recompiled too often are interpreted.
  }

  /// Writes an exception handler which stores the address of its vector for GetExecutedVector(), and exits. It goes
  /// through RAM because the recompiler doesn't write registers back when exiting.
  static void WriteExitHandler(u32 vector)
  {
    const std::array handler = {addiu(Reg::V1, Reg::R0, static_cast<s16>(vector)),
                                lui(Reg::AT, static_cast<u16>(RESULTS_BASE >> 16)),
                                sw(Reg::V1, 0, Reg::AT),
                                lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)),
                                sb(Reg::R0, static_cast<s16>(ADDR_EXIT), Reg::AT),
                                j(0x80000000u | vector),
                                nop()};
    std::memcpy(&g_bus.unprotected_ram[vector], handler.data(), sizeof(handler));
    std::memset(&g_bus.unprotected_ram[RESULTS_BASE & g_bus.ram_mask], 0, sizeof(u32));
  }

  static u32 GetExecutedVector() { return Program::ReadRAM(RESULTS_BASE); }
};

class CPUInterruptTiming : public ExecutionModeTest
{
protected:
  void SetUp() override
  {
    ExecutionModeTest::SetUp();
    m_old_tty_logging = g_settings.bios_tty_logging;
    const std::array handler = {lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)),
                                sb(Reg::R0, static_cast<s16>(ADDR_EXIT), Reg::AT), nop()};
    std::memcpy(&g_bus.ram[0x80], handler.data(), sizeof(handler));
  }

  void TearDown() override
  {
    CPU::g_state.cop0_regs.sr.bits = 0;
    CPU::g_state.cop0_regs.cause.bits = 0;
    g_settings.bios_tty_logging = m_old_tty_logging;
    CPU::UpdateDebugDispatcherFlag();
    s_event->SetIntervalAndSchedule(1000000);
  }

  bool m_old_tty_logging;
};

struct CPUMemoryExecution : public ExecutionModeTest
{
protected:
  void SetUp() override
  {
    m_old_settings = g_settings;
    ExecutionModeTest::SetUp();
  }

  void TearDown() override
  {
    ResetMemory(m_old_settings.cpu_ram_size, m_old_settings.cpu_fastmem_mode);
    g_settings = m_old_settings;
  }

  static void SetWindow(u32 value)
  {
    CPU::GetMemoryWriteHandler(0xBF801060, MemoryAccessSize::Word)(0xBF801060, value);
  }

  static void WriteCode(u32 address, std::initializer_list<u32> instructions)
  {
    for (const u32 bits : instructions)
    {
      std::memcpy(&g_bus.unprotected_ram[address & g_bus.ram_mask], &bits, sizeof(bits));
      address += sizeof(bits);
    }
  }

  static void WriteExceptionHandler(u32 exit_pc)
  {
    // Exceptions set V0 to 99 and exit.
    CPU::g_state.cop0_regs.sr.BEV = false;
    WriteCode(0x80000080, {nop(), addiu(Reg::V0, Reg::R0, 99), j(exit_pc), nop()});
  }

  static void ExpectRecompiledBlock(u32 pc)
  {
    if (g_settings.cpu_execution_mode != CPUExecutionMode::Recompiler)
      return;

    const void* code = CPU::CodeCache::g_code_lut[pc >> CPU::CodeCache::LUT_TABLE_SHIFT][(pc & 0xFFFFu) / sizeof(u32)];
    EXPECT_NE(code, CPU::CodeCache::g_recompiler_functions.interpret_block) << std::hex << pc;
  }

  Settings m_old_settings;
};

} // namespace

TEST_P(CPUExecution, DoubleLoadDelayAcrossBlocks)
{
  // A second load to the same register discards the first one's value, even when the first one is in a branch delay
  // slot and the second one starts the next block.
  for (const bool taken : {false, true})
  {
    Program prog;
    prog.LoadImmediate(Reg::T0, RAM_TEST_ADDR);
    prog.LoadImmediate(Reg::T2, 0xAAAAAAAAu);
    prog.Emit(sw(Reg::T2, 0, Reg::T0));
    prog.LoadImmediate(Reg::T2, 0xBBBBBBBBu);
    prog.Emit(sw(Reg::T2, 4, Reg::T0));
    prog.LoadImmediate(Reg::T1, 0x12345678u);
    prog.LoadImmediate(Reg::A2, taken ? 0x12345678u : 0u);

    // Either way ends up at the instruction after the delay slot.
    prog.Emit(beq(Reg::A2, Reg::T1, 4));
    prog.Emit(lw(Reg::T1, 0, Reg::T0));
    prog.Emit(lw(Reg::T1, 4, Reg::T0));
    prog.Emit(addu(Reg::A0, Reg::T1, Reg::R0));
    prog.Emit(addu(Reg::A1, Reg::T1, Reg::R0));
    const u32 before = prog.StoreResult(Reg::A0);
    const u32 after = prog.StoreResult(Reg::A1);
    prog.Run();

    EXPECT_EQ(prog.Result(before), 0x12345678u) << (taken ? "taken" : "not taken");
    EXPECT_EQ(prog.Result(after), 0xBBBBBBBBu) << (taken ? "taken" : "not taken");
  }
}

TEST_P(CPUExecution, UnalignedLoadAfterLoadDelayAcrossBlocks)
{
  // Unaligned loads merge with a value that is still load delayed, which then never reaches the register. The base
  // register does not get the load delayed value.
  for (const bool taken : {false, true})
  {
    for (const bool right : {false, true})
    {
      for (const bool base : {false, true})
      {
        Program prog;
        prog.LoadImmediate(Reg::T0, RAM_TEST_ADDR);
        prog.LoadImmediate(Reg::T2, 0xAAAAAAAAu);
        prog.Emit(sw(Reg::T2, 0, Reg::T0));
        prog.LoadImmediate(Reg::T2, 0x11223344u);
        prog.Emit(sw(Reg::T2, 4, Reg::T0));
        prog.LoadImmediate(Reg::T2, RAM_TEST_ADDR + 16);
        prog.Emit(sw(Reg::T2, 8, Reg::T0));
        prog.Emit(sw(Reg::R0, 20, Reg::T0));
        prog.LoadImmediate(Reg::T1, 0x12345678u);
        prog.LoadImmediate(Reg::A2, taken ? 0x12345678u : 0u);

        // Either way ends up at the instruction after the delay slot.
        prog.Emit(beq(Reg::A2, Reg::T1, 4));
        prog.Emit(base ? lw(Reg::T0, 8, Reg::T0) : lw(Reg::T1, 0, Reg::T0));
        prog.Emit(right ? lwr(Reg::T1, 6, Reg::T0) : lwl(Reg::T1, 5, Reg::T0));
        prog.Emit(addu(Reg::A0, Reg::T1, Reg::R0));
        prog.Emit(addu(Reg::A1, Reg::T1, Reg::R0));
        const u32 before = prog.StoreResult(Reg::A0);
        const u32 after = prog.StoreResult(Reg::A1);

        // Avoid falling back to the interpreter from recompiling the same address.
        CPU::CodeCache::Reset();
        prog.Run();

        const u32 merged = base ? (right ? 0x12341122u : 0x33445678u) : (right ? 0xAAAA1122u : 0x3344AAAAu);
        EXPECT_EQ(prog.Result(before), 0x12345678u)
          << (right ? "lwr" : "lwl") << (base ? " base" : "") << (taken ? " taken" : " not taken");
        EXPECT_EQ(prog.Result(after), merged)
          << (right ? "lwr" : "lwl") << (base ? " base" : "") << (taken ? " taken" : " not taken");
      }
    }
  }
}

TEST_P(CPUExecution, JumpInDelaySlot)
{
  // The second jump's delay slot is the first jump's target.
  Program prog;
  prog.Emit(addiu(Reg::V0, Reg::R0, 0));
  prog.Emit(j(PROGRAM_BASE + 6 * sizeof(u32)));
  prog.Emit(j(PROGRAM_BASE + 8 * sizeof(u32)));
  prog.Emit(addiu(Reg::V0, Reg::V0, 1));
  prog.Emit(nop());
  prog.Emit(addiu(Reg::V0, Reg::V0, 2)); // First target.
  prog.Emit(addiu(Reg::V0, Reg::V0, 4));
  const u32 result = prog.StoreResult(Reg::V0); // Second target.
  prog.Run();
  EXPECT_EQ(prog.Result(result), 2u);
}

TEST_P(CPUExecution, BPCWriteEnablesBreakpoint)
{
  // Nothing matches until BPC is written, which has to be noticed without another debug register write.
  static constexpr u32 target = PROGRAM_BASE + 20;
  const std::array handler = {lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)),
                              sb(Reg::R0, static_cast<s16>(ADDR_EXIT), Reg::AT), nop()};
  std::memcpy(&g_bus.ram[0x40], handler.data(), sizeof(handler));
  CPU::g_state.cop0_regs.sr.bits = 0;
  CPU::g_state.cop0_regs.cause.bits = 0;
  CPU::g_state.cop0_regs.dcic.bits = (1u << 23) | (1u << 24) | (1u << 29) | (1u << 31);
  CPU::g_state.cop0_regs.EPC = 0;
  CPU::g_state.cop0_regs.BPC = 0x81000000u;
  CPU::g_state.cop0_regs.BPCM = 0xFFFFFFFFu;
  CPU::UpdateDebugDispatcherFlag();

  Program prog;
  prog.LoadImmediate(Reg::T0, target);
  prog.Emit(mtc0(Reg::T0, 3));
  prog.Emit(nop());
  prog.Emit(nop());
  prog.Run();
  // Enabling the debug dispatcher exits execution.
  if (CPU::g_state.cop0_regs.EPC == 0)
    CPU::Execute();

  EXPECT_EQ(CPU::g_state.cop0_regs.cause.Excode, CPU::Exception::BP);
  EXPECT_EQ(CPU::g_state.cop0_regs.EPC, target);
  CPU::g_state.cop0_regs.dcic.bits = 0;
  CPU::UpdateDebugDispatcherFlag();
}

TEST_P(CPUExecution, LookingUpBreakpointDoesNotCountAsHit)
{
  ASSERT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Execute, PROGRAM_BASE));
  EXPECT_TRUE(CPU::HasBreakpointAtAddress(CPU::BreakpointType::Execute, PROGRAM_BASE));
  const CPU::BreakpointList bps = CPU::CopyBreakpointList();
  CPU::ClearBreakpoints(true, true);
  ASSERT_EQ(bps.size(), 1u);
  EXPECT_EQ(bps[0].hit_count, 0u);
}

TEST_P(CPUExecution, BreakpointsOnlyIgnoreSegment)
{
  // 0x0FC00000 isn't a mirror of the BIOS.
  ASSERT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Execute, 0x0FC00000u));
  EXPECT_TRUE(CPU::HasBreakpointAtAddress(CPU::BreakpointType::Execute, 0x8FC00000u));
  EXPECT_FALSE(CPU::HasBreakpointAtAddress(CPU::BreakpointType::Execute, 0xBFC00000u));
  CPU::ClearBreakpoints(true, true);
}

TEST_P(CPUExecution, VWaitIdleLoopFastForwardKeepsTiming)
{
  // The PSX SDK's v_wait() loop, with Vcount never reaching the target so that the countdown expires.
  static constexpr u32 TIMEOUT = 5000;
  static constexpr u32 TIMEOUT_ADDR = RAM_TEST_ADDR + 0x110;
  Program prog;
  prog.LoadImmediate(Reg::SP, RAM_TEST_ADDR + 0x100);
  prog.LoadImmediate(Reg::A1, TIMEOUT);
  prog.Emit(sw(Reg::A1, 16, Reg::SP));
  prog.Emit(addiu(Reg::A0, Reg::R0, 1));
  prog.Emit(sw(Reg::R0, -0x100, Reg::SP));
  prog.Emit(0x2403ffff);                         // addiu v1, zero, -1
  prog.Emit(0x8fa20010);                         // loop: lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x2442ffff);                         // addiu v0, v0, -1
  prog.Emit(0xafa20010);                         // sw v0, 16(sp)
  prog.Emit(0x8fa20010);                         // lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x14430003);                         // bne v0, v1, compare
  prog.Emit(0x00000000);                         // nop
  prog.Emit(j(PROGRAM_BASE + (25 * 4)));         // j done
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x3c020000 | (RAM_TEST_ADDR >> 16)); // compare: lui v0, hi(Vcount)
  prog.Emit(0x8c420000);                         // lw v0, lo(Vcount)(v0)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x0044102a);                         // slt v0, v0, a0
  prog.Emit(0x1440fff1);                         // bne v0, zero, loop
  prog.Emit(0x00000000);                         // nop

  // Warm up, so that leftover state from the previous test does not end up in the first measurement.
  prog.Run();

  const bool old_enable = g_settings.cpu_idle_fast_forward;
  u64 ticks[2];
  for (const bool enable : {false, true})
  {
    g_settings.cpu_idle_fast_forward = enable;
    CPU::CodeCache::Reset();
    const u64 start_ticks = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks();
    prog.Run();
    ticks[enable] = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks() - start_ticks;
    EXPECT_EQ(Program::ReadRAM(TIMEOUT_ADDR), 0xFFFFFFFFu) << enable;
  }
  g_settings.cpu_idle_fast_forward = old_enable;

  // Fast forwarding is not observable.
  EXPECT_GT(ticks[false], TIMEOUT * 32u);
  EXPECT_EQ(ticks[true], ticks[false]);
}

TEST_P(CPUExecution, VWaitIdleLoopEnteredWithLoadDelay)
{
  // The loop is entered with a load to a0 in the branch delay slot, which completes before the compare. Vcount is
  // already at the loaded target, so the loop exits after a single iteration.
  static constexpr u32 TIMEOUT = 5000;
  static constexpr u32 TIMEOUT_ADDR = RAM_TEST_ADDR + 0x110;
  Program prog;
  prog.LoadImmediate(Reg::SP, RAM_TEST_ADDR + 0x100);
  prog.LoadImmediate(Reg::A1, TIMEOUT);
  prog.Emit(sw(Reg::A1, 16, Reg::SP));
  prog.Emit(sw(Reg::R0, -0x100, Reg::SP));
  prog.Emit(sw(Reg::R0, -0xFC, Reg::SP));
  prog.Emit(addiu(Reg::A0, Reg::R0, 1));
  prog.Emit(0x2403ffff);                         // addiu v1, zero, -1
  prog.Emit(beq(Reg::R0, Reg::R0, 4));           // b loop
  prog.Emit(lw(Reg::A0, -0xFC, Reg::SP));        // lw a0, <target>
  prog.Emit(0x8fa20010);                         // loop: lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x2442ffff);                         // addiu v0, v0, -1
  prog.Emit(0xafa20010);                         // sw v0, 16(sp)
  prog.Emit(0x8fa20010);                         // lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x14430003);                         // bne v0, v1, compare
  prog.Emit(0x00000000);                         // nop
  prog.Emit(j(PROGRAM_BASE + (28 * 4)));         // j done
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x3c020000 | (RAM_TEST_ADDR >> 16)); // compare: lui v0, hi(Vcount)
  prog.Emit(0x8c420000);                         // lw v0, lo(Vcount)(v0)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x0044102a);                         // slt v0, v0, a0
  prog.Emit(0x1440fff1);                         // bne v0, zero, loop
  prog.Emit(0x00000000);                         // nop
  const u32 a0 = prog.StoreResult(Reg::A0);      // done:

  // Warm up, so that leftover state from the previous test does not end up in the first measurement.
  prog.Run();

  const bool old_enable = g_settings.cpu_idle_fast_forward;
  u64 ticks[2];
  for (const bool enable : {false, true})
  {
    g_settings.cpu_idle_fast_forward = enable;
    CPU::CodeCache::Reset();
    const u64 start_ticks = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks();
    prog.Run();
    ticks[enable] = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks() - start_ticks;
    EXPECT_EQ(Program::ReadRAM(TIMEOUT_ADDR), TIMEOUT - 1) << enable;
    EXPECT_EQ(prog.Result(a0), 0u) << enable;
  }
  g_settings.cpu_idle_fast_forward = old_enable;

  EXPECT_EQ(ticks[true], ticks[false]);
}

TEST_P(CPUExecution, VWaitIdleLoopEnteredDirectlyUsesLiveV1)
{
  // The loop is branched to without its initializer, with v1 set so that the countdown expires after 3 iterations.
  static constexpr u32 TIMEOUT = 5000;
  static constexpr u32 TIMEOUT_ADDR = RAM_TEST_ADDR + 0x110;
  Program prog;
  prog.LoadImmediate(Reg::SP, RAM_TEST_ADDR + 0x100);
  prog.LoadImmediate(Reg::A1, TIMEOUT);
  prog.Emit(sw(Reg::A1, 16, Reg::SP));
  prog.Emit(sw(Reg::R0, -0x100, Reg::SP));
  prog.Emit(addiu(Reg::A0, Reg::R0, 1));
  prog.LoadImmediate(Reg::V1, TIMEOUT - 3);
  prog.Emit(beq(Reg::R0, Reg::R0, 4));           // b loop
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x8fa20010);                         // loop: lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x2442ffff);                         // addiu v0, v0, -1
  prog.Emit(0xafa20010);                         // sw v0, 16(sp)
  prog.Emit(0x8fa20010);                         // lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x14430003);                         // bne v0, v1, compare
  prog.Emit(0x00000000);                         // nop
  prog.Emit(j(PROGRAM_BASE + (28 * 4)));         // j done
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x3c020000 | (RAM_TEST_ADDR >> 16)); // compare: lui v0, hi(Vcount)
  prog.Emit(0x8c420000);                         // lw v0, lo(Vcount)(v0)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x0044102a);                         // slt v0, v0, a0
  prog.Emit(0x1440fff1);                         // bne v0, zero, loop
  prog.Emit(0x00000000);                         // nop

  // Warm up, so that leftover state from the previous test does not end up in the first measurement.
  prog.Run();

  const bool old_enable = g_settings.cpu_idle_fast_forward;
  u64 ticks[2];
  for (const bool enable : {false, true})
  {
    g_settings.cpu_idle_fast_forward = enable;
    CPU::CodeCache::Reset();
    const u64 start_ticks = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks();
    prog.Run();
    ticks[enable] = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks() - start_ticks;
    EXPECT_EQ(Program::ReadRAM(TIMEOUT_ADDR), TIMEOUT - 3) << enable;
  }
  g_settings.cpu_idle_fast_forward = old_enable;

  EXPECT_EQ(ticks[true], ticks[false]);
}

TEST_P(CPUExecution, VWaitIdleLoopTimeoutScalesWithOverclock)
{
  // The initializer is branched to, as in games. Vcount is already at the target, so the loop exits after a single
  // decrement, which is from the scaled timeout when the HLE is used.
  static constexpr u32 TIMEOUT = 5000;
  static constexpr u32 TIMEOUT_ADDR = RAM_TEST_ADDR + 0x110;
  Program prog;
  prog.LoadImmediate(Reg::SP, RAM_TEST_ADDR + 0x100);
  prog.LoadImmediate(Reg::A1, TIMEOUT);
  prog.Emit(sw(Reg::A1, 16, Reg::SP));
  prog.Emit(addiu(Reg::A0, Reg::R0, 1));
  prog.Emit(sw(Reg::A0, -0x100, Reg::SP));
  prog.Emit(beq(Reg::R0, Reg::R0, 4));           // b init
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x2403ffff);                         // init: addiu v1, zero, -1
  prog.Emit(0x8fa20010);                         // loop: lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x2442ffff);                         // addiu v0, v0, -1
  prog.Emit(0xafa20010);                         // sw v0, 16(sp)
  prog.Emit(0x8fa20010);                         // lw v0, 16(sp)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x14430003);                         // bne v0, v1, compare
  prog.Emit(0x00000000);                         // nop
  prog.Emit(j(PROGRAM_BASE + (27 * 4)));         // j done
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x3c020000 | (RAM_TEST_ADDR >> 16)); // compare: lui v0, hi(Vcount)
  prog.Emit(0x8c420000);                         // lw v0, lo(Vcount)(v0)
  prog.Emit(0x00000000);                         // nop
  prog.Emit(0x0044102a);                         // slt v0, v0, a0
  prog.Emit(0x1440fff1);                         // bne v0, zero, loop
  prog.Emit(0x00000000);                         // nop

  const Settings old_settings = g_settings;
  g_settings.cpu_overclock_active = true;
  g_settings.cpu_overclock_numerator = 2;
  g_settings.cpu_overclock_denominator = 1;
  for (const bool enable : {false, true})
  {
    for (const bool scale : {false, true})
    {
      g_settings.cpu_idle_fast_forward = enable;
      g_settings.cpu_idle_timeout_scale = scale;
      CPU::CodeCache::Reset();
      prog.Run();
      const bool scaled = (enable && scale && GetParam() != CPUExecutionMode::Interpreter);
      EXPECT_EQ(Program::ReadRAM(TIMEOUT_ADDR), (scaled ? (TIMEOUT * 2) : TIMEOUT) - 1) << enable << scale;
    }
  }
  g_settings = old_settings;
}

TEST_P(CPUExecution, ManualProtectionDetectsChangedCode)
{
  // A block with its delay slot in the next page always uses manual protection, so changes are only picked up by the
  // check at the start of the block. Change each instruction of different sized blocks without invalidating it.
  const u32 page_end_pc = PROGRAM_BASE + HOST_PAGE_SIZE * 2;
  const u32 exit_pc = PROGRAM_BASE + HOST_PAGE_SIZE * 3;
  const auto write_code = [](u32 address, std::initializer_list<u32> code) {
    std::memcpy(&g_bus.ram[address & g_bus.ram_mask], std::data(code), code.size() * sizeof(u32));
  };

  std::vector<u32> sizes;
  for (u32 size = 2; size <= 24; size++)
    sizes.push_back(size);
  for (u32 size : {63u, 64u, 65u, 66u, 258u, 259u, 260u, 261u, 262u, 263u, 300u})
    sizes.push_back(size);

  for (const u32 size : sizes)
  {
    const u32 block_pc = page_end_pc - (size - 1) * sizeof(u32);
    for (u32 changed = 0; changed < size; changed++)
    {
      // Don't change the branch.
      if (changed == (size - 2))
        continue;

      // Pages with blocks in them are read-only. Blocks recompiled too often within 15 frames get interpreted instead.
      CPU::CodeCache::InvalidateAllRAMBlocks();
      for (u32 i = 0; i < 15; i++)
        System::IncrementFrameNumber();
      for (u32 i = 0; i < (size - 2); i++)
        write_code(block_pc + i * sizeof(u32), {addiu(Reg::V0, Reg::V0, 1)});
      write_code(page_end_pc - sizeof(u32), {j(exit_pc), addiu(Reg::V0, Reg::V0, 1)});
      write_code(exit_pc,
                 {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT), nop(), nop()});

      // Second run executes the already compiled block.
      Program prog;
      prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
      prog.Emit(j(block_pc));
      prog.Emit(addu(Reg::V0, Reg::R0, Reg::R0));
      prog.Run(2);
      ASSERT_EQ(prog.Result(0), size - 1) << size << " instructions";

      write_code(block_pc + changed * sizeof(u32), {addiu(Reg::V0, Reg::V0, 2)});
      CPU::ClearICache();
      CPU::SetPC(PROGRAM_BASE);
      CPU::Execute();
      ASSERT_EQ(prog.Result(0), size) << size << " instructions, changed " << changed;
    }
  }
}

TEST_P(CPUExecution, PGXPIgnoresWritesToZero)
{
  // The PGXP value for $zero must stay zero, in both PGXP modes, and with memory exceptions where add isn't a nop.
  g_settings.gpu_pgxp_enable = true;
  CPU::PGXP::Initialize();
  for (const bool cpu_mode : {false, true})
  {
    for (const bool memory_exceptions : {false, true})
    {
      g_settings.gpu_pgxp_cpu = cpu_mode;
      g_settings.cpu_recompiler_memory_exceptions = memory_exceptions;
      CPU::PGXP::Reset();
      const CPU::PGXPValue zero = CPU::g_state.pgxp_gpr[0];

      // Unchanged blocks are revalidated rather than recompiled, so they'd keep the previous settings.
      CPU::CodeCache::Reset();

      Program prog;
      prog.LoadImmediate(Reg::T0, 0x12345678u);
      prog.LoadImmediate(Reg::T1, RAM_TEST_ADDR);
      prog.Emit(sw(Reg::T0, 0, Reg::T1));
      prog.Emit(lw(Reg::R0, 0, Reg::T1));
      prog.Emit(nop());
      prog.Emit(addu(Reg::R0, Reg::T0, Reg::R0));
      prog.Emit(add(Reg::R0, Reg::T0, Reg::T0));
      prog.Emit(orr(Reg::R0, Reg::T0, Reg::T0));
      prog.Emit(addiu(Reg::R0, Reg::T0, 1));
      prog.Emit(ori(Reg::R0, Reg::T0, 0));
      prog.Emit(sll(Reg::R0, Reg::T0, 1));
      prog.Emit(lui(Reg::R0, 0x1234));
      prog.Run();

      EXPECT_EQ(std::memcmp(&CPU::g_state.pgxp_gpr[0], &zero, sizeof(zero)), 0)
        << (cpu_mode ? "CPU" : "memory") << (memory_exceptions ? " with memory exceptions" : "");
      if (cpu_mode)
        EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(Reg::T0)].value, 0x12345678u);
    }
  }

  CPU::PGXP::Shutdown();
  g_settings.gpu_pgxp_enable = false;
  g_settings.gpu_pgxp_cpu = false;
  g_settings.cpu_recompiler_memory_exceptions = false;
  CPU::CodeCache::Reset();
}

TEST_P(CPUExecution, PGXPMTC0KeepsSourceValid)
{
  // mtc0 validates its source register, which must not lose its flags.
  g_settings.gpu_pgxp_enable = true;
  g_settings.gpu_pgxp_cpu = true;
  CPU::PGXP::Initialize();
  CPU::CodeCache::Reset();
  const CPU::PGXPValue zero = CPU::g_state.pgxp_gpr[0];

  Program prog;
  prog.LoadImmediate(Reg::T0, 0x12345678u);
  prog.Emit(mtc0(Reg::T0, 3));
  prog.Emit(mtc0(Reg::R0, 3));
  prog.Run();

  EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(Reg::T0)].flags & CPU::PGXP::VALID_XY, CPU::PGXP::VALID_XY);
  EXPECT_EQ(std::memcmp(&CPU::g_state.pgxp_gpr[0], &zero, sizeof(zero)), 0);

  CPU::PGXP::Shutdown();
  g_settings.gpu_pgxp_enable = false;
  g_settings.gpu_pgxp_cpu = false;
  CPU::CodeCache::Reset();
}

TEST_P(CPUExecution, PGXPMemoryModeMovesWithZeroImmediate)
{
  // addiu/ori/xori with a zero immediate are moves, which memory mode PGXP keeps the value through.
  g_settings.gpu_pgxp_enable = true;
  CPU::PGXP::Initialize();
  CPU::CodeCache::Reset();

  static constexpr CPU::PGXPValue precise = {100.25f, 200.5f, 300.0f, 0x00C80064u, CPU::PGXP::VALID_ALL};
  CPU::g_state.pgxp_gpr[static_cast<u32>(Reg::T0)] = precise;

  Program prog;
  prog.LoadImmediate(Reg::T0, precise.value);
  prog.Emit(addiu(Reg::T1, Reg::T0, 0));
  prog.Emit(ori(Reg::T2, Reg::T0, 0));
  prog.Emit(xori(Reg::T3, Reg::T0, 0));
  prog.Run();

  for (const Reg reg : {Reg::T1, Reg::T2, Reg::T3})
  {
    EXPECT_EQ(std::memcmp(&CPU::g_state.pgxp_gpr[static_cast<u32>(reg)], &precise, sizeof(precise)), 0)
      << static_cast<u32>(reg);
  }

  CPU::PGXP::Shutdown();
  g_settings.gpu_pgxp_enable = false;
  CPU::CodeCache::Reset();
}

TEST_P(CPUExecution, PGXPUnalignedStoreInvalidatesWrittenHalf)
{
  // swr into the upper half of a precise word must invalidate that half, and leave the lower one alone.
  g_settings.gpu_pgxp_enable = true;
  g_settings.gpu_pgxp_cpu = true;
  CPU::PGXP::Initialize();
  CPU::CodeCache::Reset();

  // Not written through the CPU, so untracked.
  const u32 untracked = 0x0000012Cu;
  std::memcpy(&g_bus.ram[(RAM_TEST_ADDR + 8) & g_bus.ram_mask], &untracked, sizeof(untracked));

  Program prog;
  prog.LoadImmediate(Reg::T0, 0x00640064u);
  prog.LoadImmediate(Reg::T1, RAM_TEST_ADDR);
  prog.Emit(lw(Reg::T2, 8, Reg::T1));
  prog.Emit(nop());
  prog.Emit(sw(Reg::T0, 0, Reg::T1));
  prog.Emit(swr(Reg::T2, 2, Reg::T1));
  prog.Emit(lhu(Reg::T3, 0, Reg::T1));
  prog.Emit(lhu(Reg::T4, 2, Reg::T1));
  prog.Emit(sw(Reg::T0, 4, Reg::T1));
  prog.Emit(swr(Reg::T2, 7, Reg::T1));
  prog.Emit(lhu(Reg::T5, 4, Reg::T1));
  prog.Emit(lhu(Reg::T6, 6, Reg::T1));
  prog.Emit(nop());
  const u32 upper_half = prog.StoreResult(Reg::T4);
  const u32 upper_byte = prog.StoreResult(Reg::T6);
  prog.Run();

  EXPECT_EQ(prog.Result(upper_half), 0x012Cu);
  EXPECT_EQ(prog.Result(upper_byte), 0x2C64u);
  for (const Reg reg : {Reg::T3, Reg::T5})
  {
    EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(reg)].flags & CPU::PGXP::VALID_X, CPU::PGXP::VALID_X)
      << static_cast<u32>(reg);
  }
  for (const Reg reg : {Reg::T4, Reg::T6})
    EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(reg)].flags & CPU::PGXP::VALID_X, 0u) << static_cast<u32>(reg);

  CPU::PGXP::Shutdown();
  g_settings.gpu_pgxp_enable = false;
  g_settings.gpu_pgxp_cpu = false;
  CPU::CodeCache::Reset();
}

TEST_P(CPUExecution, CallStackLeafAfterOutOfLineBlocks)
{
  // Compilers can place blocks of a function after its return, so the instructions preceding a leaf function are
  // not necessarily the previous function's return. The leaf must not inherit the out-of-line block's call.
  static constexpr u32 BASE = 0x80030000u;
  static constexpr u32 LEAF = BASE + 0x30;
  static constexpr u32 CALLER = BASE + 0x100;
  static constexpr u32 SP = 0x801FF000u;
  std::memset(&g_bus.unprotected_ram[BASE & g_bus.ram_mask], 0, 0x200);
  std::memset(&g_bus.unprotected_ram[SP & g_bus.ram_mask], 0, 0x40);

  u32 address = BASE;
  for (const u32 bits :
       {// Previous function, with an out-of-line block containing a call after the return.
        addiu(Reg::SP, Reg::SP, -0x18), sw(Reg::RA, 0x14, Reg::SP), jal(CALLER), nop(), lw(Reg::RA, 0x14, Reg::SP),
        nop(), jr(Reg::RA), addiu(Reg::SP, Reg::SP, 0x18), jal(CALLER), nop(), j(BASE + 0x10), nop(),
        // Leaf function.
        beq(Reg::A2, Reg::R0, 2), nop(), lbu(Reg::V1, 0, Reg::A1), jr(Reg::RA), nop()})
  {
    std::memcpy(&g_bus.unprotected_ram[address & g_bus.ram_mask], &bits, sizeof(bits));
    address += sizeof(bits);
  }

  address = CALLER;
  for (const u32 bits : {addiu(Reg::SP, Reg::SP, -0x20), sw(Reg::RA, 0x1C, Reg::SP), jal(LEAF), nop(),
                         lw(Reg::RA, 0x1C, Reg::SP), nop(), jr(Reg::RA), addiu(Reg::SP, Reg::SP, 0x20)})
  {
    std::memcpy(&g_bus.unprotected_ram[address & g_bus.ram_mask], &bits, sizeof(bits));
    address += sizeof(bits);
  }

  CPU::CallStack call_stack(LEAF + 8, SP, CALLER + 0x10);
  call_stack.Walk();
  const CPU::CallStack::FrameList& frames = call_stack.GetFrames();
  ASSERT_EQ(frames.size(), 2u);
  EXPECT_EQ(frames[1].address, CALLER + 8);
  EXPECT_EQ(frames[1].stack_pointer, SP);
}

TEST_P(CPUExecution, PCSXCommandGetRandom)
{
  static constexpr std::array<u32, 6> command = {0x444D4358u, 5, 24, 1, RAM_TEST_ADDR + 24, 8};

  Program prog;
  prog.LoadImmediate(Reg::T0, RAM_TEST_ADDR);
  prog.Emit(lui(Reg::T1, 0x1F80));
  for (u32 i = 0; i < command.size(); i++)
  {
    prog.LoadImmediate(Reg::T2, command[i]);
    prog.Emit(sw(Reg::T2, static_cast<s16>(i * sizeof(u32)), Reg::T0));
  }
  prog.Emit(sw(Reg::R0, 24, Reg::T0));
  prog.Emit(sw(Reg::R0, 28, Reg::T0));
  prog.Emit(sw(Reg::T0, 0x20A4, Reg::T1));
  prog.Emit(lw(Reg::T3, 12, Reg::T0));
  prog.Emit(lw(Reg::T4, 24, Reg::T0));
  prog.Emit(lw(Reg::T5, 28, Reg::T0));
  prog.Emit(nop());
  const u32 status = prog.StoreResult(Reg::T3);
  const u32 low = prog.StoreResult(Reg::T4);
  const u32 high = prog.StoreResult(Reg::T5);

  prog.Run();
  EXPECT_EQ(prog.Result(status), 0u);
  const u64 first = (static_cast<u64>(prog.Result(high)) << 32) | prog.Result(low);
  EXPECT_NE(first, 0u);

  prog.Run();
  EXPECT_EQ(prog.Result(status), 0u);
  const u64 second = (static_cast<u64>(prog.Result(high)) << 32) | prog.Result(low);
  EXPECT_NE(second, first);
}

TEST_P(CPUExecution, COP0WriteInDelaySlotKeepsBranchTarget)
{
  // Enables a data breakpoint which never matches, or a pending software interrupt. Both leave the block early.
  static constexpr u32 dcic = (1u << 31) | (1u << 29) | (1u << 26) | (1u << 25) | (1u << 23);
  static constexpr u32 irq = 0x100u;

  // The branch is the instruction after the one at PROGRAM_BASE + 32, and skips the instruction after the delay slot.
  static constexpr u32 target = PROGRAM_BASE + 48;
  static constexpr struct
  {
    const char* name;
    u32 bits;
    bool taken;
  } branches[] = {
    {"j", j(target), true},
    {"jr", jr(Reg::T2), true},
    {"beq constant", beq(Reg::R0, Reg::R0, 8), true},
    {"bne constant", bne(Reg::R0, Reg::R0, 8), false},
    {"beq", beq(Reg::T1, Reg::R0, 8), true},
    {"bne", bne(Reg::T1, Reg::R0, 8), false},
  };

  // Interrupts store EPC and exit.
  const std::array handler = {mfc0(Reg::K0, 14),
                              lui(Reg::K1, static_cast<u16>(RAM_TEST_ADDR >> 16)),
                              sw(Reg::K0, 4, Reg::K1),
                              lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)),
                              sb(Reg::R0, static_cast<s16>(ADDR_EXIT), Reg::AT),
                              nop()};
  std::memcpy(&g_bus.ram[0x80], handler.data(), sizeof(handler));
  CPU::g_state.cop0_regs.BDA = RAM_TEST_ADDR + 0x1000;
  CPU::g_state.cop0_regs.BDAM = 0xFFFFFFFFu;

  for (const auto& branch : branches)
  {
    for (const bool interrupt : {false, true})
    {
      SCOPED_TRACE(::testing::Message() << branch.name << (interrupt ? " SR" : " DCIC"));
      CPU::g_state.cop0_regs.sr.bits = 0;
      CPU::g_state.cop0_regs.cause.bits = interrupt ? irq : 0u;
      std::memset(&g_bus.ram[RAM_TEST_ADDR & g_bus.ram_mask], 0, sizeof(u32) * 2);
      std::memset(&g_bus.ram[RESULTS_BASE & g_bus.ram_mask], 0, sizeof(u32));

      Program prog;
      prog.LoadImmediate(Reg::T0, interrupt ? (irq | 1u) : dcic);
      prog.LoadImmediate(Reg::T2, target);
      prog.LoadImmediate(Reg::T3, RAM_TEST_ADDR);
      prog.Emit(lw(Reg::T1, 0, Reg::T3));
      prog.Emit(addiu(Reg::A0, Reg::R0, 0));
      prog.Emit(branch.bits);
      prog.Emit(mtc0(Reg::T0, interrupt ? 12 : 7));
      prog.Emit(ori(Reg::A0, Reg::A0, 1));
      prog.Emit(ori(Reg::A0, Reg::A0, 2));
      prog.Emit(mtc0(Reg::R0, 7));
      const u32 path = prog.StoreResult(Reg::A0);
      prog.Run();

      if (interrupt)
      {
        // The interpreter executes one more instruction before the interrupt.
        const u32 next_pc = branch.taken ? target : (target - 4);
        const u32 delay = (GetParam() == CPUExecutionMode::Interpreter) ? 4 : 0;
        EXPECT_EQ(Program::ReadRAM(RAM_TEST_ADDR + 4), next_pc + delay);
      }
      else
      {
        // Changing dispatcher exits execution, resume until the program is finished.
        for (u32 attempt = 0; attempt < 2 && prog.Result(path) == 0; attempt++)
          CPU::Execute();

        EXPECT_EQ(prog.Result(path), branch.taken ? 2u : 3u);
      }
    }
  }

  CPU::g_state.cop0_regs.sr.bits = 0;
  CPU::g_state.cop0_regs.cause.bits = 0;
}

TEST_P(CPUExecution, DebugRegisterWriteCompletesLoadDelay)
{
  // Switching to the debug dispatcher and back again leaves the block early, a load just before that still finishes.
  static constexpr u32 dcic = (1u << 31) | (1u << 29) | (1u << 26) | (1u << 25) | (1u << 23);
  CPU::g_state.cop0_regs.BDA = RAM_TEST_ADDR + 0x1000;
  CPU::g_state.cop0_regs.BDAM = 0xFFFFFFFFu;
  std::memset(&g_bus.ram[RESULTS_BASE & g_bus.ram_mask], 0, sizeof(u32) * 2);

  Program prog;
  prog.LoadImmediate(Reg::T0, dcic);
  prog.LoadImmediate(Reg::T3, RAM_TEST_ADDR);
  prog.LoadImmediate(Reg::T2, 0x12345678u);
  prog.Emit(sw(Reg::T2, 0, Reg::T3));
  std::array<u32, 2> results;
  for (u32 i = 0; i < 2; i++)
  {
    prog.Emit(addiu(Reg::T1, Reg::R0, 1));
    prog.Emit(lw(Reg::T1, 0, Reg::T3));
    prog.Emit(mtc0((i == 0) ? Reg::T0 : Reg::R0, 7));
    prog.Emit(addu(Reg::A0, Reg::T1, Reg::R0));
    results[i] = prog.StoreResult(Reg::A0);
  }
  prog.Run();

  // Changing dispatcher exits execution, resume until the program is finished.
  for (u32 attempt = 0; attempt < 2 && prog.Result(results[1]) == 0; attempt++)
    CPU::Execute();

  EXPECT_EQ(prog.Result(results[0]), 0x12345678u) << "enabling";
  EXPECT_EQ(prog.Result(results[1]), 0x12345678u) << "disabling";
}

TEST_P(CPUExecution, BreakpointPausesOnEachLoopIteration)
{
  static constexpr u32 BREAKPOINT = PROGRAM_BASE + 3 * sizeof(u32);
  Program prog;
  prog.Emit(addiu(Reg::T0, Reg::R0, 3));
  prog.Emit(nop());                       // Loop.
  prog.Emit(addiu(Reg::T0, Reg::T0, -1)); // Breakpoint.
  prog.Emit(bne(Reg::T0, Reg::R0, -12));
  prog.Emit(nop());
  const u32 result = prog.StoreResult(Reg::T0);
  prog.Run();

  // Compiled blocks are redirected when the breakpoint is added, invalidated blocks when they're next executed.
  for (const bool invalidate : {false, true})
  {
    SCOPED_TRACE(invalidate);
    const u32 poison = 0xDEADBEEFu;
    std::memcpy(&g_bus.unprotected_ram[RESULTS_BASE & g_bus.ram_mask], &poison, sizeof(poison));
    if (invalidate)
      CPU::CodeCache::InvalidateAllRAMBlocks();
    EXPECT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Execute, BREAKPOINT));
    EXPECT_EQ(CPU::g_state.using_debug_dispatcher, GetParam() == CPUExecutionMode::Interpreter);
    CPU::SetPC(PROGRAM_BASE);
    for (u32 i = 0; i < 3; i++)
    {
      CPU::Execute();
      EXPECT_EQ(CPU::g_state.pc, BREAKPOINT);
    }

    EXPECT_TRUE(CPU::RemoveBreakpoint(CPU::BreakpointType::Execute, BREAKPOINT));
    CPU::Execute();
    EXPECT_EQ(prog.Result(result), 0u);
  }
}

TEST_P(CPUExecution, BreakpointInDelaySlotAfterSteppingBranch)
{
  static constexpr u32 BRANCH = PROGRAM_BASE + 2 * sizeof(u32);
  static constexpr u32 DELAY_SLOT = BRANCH + sizeof(u32);
  static constexpr u32 TARGET = DELAY_SLOT + 2 * sizeof(u32);
  EXPECT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Execute, BRANCH));
  EXPECT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Execute, DELAY_SLOT));
  EXPECT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Execute, TARGET));

  Program prog;
  prog.Emit(nop());
  prog.Emit(beq(Reg::R0, Reg::R0, 8));
  prog.Emit(mtc0(Reg::R0, 7)); // Checks for the debug dispatcher while finishing the branch.
  prog.Emit(nop());
  prog.Emit(nop());
  prog.Run();
  EXPECT_EQ(CPU::g_state.pc, BRANCH);

  CPU::SetSingleStepFlag();
  CPU::Execute();
  EXPECT_EQ(CPU::g_state.pc, DELAY_SLOT);
  CPU::Execute();
  EXPECT_EQ(CPU::g_state.pc, DELAY_SLOT);

  // The code cache returns after finishing the branch in the interpreter.
  CPU::Execute();
  if (GetParam() != CPUExecutionMode::Interpreter)
    CPU::Execute();
  EXPECT_EQ(CPU::g_state.pc, TARGET);
  CPU::ClearBreakpoints(true, true);
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, CPUExecution, ::testing::ValuesIn(EXECUTION_MODES), GetExecutionModeTestName);

TEST_P(CPUCop0Breakpoints, AddressEnablesAndTrapControl)
{
  for (const bool user_mode : {false, true})
  {
    for (const bool user_address : {false, true})
    {
      for (const u32 mode_enables : {0u, 1u << 29, 1u << 30, 3u << 29})
      {
        for (const bool debug_enable : {false, true})
        {
          for (const bool trap_enable : {false, true})
          {
            for (const u32 access : {0u, 1u, 2u})
            {
              SCOPED_TRACE(::testing::Message() << "user mode=" << user_mode << " user address=" << user_address
                                                << " modes=" << std::hex << mode_enables << " debug=" << debug_enable
                                                << " trap=" << trap_enable << " access=" << access);
              const u32 base = (access == 0 && user_address) ? (PROGRAM_BASE & CPU::KSEG_MASK) : PROGRAM_BASE;
              const u32 data_address = user_address ? (RAM_TEST_ADDR & CPU::KSEG_MASK) : RAM_TEST_ADDR;
              const u32 access_enable = (access == 0) ? (1u << 24) : ((1u << 25) | (1u << (25 + access)));
              const u32 dcic =
                mode_enables | access_enable | (debug_enable ? (1u << 23) : 0u) | (trap_enable ? (1u << 31) : 0u);
              const bool matches = debug_enable && (mode_enables & (1u << (user_address ? 30 : 29)));
              const u32 status = matches ? ((access == 0) ? 3u : ((access == 1) ? 13u : 21u)) : 0u;

              // Both paths capture DCIC and store the result through the common epilogue.
              const std::array handler = {mfc0(Reg::V0, 7),           nop(),        nop(),
                                          addiu(Reg::V1, Reg::R0, 1), j(base + 32), nop()};
              std::memcpy(&g_bus.ram[0x40], handler.data(), sizeof(handler));
              CPU::g_state.cop0_regs.sr.bits = (1u << 28) | (user_mode ? 2u : 0u);
              CPU::g_state.cop0_regs.dcic.bits = dcic;
              CPU::g_state.cop0_regs.BPC = base + 4;
              CPU::g_state.cop0_regs.BPCM = 0xFFFFFFFFu;
              CPU::g_state.cop0_regs.BDA = data_address;
              CPU::g_state.cop0_regs.BDAM = 0xFFFFFFFFu;
              CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v1)] = 0;
              CPU::UpdateDebugDispatcherFlag();
              CPU::CodeCache::Reset(); // Blocks which are recompiled too often are interpreted.

              Program prog;
              prog.Emit(nop());
              prog.LoadImmediate(Reg::T0, data_address);
              prog.Emit((access == 1) ? lw(Reg::T1, 0, Reg::T0) : sw(Reg::R0, 0, Reg::T0));
              prog.Emit(mfc0(Reg::V0, 7));
              prog.Emit(nop());
              prog.Emit(nop());
              const u32 captured_dcic = prog.StoreResult(Reg::V0);
              const u32 trapped = prog.StoreResult(Reg::V1);
              prog.RunAt(base);
              EXPECT_EQ(prog.Result(captured_dcic), dcic | status);
              EXPECT_EQ(prog.Result(trapped), matches && trap_enable ? 1u : 0u);
              CPU::g_state.cop0_regs.dcic.bits = 0;
              CPU::UpdateDebugDispatcherFlag();
            }
          }
        }
      }
    }
  }
}

TEST_P(CPUCop0Breakpoints, PartialWordBreakpointsUseFirstAccessedByte)
{
  for (const bool write : {false, true})
  {
    for (const bool right : {false, true})
    {
      for (const s16 offset : {0, 1, 2, 3})
      {
        for (const u32 breakpoint_offset : {0u, 1u, 2u, 3u, 4u})
        {
          for (const u32 mask : {0xFFFFFFFFu, 0xFFFFFFFCu})
          {
            SCOPED_TRACE(::testing::Message()
                         << "write=" << write << " right=" << right << " offset=" << offset
                         << " breakpoint offset=" << breakpoint_offset << " mask=" << std::hex << mask);
            // Status-only matching lets the access finish, so the program can report which byte matched.
            const u32 dcic = (1u << 23) | (1u << 25) | (1u << 29) | (1u << (write ? 27 : 26));
            CPU::g_state.cop0_regs.sr.bits = 0;
            CPU::g_state.cop0_regs.dcic.bits = dcic;
            CPU::g_state.cop0_regs.BDA = RAM_TEST_ADDR + breakpoint_offset;
            CPU::g_state.cop0_regs.BDAM = mask;
            CPU::UpdateDebugDispatcherFlag();

            Program prog;
            prog.LoadImmediate(Reg::T0, RAM_TEST_ADDR);
            prog.Emit(write ? (right ? swr(Reg::R0, offset, Reg::T0) : swl(Reg::R0, offset, Reg::T0)) :
                              (right ? lwr(Reg::T1, offset, Reg::T0) : lwl(Reg::T1, offset, Reg::T0)));
            prog.Emit(mfc0(Reg::V0, 7));
            prog.Emit(nop());
            const u32 captured_dcic = prog.StoreResult(Reg::V0);
            prog.Run();

            // Left accesses start at the aligned byte; right accesses start at the effective address.
            const u32 first_byte = right ? static_cast<u32>(offset) : 0u;
            const bool matches = (mask == 0xFFFFFFFFu) ? (breakpoint_offset == first_byte) : (breakpoint_offset < 4);
            EXPECT_EQ(prog.Result(captured_dcic), dcic | (matches ? (write ? 21u : 13u) : 0u));
            CPU::g_state.cop0_regs.dcic.bits = 0;
            CPU::UpdateDebugDispatcherFlag();
          }
        }
      }
    }
  }
}

TEST_P(CPUCop0Breakpoints, DataTrapsStopAccessesAndPreserveAlignmentExceptions)
{
  struct Access
  {
    u32 opcode;
    u32 alignment;
    bool write;
    u32 ce;
  };
  const Access accesses[] = {
    {0x20, 1, false, 0}, {0x24, 1, false, 0}, {0x21, 2, false, 1}, {0x25, 2, false, 1}, {0x23, 4, false, 3},
    {0x22, 1, false, 2}, {0x26, 1, false, 2}, {0x28, 1, true, 0},  {0x29, 2, true, 1},  {0x2B, 4, true, 3},
    {0x2A, 1, true, 2},  {0x2E, 1, true, 2},  {0x30, 4, false, 0}, {0x31, 4, false, 1}, {0x32, 4, false, 2},
    {0x33, 4, false, 3}, {0x38, 4, true, 0},  {0x39, 4, true, 1},  {0x3A, 4, true, 2},  {0x3B, 4, true, 3},
  };
  for (const Access& access : accesses)
  {
    for (const bool mapped : {false, true})
    {
      for (const u32 offset : {0u, 1u, 2u, 3u})
      {
        for (const bool delay_slot : {false, true})
        {
          SCOPED_TRACE(::testing::Message() << "opcode=" << std::hex << access.opcode << " mapped=" << mapped
                                            << " offset=" << offset << " delay slot=" << delay_slot);
          for (const u32 vector : {0x40u, 0x80u})
          {
            const std::array handler = {addiu(Reg::V1, Reg::R0, static_cast<s16>(vector)),
                                        lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)),
                                        sb(Reg::R0, static_cast<s16>(ADDR_EXIT), Reg::AT), nop()};
            std::memcpy(&g_bus.ram[vector], handler.data(), sizeof(handler));
          }
          const u32 address = ((mapped) ? RAM_TEST_ADDR : 0x40180000u) + offset;
          const u32 dcic = (1u << 23) | (1u << 25) | (3u << 29) | (1u << 31) | (1u << ((access.write) ? 27 : 26));
          CPU::g_state.cop0_regs.sr.bits = 0xF0000000u;
          CPU::g_state.cop0_regs.cause.bits = 0;
          CPU::g_state.cop0_regs.BadVaddr = 0xDEADBEEFu;
          CPU::g_state.cop0_regs.dcic.bits = dcic;
          CPU::g_state.cop0_regs.BDA = (access.opcode == 0x22 || access.opcode == 0x2A) ? (address & ~3u) : address;
          CPU::g_state.cop0_regs.BDAM = 0xFFFFFFFFu;
          CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v1)] = 0;
          CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::t1)] = 0xAABBCCDDu;
          const u32 original_memory = 0x12345678u;
          std::memcpy(&g_bus.ram[RAM_TEST_ADDR & g_bus.ram_mask], &original_memory, sizeof(original_memory));
          CPU::UpdateDebugDispatcherFlag();

          Program prog;
          prog.LoadImmediate(Reg::T0, address);
          if (delay_slot)
            prog.Emit(beq(Reg::R0, Reg::R0, 1));
          prog.Emit((access.opcode << 26) | srcVal(Reg::T0) | tgtVal(Reg::T1));
          prog.Emit(nop());
          prog.Run();

          const bool misaligned = (offset % access.alignment) != 0;
          const u32 exception = (misaligned) ? ((access.write) ? 5u : 4u) : 9u;
          const u32 cause =
            (exception << 2) | ((misaligned) ? (access.ce << 28) : 0u) | ((delay_slot) ? 0xC0000000u : 0u);
          EXPECT_EQ(CPU::g_state.cop0_regs.cause.bits, cause);
          EXPECT_EQ(CPU::g_state.cop0_regs.EPC, PROGRAM_BASE + 12);
          EXPECT_EQ(CPU::g_state.cop0_regs.BadVaddr, (misaligned) ? address : 0xDEADBEEFu);
          EXPECT_EQ(CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v1)], (misaligned) ? 0x80u : 0x40u);
          EXPECT_EQ(CPU::g_state.cop0_regs.dcic.bits, dcic | ((access.write) ? 21u : 13u));
          EXPECT_EQ(CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::t1)], 0xAABBCCDDu);
          EXPECT_EQ(Program::ReadRAM(RAM_TEST_ADDR), original_memory);
          CPU::g_state.cop0_regs.dcic.bits = 0;
          CPU::UpdateDebugDispatcherFlag();
        }
      }
    }
  }
}

TEST_P(CPUCop0Breakpoints, ExecutionMatchesBeforeFetchFaults)
{
  g_settings.cpu_recompiler_memory_exceptions = true; // Needed for misaligned branches.
  std::vector<u32> addresses = {0x20010000u, 0x40010000u, 0x60010000u, 0xC0010000u,
                                0xE0010000u, 0x00030001u, 0x80030001u};
  for (const u32 segment : {0u, 0x80000000u, 0xA0000000u})
  {
    // Physical holes, scratchpad, and I/O aren't instruction-fetchable in any of these aliases.
    for (const u32 physical : {0x01000000u, 0x1F800000u, 0x1F801000u})
    {
      for (const u32 offset : {0u, 4u, 8u, 12u})
        addresses.push_back(segment | physical | offset);
    }
  }
  for (const u32 address : addresses)
  {
    for (const u32 address_enables : {0u, 1u << 29, 1u << 30, 3u << 29})
    {
      for (const bool trap : {false, true})
      {
        for (const bool match : {false, true})
        {
          for (const u32 initial_status : {0u, 0x3Fu})
          {
            for (const u32 mask : {0xFFFFFFFFu, 0xFFFFFF00u})
            {
              SCOPED_TRACE(::testing::Message()
                           << "address=" << std::hex << address << " enables=" << address_enables << " trap=" << trap
                           << " match=" << match << " status=" << initial_status << " mask=" << mask);
              WriteExitHandler(0x40);
              WriteExitHandler(0x80);
              const u32 dcic = (1u << 23) | (1u << 24) | address_enables | ((trap) ? (1u << 31) : 0u) | initial_status;
              CPU::g_state.cop0_regs.sr.bits = 0;
              CPU::g_state.cop0_regs.cause.bits = 0;
              CPU::g_state.cop0_regs.BadVaddr = 0xDEADBEEFu;
              CPU::g_state.cop0_regs.dcic.bits = dcic;
              CPU::g_state.cop0_regs.BPC = address + ((match) ? 0u : 0x100u);
              CPU::g_state.cop0_regs.BPCM = mask;
              CPU::UpdateDebugDispatcherFlag();

              const bool interpreter = (GetParam() == CPUExecutionMode::Interpreter);
              EXPECT_EQ(CPU::g_state.using_debug_dispatcher, interpreter && address_enables != 0u);

              Program prog;
              prog.LoadImmediate(Reg::T0, address);
              prog.Emit(jr(Reg::T0));
              prog.Emit(nop());
              prog.Run();

              // The code cache doesn't record matches when branching to misaligned addresses, they never trap.
              const bool misaligned = (address & 3u) != 0;
              const bool matched = match && (interpreter || !misaligned) &&
                                   (address_enables & (1u << ((address & 0x80000000u) ? 29 : 30)));
              const bool trapped = matched && trap && !misaligned;
              EXPECT_EQ(CPU::g_state.cop0_regs.EPC, address);
              EXPECT_EQ(CPU::g_state.cop0_regs.cause.bits, (misaligned) ? 0x10u : ((trapped) ? 0x24u : 0x18u));
              EXPECT_EQ(CPU::g_state.cop0_regs.BadVaddr, (misaligned) ? address : 0xDEADBEEFu);
              EXPECT_EQ(GetExecutedVector(), (trapped) ? 0x40u : 0x80u);
              EXPECT_EQ(CPU::g_state.cop0_regs.dcic.bits, dcic | ((matched) ? 3u : 0u));
              CPU::g_state.cop0_regs.dcic.bits = 0;
              CPU::UpdateDebugDispatcherFlag();
            }
          }
        }
      }
    }
  }
  g_settings.cpu_recompiler_memory_exceptions = false;
  CPU::UpdateDebugDispatcherFlag();
  CPU::CodeCache::Reset();
}

TEST_P(CPUCop0Breakpoints, ExecutionBreakpointsMatchExpansionCode)
{
  // Not the first address which matches the masks with ignored bits.
  for (const u32 address : {0x1F000010u, 0x9F000010u, 0xBF000010u})
  {
    for (const auto& [bpc, mask, trap] :
         {std::tuple(address, 0xFFFFFFFFu, false), std::tuple(address, 0xFFFFFFFFu, true),
          std::tuple(address + 0x10u, 0xFFFFFF0Fu, true) /* Gap in the mask. */,
          std::tuple(0x1F00E728u, 0x1FFC0000u, true) /* Crash Bash's libcrypt check, the low bits are its key. */})
    {
      SCOPED_TRACE(::testing::Message() << "address=" << std::hex << address << " mask=" << mask << " trap=" << trap);
      WriteExitHandler(0x40);
      WriteExitHandler(0x80);
      const u32 dcic = (1u << 23) | (1u << 24) | (3u << 29) | ((trap) ? (1u << 31) : 0u);
      CPU::g_state.cop0_regs.sr.bits = 0;
      CPU::g_state.cop0_regs.cause.bits = 0;
      CPU::g_state.cop0_regs.dcic.bits = dcic;
      CPU::g_state.cop0_regs.BPC = bpc;
      CPU::g_state.cop0_regs.BPCM = mask;
      CPU::UpdateDebugDispatcherFlag();
      EXPECT_EQ(CPU::g_state.using_debug_dispatcher, GetParam() == CPUExecutionMode::Interpreter);

      Program prog;
      prog.LoadImmediate(Reg::T0, address);
      prog.Emit(jr(Reg::T0));
      prog.Emit(nop());
      prog.Run();

      // The null PIO device returns FFFFFFFF: fetching succeeds, then the instruction is reserved.
      EXPECT_EQ(CPU::g_state.cop0_regs.cause.Excode, (trap) ? CPU::Exception::BP : CPU::Exception::RI);
      EXPECT_EQ(CPU::g_state.cop0_regs.EPC, address);
      EXPECT_EQ(GetExecutedVector(), (trap) ? 0x40u : 0x80u);
      EXPECT_EQ(CPU::g_state.cop0_regs.dcic.bits, dcic | 3u);
      CPU::g_state.cop0_regs.dcic.bits = 0;
      CPU::UpdateDebugDispatcherFlag();
    }
  }
}

TEST_P(CPUCop0Breakpoints, FailedCacheFillPreservesPrefetchedExceptionHandler)
{
  for (const u32 segment : {0u, 0x80000000u})
  {
    for (const bool trap : {false, true})
    {
      const u32 vector = (trap) ? 0x80000040u : 0x80000080u;
      const u32 address = segment | 0x01000000u | (vector & 0xFFu);
      SCOPED_TRACE(::testing::Message() << "address=" << std::hex << address << " trap=" << trap);
      const u32 handler_instruction = addiu(Reg::V1, Reg::R0, 1);
      std::memcpy(&g_bus.ram[vector & g_bus.ram_mask], &handler_instruction, sizeof(handler_instruction));
      CPU::g_state.cop0_regs.sr.bits = 0;
      CPU::g_state.cop0_regs.dcic.bits = (1u << 23) | (1u << 24) | (3u << 29) | ((trap) ? (1u << 31) : 0u);
      CPU::g_state.cop0_regs.BPC = address;
      CPU::g_state.cop0_regs.BPCM = 0xFFFFFFFFu;
      CPU::UpdateDebugDispatcherFlag();
      CPU::ClearICache();

      u32 instruction;
      ASSERT_TRUE(CPU::FillICache<true>(vector, &instruction));
      ASSERT_EQ(instruction, handler_instruction);
      EXPECT_FALSE(CPU::FillICache<true>(address, &instruction));
      EXPECT_EQ(CPU::g_state.pc, vector);
      EXPECT_EQ(CPU::g_state.next_instruction.bits, handler_instruction);
      EXPECT_EQ(CPU::g_state.cop0_regs.cause.Excode, (trap) ? CPU::Exception::BP : CPU::Exception::IBE);
      CPU::g_state.cop0_regs.dcic.bits = 0;
      CPU::UpdateDebugDispatcherFlag();
    }
  }
}

TEST_P(CPUCop0Breakpoints, BPCAndBPCMWriteOrderDoesNotAffectDispatch)
{
  for (const bool mask_first : {false, true})
  {
    SCOPED_TRACE(::testing::Message() << "mask first=" << mask_first);
    WriteExitHandler(0x40);
    CPU::g_state.cop0_regs.sr.bits = 0;
    CPU::g_state.cop0_regs.cause.bits = 0;
    CPU::g_state.cop0_regs.dcic.bits = (1u << 23) | (1u << 24) | (1u << 29) | (1u << 31);
    CPU::g_state.cop0_regs.BPC = 0x81000000u;
    CPU::g_state.cop0_regs.BPCM = 0xFFFFFFFFu;
    CPU::UpdateDebugDispatcherFlag();
    EXPECT_EQ(CPU::g_state.using_debug_dispatcher, GetParam() == CPUExecutionMode::Interpreter);

    const u32 target = PROGRAM_BASE + 28;
    Program prog;
    prog.LoadImmediate(Reg::T0, 0xFFFFFFFFu);
    prog.LoadImmediate(Reg::T1, target);
    prog.Emit((mask_first) ? mtc0(Reg::T0, 11) : mtc0(Reg::T1, 3));
    prog.Emit((mask_first) ? mtc0(Reg::T1, 3) : mtc0(Reg::T0, 11));
    prog.Emit(addiu(Reg::V1, Reg::R0, 0x11));
    prog.Run();
    // Enabling the debug dispatcher exits execution; resume until the program or handler exits.
    for (u32 attempt = 0; attempt < 2 && GetExecutedVector() == 0; attempt++)
      CPU::Execute();

    EXPECT_EQ(GetExecutedVector(), 0x40u);
    EXPECT_EQ(CPU::g_state.cop0_regs.EPC, target);
    EXPECT_EQ(CPU::g_state.cop0_regs.cause.Excode, CPU::Exception::BP);
    CPU::g_state.cop0_regs.dcic.bits = 0;
    CPU::UpdateDebugDispatcherFlag();
  }
}

TEST_P(CPUCop0Breakpoints, ExecutionBreakpointInCompiledBlock)
{
  // The delay slot is in the next 64KB, but the block belongs to the LUT table which it starts in.
  static constexpr u32 target = 0x80020000u;
  Program prog;
  prog.Emit(nop());
  prog.Emit(beq(Reg::R0, Reg::R0, 4));
  prog.Emit(addiu(Reg::V0, Reg::R0, 5));
  const u32 result = prog.StoreResult(Reg::V0);
  prog.RunAt(target - 12);
  WriteExitHandler(0x40);
  CPU::g_state.cop0_regs.sr.bits = 0;
  CPU::g_state.cop0_regs.BPC = target;

  // Zero disables the breakpoint, which goes back to the compiled block.
  for (const u32 mask : {0xFFFFFFFFu, 0u, 0x1FFFFFFFu, 0u})
  {
    SCOPED_TRACE(mask);
    CPU::g_state.cop0_regs.BPCM = mask;
    CPU::g_state.cop0_regs.dcic.bits = (1u << 23) | (1u << 24) | (1u << 29) | (1u << 31);
    CPU::UpdateDebugDispatcherFlag();
    CPU::SetPC(target - 12);
    CPU::Execute();
    EXPECT_EQ(prog.Result(result), (mask != 0) ? 0x40u : 5u);
    if (mask != 0)
      EXPECT_EQ(CPU::g_state.cop0_regs.EPC, target - 4);
  }

  CPU::g_state.cop0_regs.dcic.bits = 0;
  CPU::UpdateDebugDispatcherFlag();
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, CPUCop0Breakpoints, ::testing::ValuesIn(EXECUTION_MODES),
                         GetExecutionModeTestName);

TEST_P(CPUInterruptTiming, StatusWriteAllowsFollowingInstructionBeforeInterrupt)
{
  for (const bool debug : {false, true})
  {
    for (const u32 base : {PROGRAM_BASE, PROGRAM_BASE | 0x20000000u})
    {
      for (const u32 irq : {0x100u, 0x200u, 0x400u})
      {
        for (const bool enable_ie : {false, true})
        {
          for (const u32 following : {0u, 1u, 2u})
          {
            SCOPED_TRACE(::testing::Message() << "debug=" << debug << " base=" << std::hex << base << " irq=" << irq
                                              << " enable IE=" << enable_ie << " following=" << following);
            g_settings.bios_tty_logging = debug;
            CPU::g_state.cop0_regs.sr.bits = (enable_ie) ? irq : 1u;
            CPU::g_state.cop0_regs.cause.bits = irq;
            CPU::g_state.cop0_regs.EPC = 0;
            CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v0)] = 0;
            CPU::g_state.regs.lo = 0x12345678u;
            CPU::g_state.muldiv_completion_tick = CPU::g_state.pending_ticks + 128;
            CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::t3)] = RAM_TEST_ADDR;
            const u32 loaded_value = 0x55667788u;
            std::memcpy(&g_bus.ram[RAM_TEST_ADDR & g_bus.ram_mask], &loaded_value, sizeof(loaded_value));
            CPU::UpdateDebugDispatcherFlag();
            EXPECT_EQ(CPU::g_state.using_debug_dispatcher, debug);
            // Exercise the boundary even when another event is already due at the SR write.
            s_event->SetIntervalAndSchedule(1);

            Program prog;
            prog.LoadImmediate(Reg::T0, irq | 1u);
            prog.Emit(mtc0(Reg::T0, 12));
            const std::array instructions = {addiu(Reg::V0, Reg::R0, 1), mflo(Reg::V0), lw(Reg::V0, 0, Reg::T3)};
            prog.Emit(instructions[following]);
            prog.Emit(divu(Reg::R0, Reg::R0));
            prog.Emit(nop());
            prog.RunAt(base);

            const std::array expected = {1u, 0x12345678u, loaded_value};
            EXPECT_EQ(CPU::g_state.cop0_regs.EPC, base + 20);
            EXPECT_EQ(CPU::g_state.cop0_regs.cause.bits, irq);
            EXPECT_EQ(CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v0)], expected[following]);
            EXPECT_EQ(CPU::g_state.regs.lo, 0x12345678u);
            CPU::g_state.cop0_regs.sr.bits = 0;
            CPU::g_state.cop0_regs.cause.bits = 0;
          }
        }
      }
    }
  }
}

TEST_P(CPUInterruptTiming, CauseWriteInterruptRemainsImmediate)
{
  for (const bool debug : {false, true})
  {
    for (const u32 base : {PROGRAM_BASE, PROGRAM_BASE | 0x20000000u})
    {
      for (const u32 irq : {0x100u, 0x200u})
      {
        g_settings.bios_tty_logging = debug;
        CPU::g_state.cop0_regs.sr.bits = irq | 1u;
        CPU::g_state.cop0_regs.cause.bits = 0;
        CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v0)] = 0;
        CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::t2)] = 1;
        CPU::UpdateDebugDispatcherFlag();

        Program prog;
        prog.LoadImmediate(Reg::T0, irq);
        prog.Emit(mtc0(Reg::T0, 13));
        prog.Emit(addu(Reg::V0, Reg::T2, Reg::R0));
        prog.RunAt(base);

        EXPECT_EQ(CPU::g_state.cop0_regs.EPC, base + 16);
        EXPECT_EQ(CPU::g_state.cop0_regs.cause.bits, irq);
        EXPECT_EQ(CPU::g_state.regs.r[static_cast<u32>(CPU::Reg::v0)], 0u);
        CPU::g_state.cop0_regs.sr.bits = 0;
        CPU::g_state.cop0_regs.cause.bits = 0;
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Interpreter, CPUInterruptTiming, ::testing::Values(CPUExecutionMode::Interpreter),
                         GetExecutionModeTestName);

TEST_P(CPUMemoryExecution, FastmemAccessesFollowDRAMWindowsAndInstalledRAM)
{
  // The normal result buffer starts at 1 MB, outside the smallest DRAM window.
  static constexpr u32 result_address = 0x80070000;
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    for (const CPURAMSize size :
         {CPURAMSize::Default, CPURAMSize::Expanded4MB, CPURAMSize::Expanded8MB, CPURAMSize::Expanded16MB})
    {
      SCOPED_TRACE(Settings::GetCPURAMSizeName(size));
      ResetMemory(size, mode);
      for (u32 window = 0; window < 16; window++)
      {
        SCOPED_TRACE(window);
        SetWindow((window << 8) | 0x88);
        for (const u32 segment : {0u, 0x80000000u, 0xA0000000u})
        {
          for (u32 offset = 0x20000; offset < g_bus.ram_mapped_size; offset += 1048576)
          {
            const u32 address = segment | offset;
            SCOPED_TRACE(address);
            const u32 value = 0x12340000 | (offset / 1048576);
            ASSERT_TRUE(CPU::SafeWriteMemoryWord(address, value));

            // Space out recompiles of the same PC so the SMC fallback limit cannot turn this into an interpreter
            // test after the first few addresses. The dispatch check below verifies that it stays compiled.
            for (u32 i = 0; i < 15; i++)
              System::IncrementFrameNumber();
            Program prog;
            prog.LoadImmediate(Reg::T0, address);
            prog.Emit(lw(Reg::T1, 0, Reg::T0));
            prog.Emit(nop());
            prog.LoadImmediate(Reg::T9, result_address);
            prog.Emit(sw(Reg::T1, 0, Reg::T9));
            prog.LoadImmediate(Reg::T1, value ^ 0x55555555);
            prog.Emit(sw(Reg::T1, 0, Reg::T0));
            prog.Run();

            EXPECT_EQ(Program::ReadRAM(result_address), value);
            u32 written_value;
            ASSERT_TRUE(CPU::SafeReadMemoryWord(address, &written_value));
            EXPECT_EQ(written_value, value ^ 0x55555555);
            ExpectRecompiledBlock(PROGRAM_BASE);
          }
        }
      }
    }
  }
}

TEST_P(CPUMemoryExecution, MirrorBranchAcrossPageUsesManualProtectionWithoutInterpreterFallback)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Default, mode);
    const u32 page_end_pc = (PROGRAM_BASE | Bus::RAM_DEFAULT_SIZE) + HOST_PAGE_SIZE * 2;
    const u32 block_pc = page_end_pc - 4 * sizeof(u32);
    const u32 exit_pc = PROGRAM_BASE + HOST_PAGE_SIZE * 4;
    WriteCode(block_pc, {addiu(Reg::V0, Reg::R0, 42), nop(), nop(), j(exit_pc), sw(Reg::V0, 0, Reg::T9)});
    WriteCode(exit_pc, {sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT), j(exit_pc), nop()});

    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.Emit(j(block_pc));
    prog.Emit(nop());
    prog.Run(2);
    EXPECT_EQ(prog.Result(0), 42u);
    ExpectRecompiledBlock(block_pc);

    // Change RAM without invalidating the block. The manual check must inspect the mirrored backing bytes.
    WriteCode(block_pc, {addiu(Reg::V0, Reg::R0, 43)});
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 43u);
    ExpectRecompiledBlock(block_pc);
  }
}

TEST_P(CPUMemoryExecution, ManualProtectionTransitionCountsOnlyChangedCode)
{
  if (GetParam() != CPUExecutionMode::Recompiler)
    GTEST_SKIP() << "Checks recompiler dispatch after the page protection changes.";

  const auto run_again = []() {
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
  };
  for (const bool change_on_transition : {false, true})
  {
    SCOPED_TRACE(change_on_transition);
    ResetMemory(CPURAMSize::Default, CPUFastmemMode::Disabled);
    const u32 page = Bus::GetRAMCodePageIndex(PROGRAM_BASE);
    const u32 instruction_pc = PROGRAM_BASE + sizeof(u32); // After the test program's prologue.
    Program prog;
    prog.Emit(addiu(Reg::V0, Reg::R0, 1));
    const u32 slot = prog.StoreResult(Reg::V0);
    prog.Run();
    ASSERT_EQ(prog.Result(slot), 1u);

    CPU::CodeCache::InvalidateBlocksWithPageIndex(page);
    WriteCode(instruction_pc, {addiu(Reg::V0, Reg::R0, 2)});
    run_again();
    ASSERT_EQ(prog.Result(slot), 2u);
    ASSERT_TRUE(Bus::IsRAMCodePage(page));

    // Leave this block invalidated while other writes push the page into manual protection.
    for (u32 i = 0; i < 4; i++)
      CPU::CodeCache::InvalidateBlocksWithPageIndex(page);
    if (change_on_transition)
      WriteCode(instruction_pc, {addiu(Reg::V0, Reg::R0, 3)});
    run_again();
    EXPECT_EQ(prog.Result(slot), change_on_transition ? 3u : 2u);
    EXPECT_FALSE(Bus::IsRAMCodePage(page));
    const void* const* code = &CPU::CodeCache::g_code_lut[PROGRAM_BASE >> CPU::CodeCache::LUT_TABLE_SHIFT][0];
    EXPECT_NE(*code, CPU::CodeCache::g_recompiler_functions.interpret_block);

    // The 10th compile falls back to the interpreter, the transition only counts if the code changed.
    for (u32 count = change_on_transition ? 4 : 3; count <= 10; count++)
    {
      SCOPED_TRACE(count);
      WriteCode(instruction_pc, {addiu(Reg::V0, Reg::R0, static_cast<s16>(count + 1))});
      run_again();
      EXPECT_EQ(prog.Result(slot), count + 1);
      EXPECT_EQ(*code == CPU::CodeCache::g_recompiler_functions.interpret_block, count == 10);
    }
  }
}

TEST_P(CPUMemoryExecution, BlockWrappingPhysicalRAMSeesChangedDelaySlot)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Default, mode);

    // The delay slot is in the next mirror, backed by the start of physical RAM.
    const u32 block_pc = 0x80000000u + (Bus::RAM_DEFAULT_SIZE * 2) - sizeof(u32);
    const u32 exit_pc = PROGRAM_BASE + HOST_PAGE_SIZE * 4;
    WriteCode(block_pc, {j(exit_pc), nop()});
    WriteCode(exit_pc, {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT),
                        j(exit_pc), nop()});

    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.Emit(addiu(Reg::V0, Reg::R0, 42));
    prog.Emit(j(block_pc));
    prog.Emit(nop());
    prog.Run(2);
    ASSERT_EQ(prog.Result(0), 42u);

    // Change the delay slot without invalidating the block.
    WriteCode(block_pc + sizeof(u32), {addiu(Reg::V0, Reg::R0, 43)});
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 43u);
  }
}

TEST_P(CPUMemoryExecution, MirrorPageRemainsCompiledAfterRepeatedInvalidation)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Default, mode);
    const u32 block_pc = (PROGRAM_BASE | 0x00600000u) + HOST_PAGE_SIZE * 2;
    const u32 exit_pc = PROGRAM_BASE + HOST_PAGE_SIZE * 4;
    WriteCode(block_pc, {addiu(Reg::V0, Reg::R0, 42), sw(Reg::V0, 0, Reg::T9), j(exit_pc), nop()});
    WriteCode(exit_pc, {sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT), j(exit_pc), nop()});

    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.Emit(j(block_pc));
    prog.Emit(nop());
    prog.Run();
    for (u32 i = 0; i < 8; i++)
    {
      // Leave the instructions unchanged so ordinary invalidation can revalidate them. Frequent invalidations
      // eventually switch the page to manual checking, which must use the same backing bytes.
      CPU::CodeCache::InvalidateBlocksWithPageIndex(Bus::GetRAMCodePageIndex(block_pc));
      CPU::SetPC(PROGRAM_BASE);
      CPU::Execute();
      EXPECT_EQ(prog.Result(0), 42u);
      ExpectRecompiledBlock(block_pc);
    }
  }
}

TEST_P(CPUMemoryExecution, BlockDelaySlotBecomesUnmappedWhenWindowShrinks)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Expanded8MB, mode);
    static constexpr u32 block_pc = 0xA01FFFFC;
    static constexpr u32 exit_pc = 0xA0020000;
    WriteExceptionHandler(exit_pc);
    WriteCode(block_pc, {j(exit_pc), addiu(Reg::V0, Reg::R0, 43)});
    WriteCode(exit_pc, {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT),
                        j(exit_pc), nop()});

    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.Emit(addiu(Reg::V0, Reg::R0, 42));
    prog.LoadImmediate(Reg::T8, block_pc);
    prog.Emit(jr(Reg::T8));
    prog.Emit(nop());
    prog.Run(2);
    ASSERT_EQ(prog.Result(0), 43u);

    // Shrinking to 2MB leaves the delay slot unmapped, so the cached block must not be reused. Memory state loads
    // invalidate all blocks again, which must not allow it to be revalidated either.
    SetWindow(0x488);
    ASSERT_EQ(g_bus.ram_mapped_size, Bus::RAM_DEFAULT_SIZE);
    CPU::CodeCache::InvalidateAllRAMBlocks();
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 99u);
  }
}

TEST_P(CPUMemoryExecution, UnmappedCodeIsCompiledWhenWindowExpands)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Expanded8MB, mode);
    static constexpr u32 block_pc = 0xA0610000;
    static constexpr u32 exit_pc = 0xA0020000;
    WriteExceptionHandler(exit_pc);
    WriteCode(block_pc, {addiu(Reg::V0, Reg::R0, 43), j(exit_pc), nop()});
    WriteCode(exit_pc, {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT),
                        j(exit_pc), nop()});

    // Dispatch while the code is unmapped.
    SetWindow(0x488);
    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.LoadImmediate(Reg::T8, block_pc);
    prog.Emit(jr(Reg::T8));
    prog.Emit(nop());
    prog.Run(1);
    ASSERT_EQ(prog.Result(0), 99u);

    // Once mapped, it should be cached rather than left on the interpreter fallback.
    SetWindow(0xB88);
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 43u);
    if (GetParam() != CPUExecutionMode::Interpreter)
      EXPECT_TRUE(Bus::IsRAMCodePage(Bus::GetRAMCodePageIndex(block_pc)));
    ExpectRecompiledBlock(block_pc);
  }
}

TEST_P(CPUMemoryExecution, BranchWithUnmappedDelaySlotIsCompiledWhenWindowExpands)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Expanded8MB, mode);
    static constexpr u32 block_pc = 0xA01FFFFC;
    static constexpr u32 exit_pc = 0xA0020000;
    WriteExceptionHandler(exit_pc);
    WriteCode(block_pc, {j(exit_pc), addiu(Reg::V0, Reg::R0, 43)});
    WriteCode(exit_pc, {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT),
                        j(exit_pc), nop()});

    // Dispatch while the delay slot is unmapped.
    SetWindow(0x488);
    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.LoadImmediate(Reg::T8, block_pc);
    prog.Emit(jr(Reg::T8));
    prog.Emit(nop());
    prog.Run(1);
    ASSERT_EQ(prog.Result(0), 99u);

    // The branch is below the old window end, but should still be retried.
    SetWindow(0xB88);
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 43u);
    ExpectRecompiledBlock(block_pc);
  }
}

TEST_P(CPUMemoryExecution, BIOSLinkToUnmappedCodeIsRetriedWhenWindowExpands)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Expanded8MB, mode);
    static constexpr u32 block_pc = 0xA0610000;
    static constexpr u32 bios_pc = 0xBFC10000;
    static constexpr u32 exit_pc = 0xA0020000;
    WriteExceptionHandler(exit_pc);
    WriteCode(block_pc, {addiu(Reg::V0, Reg::R0, 43), j(exit_pc), nop()});
    WriteCode(exit_pc, {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT),
                        j(exit_pc), nop()});

    // BIOS blocks aren't invalidated with RAM, so their direct link to the RAM code must be updated.
    static constexpr std::array<u32, 4> bios_code = {lui(Reg::T8, static_cast<u16>(block_pc >> 16)),
                                                     ori(Reg::T8, Reg::T8, static_cast<u16>(block_pc & 0xFFFFu)),
                                                     jr(Reg::T8), nop()};
    std::memcpy(g_bus.bios + (bios_pc & Bus::BIOS_MASK), bios_code.data(), sizeof(bios_code));

    // Dispatch while the code is unmapped.
    SetWindow(0x488);
    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.LoadImmediate(Reg::T8, bios_pc);
    prog.Emit(jr(Reg::T8));
    prog.Emit(nop());
    prog.Run(1);
    ASSERT_EQ(prog.Result(0), 99u);

    SetWindow(0xB88);
    CPU::ClearICache();
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 43u);
    if (GetParam() != CPUExecutionMode::Interpreter)
      EXPECT_TRUE(Bus::IsRAMCodePage(Bus::GetRAMCodePageIndex(block_pc)));
    ExpectRecompiledBlock(block_pc);
  }
}

TEST_P(CPUMemoryExecution, Expanded16MBCodeUsesCodeCache)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Expanded16MB, mode);
    SetWindow(0xF88);
    for (const u32 address : {0x00C10000u, 0x80C10000u, 0xA0C10000u})
    {
      SCOPED_TRACE(address);
      CPU::CodeCache::Reset();
      Program prog;
      prog.LoadImmediate(Reg::V0, 42);
      const u32 slot = prog.StoreResult(Reg::V0);
      prog.RunAt(address, 2);
      EXPECT_EQ(prog.Result(slot), 42u);
      if (GetParam() != CPUExecutionMode::Interpreter)
        EXPECT_TRUE(Bus::IsRAMCodePage(Bus::GetRAMCodePageIndex(address)));
      ExpectRecompiledBlock(address);
    }
  }
}

TEST_P(CPUMemoryExecution, CachedFetchFromUnmappedRAMRaisesBusError)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Default, mode);
    static constexpr u32 block_pc = 0x80650000;
    static constexpr u32 exit_pc = 0xA0020000;
    WriteExceptionHandler(exit_pc);
    WriteCode(block_pc, {addiu(Reg::V0, Reg::R0, 43), j(exit_pc), nop()});
    WriteCode(exit_pc, {sw(Reg::V0, 0, Reg::T9), sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT),
                        j(exit_pc), nop()});
    Program prog;
    prog.Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
    prog.LoadImmediate(Reg::T8, block_pc);
    prog.Emit(jr(Reg::T8));
    prog.Emit(nop());
    prog.Run(1);
    ASSERT_EQ(prog.Result(0), 43u);

    // The mirror is unmapped once the window shrinks. Fetching through the cached segment must raise a bus error,
    // even though the code was previously cached.
    SetWindow(0x888);
    CPU::ClearICache();
    CPU::g_state.cop0_regs.BadVaddr = 0x12345678;
    CPU::SetPC(PROGRAM_BASE);
    CPU::Execute();
    EXPECT_EQ(prog.Result(0), 99u);
    EXPECT_EQ(static_cast<u8>(CPU::g_state.cop0_regs.cause.Excode.GetValue()), static_cast<u8>(CPU::Exception::IBE));
    EXPECT_EQ(CPU::g_state.cop0_regs.EPC, block_pc);
    EXPECT_EQ(CPU::g_state.cop0_regs.BadVaddr, 0x12345678u);
  }
}

TEST_P(CPUMemoryExecution, FetchFromUnmappedSegmentDoesNotSetBranchDelay)
{
  // The jump's delay slot has already completed when the fetch faults, so the exception isn't in a delay slot.
  static constexpr u32 target = 0xC0000000;
  static constexpr u32 exit_pc = 0xA0020000;
  ResetMemory(CPURAMSize::Default, g_settings.cpu_fastmem_mode);
  WriteExceptionHandler(exit_pc);
  WriteCode(exit_pc, {sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT), j(exit_pc), nop()});
  CPU::g_state.cop0_regs.dcic.bits = 0;
  CPU::g_state.cop0_regs.cause.bits = 0;
  CPU::g_state.cop0_regs.TAR = 0x12345678;
  CPU::UpdateDebugDispatcherFlag();

  Program prog;
  prog.LoadImmediate(Reg::T8, target);
  prog.Emit(jr(Reg::T8));
  prog.Emit(nop());
  prog.Run();

  EXPECT_EQ(static_cast<u8>(CPU::g_state.cop0_regs.cause.Excode.GetValue()), static_cast<u8>(CPU::Exception::IBE));
  EXPECT_EQ(CPU::g_state.cop0_regs.EPC, target);
  EXPECT_FALSE(CPU::g_state.cop0_regs.cause.BD);
  EXPECT_FALSE(CPU::g_state.cop0_regs.cause.BT);
  EXPECT_EQ(CPU::g_state.cop0_regs.TAR, 0x12345678u);
}

TEST_P(CPUMemoryExecution, Expanded16MBCodeUsesCodeCacheAfterStateLoad)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Expanded16MB, mode);
    SetWindow(0xF88);
    std::vector<u8> data(System::GetMaxSaveStateSize(false, false));
    StateWrapper save_sw(std::span<u8>(data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
    ASSERT_TRUE(Bus::DoState(save_sw));
    data.resize(save_sw.GetPosition());

    // The 2MB LUTs only cover 8MB, so loading the state must grow them.
    ResetMemory(CPURAMSize::Default, mode);
    StateWrapper load_sw(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
    ASSERT_TRUE(Bus::DoState(load_sw));
    ASSERT_EQ(g_bus.ram_size, Bus::RAM_MAX_SIZE);

    static constexpr u32 address = 0x80C10000;
    Program prog;
    prog.LoadImmediate(Reg::V0, 42);
    const u32 slot = prog.StoreResult(Reg::V0);
    prog.RunAt(address, 2);
    EXPECT_EQ(prog.Result(slot), 42u);
    if (GetParam() != CPUExecutionMode::Interpreter)
      EXPECT_TRUE(Bus::IsRAMCodePage(Bus::GetRAMCodePageIndex(address)));
    ExpectRecompiledBlock(address);
  }
}

TEST_P(CPUMemoryExecution, StateLoadOnlyInvalidatesChangedCode)
{
  static constexpr u32 changed_address = 0x80030000;
  static constexpr u32 unchanged_address = 0x80040000;
  const auto write_and_run = [](u32 address, u32 value) {
    Program prog;
    prog.LoadImmediate(Reg::V0, value);
    prog.StoreResult(Reg::V0);
    prog.RunAt(address);
    EXPECT_EQ(Program::ReadRAM(RESULTS_BASE), value);
  };
  const auto run = [](u32 address) {
    CPU::ClearICache();
    CPU::SetPC(address);
    CPU::Execute();
    return Program::ReadRAM(RESULTS_BASE);
  };
  const auto is_code_page = [](u32 address) { return Bus::IsRAMCodePage(Bus::GetRAMCodePageIndex(address)); };

  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    ResetMemory(CPURAMSize::Default, mode);
    write_and_run(unchanged_address, 1);
    write_and_run(changed_address, 2);

    std::vector<u8> data(System::GetMaxSaveStateSize(false, false));
    StateWrapper save_sw(std::span<u8>(data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
    ASSERT_TRUE(Bus::DoState(save_sw));
    data.resize(save_sw.GetPosition());

    // Both pages should have valid blocks when loading.
    write_and_run(changed_address, 3);
    EXPECT_EQ(run(unchanged_address), 1u);

    StateWrapper load_sw(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
    ASSERT_TRUE(Bus::DoState(load_sw));
    EXPECT_FALSE(is_code_page(changed_address));
    EXPECT_EQ(is_code_page(unchanged_address), GetParam() != CPUExecutionMode::Interpreter);

    EXPECT_EQ(run(changed_address), 2u);
    EXPECT_EQ(run(unchanged_address), 1u);
  }
}

TEST_P(CPUMemoryExecution, WatchpointsMatchInterpreter)
{
  // Everything visible to the debugger or a callback when a watchpoint is hit.
  struct Hit
  {
    u32 pc;
    u32 instruction_pc;
    u32 address;
    std::array<u32, 32> regs;
    std::pair<u32, u32> load_delay;

    bool operator==(const Hit&) const = default;
  };
  static std::vector<Hit> s_hits;
  static constexpr auto add_hit = [](u32 instruction_pc, u32 address) {
    const u32 load_delay_reg = static_cast<u32>(CPU::g_state.load_delay_reg);
    Hit hit = {CPU::g_state.pc, instruction_pc, address, {}, {}};
    std::copy_n(CPU::g_state.regs.r, hit.regs.size(), hit.regs.begin());
    // Load delays are only written back when the block exits.
    if (address == 0 && load_delay_reg != static_cast<u32>(CPU::Reg::count))
      hit.load_delay = std::make_pair(load_delay_reg, CPU::g_state.load_delay_value);
    s_hits.push_back(hit);
  };
  static constexpr auto callback = [](CPU::BreakpointType, VirtualMemoryAddress, VirtualMemoryAddress address) {
    add_hit(CPU::g_state.current_instruction_pc, address);
    return CPU::BreakpointCallbackAction::Continue;
  };

  // Not in the first word of the bitmap.
  static constexpr u32 TEST_ADDR = RAM_TEST_ADDR + 0x280;

  Program prog;
  u32 next_pc = PROGRAM_BASE + sizeof(u32);
  const auto emit = [&prog, &next_pc](std::initializer_list<u32> instructions) {
    for (const u32 bits : instructions)
      prog.Emit(bits);
    next_pc += static_cast<u32>(instructions.size() * sizeof(u32));
  };

  // T0 is constant to the recompiler, S0 is not.
  emit({lui(Reg::T0, static_cast<u16>(TEST_ADDR >> 16)), ori(Reg::T0, Reg::T0, static_cast<u16>(TEST_ADDR)),
        sw(Reg::T0, 0, Reg::T0), lw(Reg::S0, 0, Reg::T0), addiu(Reg::S1, Reg::R0, 0x1234), addiu(Reg::S2, Reg::R0, 3)});

  // Loop with load delays, and dirty registers and constants at each access.
  const u32 loop = next_pc;
  emit({addu(Reg::S1, Reg::S1, Reg::S2), sw(Reg::S1, 16, Reg::S0), lw(Reg::T1, 16, Reg::S0),
        addu(Reg::A0, Reg::T1, Reg::R0), addu(Reg::A1, Reg::T1, Reg::R0), lw(Reg::T1, 16, Reg::T0),
        lw(Reg::T1, 20, Reg::S0), lwl(Reg::T2, 17, Reg::S0), lwr(Reg::T2, 18, Reg::T0), addiu(Reg::T3, Reg::R0, 7),
        sb(Reg::T3, 16, Reg::T0), lbu(Reg::T4, 16, Reg::S0), lb(Reg::R0, 16, Reg::S0), lhu(Reg::T5, 16, Reg::S0),
        sh(Reg::T2, 16, Reg::S0), lh(Reg::T5, 16, Reg::T0), swl(Reg::S1, 17, Reg::S0), swr(Reg::S1, 18, Reg::T0),
        addiu(Reg::S2, Reg::S2, -1)});

  // Taken and not taken branches with an access in the delay slot, including to the base register.
  emit({bne(Reg::S2, Reg::R0, static_cast<s16>(loop - next_pc - 4)), sw(Reg::S2, 16, Reg::S0), beq(Reg::R0, Reg::R0, 8),
        lw(Reg::S0, 16, Reg::S0), nop(), nop(), addu(Reg::A2, Reg::S0, Reg::R0), addu(Reg::S0, Reg::T0, Reg::R0)});
  emit({j(next_pc + 12), sw(Reg::S1, 16, Reg::S0), nop()});
  emit({jal(next_pc + 12), lw(Reg::T6, 16, Reg::S0), nop(), addu(Reg::A3, Reg::T6, Reg::R0)});
  emit({lui(Reg::T7, static_cast<u16>(PROGRAM_BASE >> 16)),
        ori(Reg::T7, Reg::T7, static_cast<u16>(next_pc + 7 * sizeof(u32))), sw(Reg::T7, 4, Reg::S0),
        lw(Reg::T7, 4, Reg::S0), nop(), jalr(Reg::T7), lw(Reg::T6, 16, Reg::S0)});

  // Coprocessor loads and stores use the interpreter fallback, including in a delay slot.
  static constexpr auto change_op = [](u32 bits, CPU::InstructionOp op) {
    return (bits & 0x03FFFFFFu) | (static_cast<u32>(op) << 26);
  };
  emit({change_op(lw(Reg::R0, 16, Reg::S0), CPU::InstructionOp::lwc0), addiu(Reg::S3, Reg::R0, 9),
        change_op(sw(Reg::R0, 16, Reg::S0), CPU::InstructionOp::swc3), beq(Reg::R0, Reg::R0, 8),
        change_op(lw(Reg::R0, 16, Reg::T0), CPU::InstructionOp::lwc3), nop(), nop()});

  // Misaligned accesses raise an exception, the handler skips them. K1 is only set when exceptions are enabled.
  emit({beq(Reg::K1, Reg::R0, 24), nop(), addiu(Reg::S4, Reg::R0, 5), lw(Reg::T6, 21, Reg::S0),
        addiu(Reg::S4, Reg::S4, 1), sw(Reg::S4, 21, Reg::T0), lw(Reg::T1, 20, Reg::S0)});
  emit({addu(Reg::V0, Reg::T6, Reg::R0), sw(Reg::V0, 32, Reg::S0)});

  const auto run = [&prog](CPUExecutionMode mode, bool pause, bool interpret_blocks) {
    static constexpr u32 address = TEST_ADDR + 16;
    g_settings.cpu_execution_mode = mode;
    CPU::UpdateDebugDispatcherFlag();
    s_hits.clear();
    WriteCode(0x80000080, {mfc0(Reg::K0, 14), nop(), addiu(Reg::K0, Reg::K0, 4), jr(Reg::K0), rfe()});
    CPU::g_state.cop0_regs.sr.bits = 0x90000000u; // CU0 and CU3

    // Adding watchpoints has to recompile blocks which are already compiled without them.
    prog.Run();
    EXPECT_TRUE(s_hits.empty());

    // Not the segment that is being accessed, and another address which has the same index in the bitmap.
    for (const CPU::BreakpointType type : {CPU::BreakpointType::Read, CPU::BreakpointType::Write})
    {
      if (pause)
        EXPECT_TRUE(CPU::AddBreakpoint(type, address & 0x1FFFFFFFu));
      else
        EXPECT_TRUE(CPU::AddBreakpointWithCallback(type, address & 0x1FFFFFFFu, callback));
      if (pause)
        EXPECT_TRUE(CPU::AddBreakpoint(type, TEST_ADDR + 21));
      EXPECT_TRUE(CPU::AddBreakpoint(type, (TEST_ADDR + 4) ^ 0x4000u));
    }
    if (interpret_blocks)
    {
      for (u32 pc = PROGRAM_BASE; pc < PROGRAM_BASE + 64 * sizeof(u32); pc += sizeof(u32))
      {
        EXPECT_TRUE(CPU::AddBreakpointWithCallback(
          CPU::BreakpointType::Execute, pc, [](auto, u32, u32) { return CPU::BreakpointCallbackAction::Continue; }));
      }
    }

    EXPECT_EQ(CPU::g_state.using_debug_dispatcher, mode != CPUExecutionMode::Recompiler);

    std::ranges::fill(CPU::g_state.regs.r, 0);
    CPU::g_state.regs.k1 = g_settings.cpu_recompiler_memory_exceptions;
    std::memset(&g_bus.unprotected_ram[TEST_ADDR & g_bus.ram_mask], 0, 64);
    CPU::SetPC(PROGRAM_BASE);
    for (u32 i = 0; i < 100 && Program::ReadRAM(TEST_ADDR + 32) == 0; i++)
    {
      CPU::Execute();
      if (pause && Program::ReadRAM(TEST_ADDR + 32) == 0)
        add_hit(0, 0);
    }

    CPU::ClearBreakpoints(true, true);
    EXPECT_NE(Program::ReadRAM(TEST_ADDR + 32), 0u);
    EXPECT_FALSE(s_hits.empty());
    return std::exchange(s_hits, {});
  };

  for (const CPUFastmemMode fastmem_mode : FASTMEM_MODES)
  {
    for (const bool memory_exceptions : {false, true})
    {
      ResetMemory(m_old_settings.cpu_ram_size, fastmem_mode);
      g_settings.cpu_recompiler_memory_exceptions = memory_exceptions;
      for (const bool pause : {false, true})
      {
        const std::vector<Hit> expected = run(CPUExecutionMode::Interpreter, pause, false);
        for (const bool interpret_blocks : {false, true})
        {
          SCOPED_TRACE(::testing::Message() << "fastmem=" << Settings::GetCPUFastmemModeName(fastmem_mode)
                                            << " memory exceptions=" << memory_exceptions << " pause=" << pause
                                            << " interpret blocks=" << interpret_blocks);
          const std::vector<Hit> hits = run(GetParam(), pause, interpret_blocks);
          ASSERT_EQ(hits.size(), expected.size());
          for (size_t i = 0; i < hits.size(); i++)
          {
            EXPECT_TRUE(hits[i] == expected[i])
              << "hit " << i << std::hex << " pc " << hits[i].pc << " expected " << expected[i].pc << " instruction "
              << hits[i].instruction_pc << " expected " << expected[i].instruction_pc;
          }
        }
      }
    }
  }
}

TEST_P(CPUMemoryExecution, WatchpointOnDebugBreakOnlyStopsOnce)
{
  // The interpreters stop again after the next instruction.
  if (GetParam() != CPUExecutionMode::Recompiler)
    GTEST_SKIP();

  // The write handler for pcsx_debugbreak() exits before the recompiler checks whether a watchpoint was hit.
  static constexpr u32 debugbreak_addr = 0x1F802081u;
  Program prog;
  prog.Emit(lui(Reg::T0, static_cast<u16>(debugbreak_addr >> 16)));
  prog.Emit(lui(Reg::T1, static_cast<u16>(RAM_TEST_ADDR >> 16)));
  prog.Emit(sb(Reg::R0, static_cast<s16>(debugbreak_addr & 0xFFFFu), Reg::T0));
  prog.Emit(lw(Reg::T2, 0, Reg::T1));
  prog.Emit(sw(Reg::T1, 4, Reg::T1));
  prog.Run();

  ASSERT_TRUE(CPU::AddBreakpoint(CPU::BreakpointType::Write, debugbreak_addr));
  std::memset(&g_bus.unprotected_ram[RAM_TEST_ADDR & g_bus.ram_mask], 0, 8);
  CPU::SetPC(PROGRAM_BASE);
  CPU::Execute();
  EXPECT_EQ(CPU::g_state.pc, PROGRAM_BASE + 4 * sizeof(u32));
  CPU::Execute();
  EXPECT_EQ(Program::ReadRAM(RAM_TEST_ADDR + 4), RAM_TEST_ADDR & 0xFFFF0000u);
  CPU::ClearBreakpoints(true, true);
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, CPUMemoryExecution, ::testing::ValuesIn(EXECUTION_MODES),
                         GetExecutionModeTestName);

TEST_P(CPUMemoryExecution, InlineScratchpadRAMFallbackGTETiming)
{
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    if (mode == CPUFastmemMode::Disabled)
      continue;
    u64 ticks[2] = {};
    for (const bool prime_scratchpad : {false, true})
    {
      ResetMemory(CPURAMSize::Default, mode);
      g_settings.cpu_recompiler_memory_exceptions = false;
      CPU::g_state.cop0_regs.sr.CE2 = true;
      CPU::g_state.regs.r[8] = prime_scratchpad ? CPU::SCRATCHPAD_ADDR : RAM_TEST_ADDR;
      Program prog;
      for (u32 i = 0; i < 8; i++)
        prog.Emit(nop());
      for (u32 i = 0; i < 4; i++)
      {
        prog.Emit(0x4A180001u); // RTPS
        prog.Emit(lw(Reg::T2, 0, Reg::T0));
        prog.Emit(0x4849F800u); // cfc2 t1, FLAG
        prog.Emit(nop());
        prog.Emit(nop());
      }
      for (u32 i = 0; i < 8; i++)
        prog.Emit(nop());
      prog.Run();
      CPU::g_state.regs.r[8] = RAM_TEST_ADDR;
      const u64 before = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks();
      CPU::SetPC(PROGRAM_BASE);
      CPU::Execute();
      ticks[prime_scratchpad] = TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks() - before;
    }
    EXPECT_EQ(ticks[0], ticks[1]) << Settings::GetCPUFastmemModeName(mode);
  }
}

TEST_P(CPUMemoryExecution, FastmemBackpatchesLaterAccessesWithSameBase)
{
  if (GetParam() != CPUExecutionMode::Recompiler)
    GTEST_SKIP() << "Checks recompiler fastmem backpatches.";

  using CPU::CodeCache::FastmemFaultFlags;
  using CPU::CodeCache::GetFastmemFaultFlags;
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    if (mode == CPUFastmemMode::Disabled)
      continue;

    for (const u32 address : {u32(CPU::SCRATCHPAD_ADDR), 0xBF801070u}) // I_STAT
    {
      SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
      SCOPED_TRACE(address);
      ResetMemory(CPURAMSize::Default, mode);
      g_settings.cpu_recompiler_memory_exceptions = false;
      CPU::g_state.regs.r[8] = RAM_TEST_ADDR;
      CPU::g_state.regs.r[9] = RAM_TEST_ADDR;

      // Exit before the remaining accesses so only lookahead can have recorded faults for them.
      Program prog;
      prog.Emit(lw(Reg::T2, 4, Reg::T0));
      prog.Emit(sb(Reg::R0, static_cast<s16>(ADDR_EXIT), Reg::AT));
      prog.Emit(sw(Reg::T2, 0, Reg::T0));
      prog.Emit(sw(Reg::T2, 0, Reg::T1));
      prog.Emit(sw(Reg::T2, 0x1000, Reg::T0));
      prog.Emit(lw(Reg::T0, 0, Reg::T1));
      prog.Emit(lw(Reg::T2, 0, Reg::T0)); // Still uses the old base.
      prog.Emit(lw(Reg::T2, 0, Reg::T0));
      prog.Run();

      CPU::g_state.regs.r[8] = address;
      CPU::SetPC(PROGRAM_BASE);
      CPU::Execute();

      const FastmemFaultFlags expected =
        address == CPU::SCRATCHPAD_ADDR ? FastmemFaultFlags::Scratchpad : FastmemFaultFlags::Other;
      EXPECT_EQ(GetFastmemFaultFlags(PROGRAM_BASE + 4), expected);
      EXPECT_EQ(GetFastmemFaultFlags(PROGRAM_BASE + 12), expected);
      EXPECT_EQ(GetFastmemFaultFlags(PROGRAM_BASE + 16), FastmemFaultFlags::None);
      EXPECT_EQ(GetFastmemFaultFlags(PROGRAM_BASE + 20), FastmemFaultFlags::None);
      EXPECT_EQ(GetFastmemFaultFlags(PROGRAM_BASE + 28), expected);
      EXPECT_EQ(GetFastmemFaultFlags(PROGRAM_BASE + 32), FastmemFaultFlags::None);
    }
  }
}

TEST_P(CPUMemoryExecution, ScratchpadAccessesAcrossFaultAndRecompile)
{
  struct Case
  {
    u32 instruction;
    u32 expected_register;
    u32 expected_memory;
    bool read_gte = false;
  };
  static constexpr u32 INITIAL_MEMORY = 0xF28AC731u;
  static constexpr u32 INITIAL_REGISTER = 0x12345678u;
  std::vector<Case> cases = {
    {lb(Reg::T1, 1, Reg::T0), 0xFFFFFFC7u, INITIAL_MEMORY},
    {lbu(Reg::T1, 3, Reg::T0), 0xF2u, INITIAL_MEMORY},
    {lh(Reg::T1, 2, Reg::T0), 0xFFFFF28Au, INITIAL_MEMORY},
    {lhu(Reg::T1, 2, Reg::T0), 0xF28Au, INITIAL_MEMORY},
    {lw(Reg::T1, 0, Reg::T0), INITIAL_MEMORY, INITIAL_MEMORY},
    {sb(Reg::T1, 1, Reg::T0), INITIAL_REGISTER, 0xF28A7831u},
    {sh(Reg::T1, 2, Reg::T0), INITIAL_REGISTER, 0x5678C731u},
    {sw(Reg::T1, 0, Reg::T0), INITIAL_REGISTER, INITIAL_REGISTER},
    {0xC9190000u, INITIAL_MEMORY, INITIAL_MEMORY, true}, // lwc2 MAC1, (t0)
    {0xE9190000u, INITIAL_REGISTER, INITIAL_REGISTER},   // swc2 MAC1, (t0)
  };
  for (u32 offset = 0; offset < 4; offset++)
  {
    const u32 shift = offset * 8;
    cases.push_back({lwl(Reg::T1, offset, Reg::T0),
                     (INITIAL_REGISTER & (0x00FFFFFFu >> shift)) | (INITIAL_MEMORY << (24 - shift)), INITIAL_MEMORY});
    cases.push_back({lwr(Reg::T1, offset, Reg::T0),
                     (INITIAL_REGISTER & (0xFFFFFF00u << (24 - shift))) | (INITIAL_MEMORY >> shift), INITIAL_MEMORY});
    cases.push_back({swl(Reg::T1, offset, Reg::T0), INITIAL_REGISTER,
                     (INITIAL_MEMORY & (0xFFFFFF00u << shift)) | (INITIAL_REGISTER >> (24 - shift))});
    cases.push_back({swr(Reg::T1, offset, Reg::T0), INITIAL_REGISTER,
                     (INITIAL_MEMORY & (0x00FFFFFFu >> (24 - shift))) | (INITIAL_REGISTER << shift)});
  }
  for (const CPUFastmemMode mode : FASTMEM_MODES)
  {
    if (mode == CPUFastmemMode::Disabled)
      continue;
    for (const bool pgxp : {false, true})
    {
      for (const Case& c : cases)
      {
        SCOPED_TRACE(c.instruction);
        SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
        SCOPED_TRACE(pgxp);
        ResetMemory(CPURAMSize::Default, mode);
        g_settings.cpu_recompiler_memory_exceptions = false;
        g_settings.gpu_pgxp_enable = pgxp;
        if (pgxp)
          CPU::PGXP::Initialize();
        CPU::g_state.cop0_regs.sr.CE2 = true;
        Program prog;
        prog.LoadImmediate(Reg::T1, INITIAL_REGISTER);
        prog.Emit(c.instruction);
        prog.Emit(nop());
        if (c.read_gte)
        {
          prog.Emit(0x4809C800u); // mfc2 t1, MAC1
          prog.Emit(nop());
        }
        const u32 slot = prog.StoreResult(Reg::T1);
        bool first = true;
        // Compile for RAM, fault on scratchpad, recompile, then take the RAM fallback.
        for (const u32 address :
             std::array<u32, 5>{RAM_TEST_ADDR, CPU::SCRATCHPAD_ADDR, CPU::SCRATCHPAD_ADDR | 0x80000000u, RAM_TEST_ADDR,
                                CPU::SCRATCHPAD_ADDR})
        {
          SCOPED_TRACE(address);
          CPU::g_state.regs.r[8] = address;
          CPU::g_state.load_delay_reg = CPU::Reg::count;
          CPU::g_state.gte_regs.r32[25] = INITIAL_REGISTER;
          u8* mem = (address == RAM_TEST_ADDR) ? &g_bus.ram[address & g_bus.ram_mask] : CPU::g_state.scratchpad.data();
          std::memcpy(mem, &INITIAL_MEMORY, sizeof(INITIAL_MEMORY));
          if (first)
          {
            prog.Run();
            first = false;
          }
          else
          {
            CPU::SetPC(PROGRAM_BASE);
            CPU::Execute();
          }
          EXPECT_EQ(prog.Result(slot), c.expected_register);
          u32 actual;
          std::memcpy(&actual, mem, sizeof(actual));
          EXPECT_EQ(actual, c.expected_memory);
        }
        if (pgxp)
          CPU::PGXP::Shutdown();
        g_settings.gpu_pgxp_enable = false;
      }
    }
  }
}
