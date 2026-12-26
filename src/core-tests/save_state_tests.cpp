// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "cpu_test_harness.h"

#include "core/cpu_core.h"
#include "core/dma.h"
#include "core/interrupt_controller.h"
#include "core/mdec.h"
#include "core/sio.h"
#include "core/spu.h"
#include "core/timers.h"
#include "core/timing_event.h"

#include "common/xorshift_prng.h"

namespace {

using namespace CPUTestHarness;

class SaveStates : public ExecutionModeTest
{
};

} // namespace

TEST_P(SaveStates, MemoryStatesMatchFileStates)
{
  XorShift128PlusPlus rng(1);
  const auto run = [](u32 ticks) {
    for (u32 i = 0; i < ticks; i++)
    {
      CPU::AddPendingTicks(1);
      if (CPU::GetPendingTicks() >= CPU::g_state.downcount)
        TimingEvents::RunEvents();
    }
  };

  for (u32& value : CPU::g_state.regs.r)
    value = static_cast<u32>(rng.Next());
  for (u32& value : CPU::g_state.gte_regs.r32)
    value = static_cast<u32>(rng.Next());
  for (u8& value : CPU::g_state.scratchpad)
    value = static_cast<u8>(rng.Next());
  for (u32& value : CPU::g_state.icache_data)
    value = static_cast<u32>(rng.Next());
  CPU::g_state.next_load_delay_value = 0x12345678;
  CPU::g_state.gte_completion_tick = CPU::g_state.pending_ticks + 40;
  CPU::g_state.muldiv_completion_tick = CPU::g_state.pending_ticks + 30;
  const auto reset_cpu = []() {
    CPU::Reset();
    CPU::g_state.next_load_delay_value = 0;
    CPU::g_state.scratchpad.fill(0);
    CPU::g_state.icache_data.fill(0);
  };
  TestMemoryState("CPU", &CPU::DoState, &CPU::DoMemoryState, reset_cpu);
  reset_cpu();

  // DMA is disabled, so that nothing gets transferred.
  DMA::Reset();
  for (u32 offset = 0; offset < 0x70; offset += 0x10)
  {
    DMA::WriteRegister(offset + 0x00, rng.NextRange(0x200000u));
    DMA::WriteRegister(offset + 0x04, rng.NextRange(0x10000u));
    DMA::WriteRegister(offset + 0x08, 0x01000200);
  }
  DMA::WriteRegister(0x74, 0x00FF0000);
  TestMemoryState("DMA", &DMA::DoState, &DMA::DoMemoryState, &DMA::Reset);

  InterruptController::Reset();
  InterruptController::SetLineState(InterruptController::IRQ::TMR0, true);
  InterruptController::SetLineState(InterruptController::IRQ::SPU, true);
  InterruptController::WriteRegister(0x00, ~(1u << static_cast<u32>(InterruptController::IRQ::TMR0)));
  InterruptController::WriteRegister(0x04, 0x05);
  TestMemoryState("InterruptController", &InterruptController::DoState, &InterruptController::DoMemoryState,
                  &InterruptController::Reset);

  // Timer 2 uses the system clock divided by 8, and has a partial tick left over.
  Timers::Reset();
  for (u32 offset = 0; offset < 0x30; offset += 0x10)
  {
    Timers::WriteRegister(offset + 0x04, (offset == 0x20) ? 0x0258 : 0x0058);
    Timers::WriteRegister(offset + 0x08, 100 + offset);
  }
  run(1003);
  TestMemoryState("Timers", &Timers::DoState, &Timers::DoMemoryState, &Timers::Reset);

  // Set the quantization and scale tables, decode a macroblock, then stop in the middle of the next one.
  MDEC::Reset();
  MDEC::WriteRegister(0, (2u << 29) | 1);
  for (u32 i = 0; i < 32; i++)
    MDEC::WriteRegister(0, static_cast<u32>(rng.Next()));
  MDEC::WriteRegister(0, 3u << 29);
  for (u32 i = 0; i < 32; i++)
    MDEC::WriteRegister(0, static_cast<u32>(rng.Next()));
  MDEC::WriteRegister(0, (1u << 29) | (3u << 27) | 32);
  for (u32 i = 0; i < 6; i++)
    MDEC::WriteRegister(0, 0xFE000444);
  run(10000);
  for (u32 i = 0; i < 3; i++)
    MDEC::WriteRegister(0, 0x04010402);
  TestMemoryState("MDEC", &MDEC::DoState, &MDEC::DoMemoryState, &MDEC::Reset);

  // One byte is being sent, and another is in the holding register.
  SIO::Reset();
  SIO::WriteRegister(0x08, 0x4E);
  SIO::WriteRegister(0x0E, 18);
  SIO::WriteRegister(0x0A, 0x27);
  SIO::WriteRegister(0x00, 0x42);
  SIO::WriteRegister(0x00, 0x43);
  TestMemoryState("SIO", &SIO::DoState, &SIO::DoMemoryState, &SIO::Reset);

  // Fill the registers and RAM with noise, then play all voices with reverb.
  SPU::Reset();
  for (u8& value : SPU::GetWritableRAM())
    value = static_cast<u8>(rng.Next());
  for (u32 offset = 0; offset < 0x280; offset += 2)
  {
    if (offset != 0x1A8 && offset != 0x1AA && offset != 0x1AC)
      SPU::WriteRegister(offset, static_cast<u16>(rng.NextRange(0x4000u)));
  }
  SPU::WriteRegister(0x1AA, 0xC081);
  SPU::WriteRegister(0x188, 0xFFFF);
  SPU::WriteRegister(0x18A, 0x00FF);
  run(768 * 100 + 5);
  TestMemoryState("SPU", &SPU::DoState, &SPU::DoMemoryState, &SPU::Reset);

  InterruptController::Reset();
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, SaveStates, ::testing::Values(CPUExecutionMode::Interpreter),
                         GetExecutionModeTestName);
