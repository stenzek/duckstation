// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "common-tests/temp_file.h"
#include "cpu_test_harness.h"

#include "core/cpu_code_cache.h"
#include "core/cpu_core.h"
#include "core/dma.h"
#include "core/interrupt_controller.h"
#include "core/mdec.h"
#include "core/pio.h"
#include "core/save_state_version.h"
#include "core/sio.h"
#include "core/spu.h"
#include "core/timers.h"
#include "core/timing_event.h"

#include "util/state_wrapper.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/xorshift_prng.h"

namespace {

using namespace CPUTestHarness;
using namespace Mips::Encoder;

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

// Cartridge code isn't tracked by the code cache, so it has to be recompiled when loading a state changes it.
TEST_P(SaveStates, CartridgeCodeIsRestored)
{
  const auto get_code = [](s16 value) {
    std::vector<u8> code(256); // One flash sector.
    const u32 insts[] = {addiu(Reg::V0, Reg::R0, value), jr(Reg::RA), nop()};
    std::memcpy(code.data(), insts, sizeof(insts));
    return code;
  };
  const auto write = [](u32 offset, const std::vector<u8>& data) {
    for (u32 i = 0; i < data.size(); i++)
      g_pio_device->WriteHandler(offset + i, data[i]);
  };
  const auto run = [](u32 pc) {
    Program prog;
    prog.LoadImmediate(Reg::T0, pc);
    prog.Emit(jalr(Reg::T0));
    prog.Emit(nop());
    const u32 slot = prog.StoreResult(Reg::V0);
    prog.Run();
    return prog.Result(slot);
  };

  // The upper bank is at 256KB.
  std::vector<u8> image_data = get_code(1);
  image_data.resize(256 * 1024);
  const std::vector<u8> upper_code = get_code(3);
  image_data.insert(image_data.end(), upper_code.begin(), upper_code.end());
  TempFile image("pio_flash");
  Error error;
  ASSERT_TRUE(FileSystem::WriteBinaryFile(image.GetPath().c_str(), image_data, &error)) << error.GetDescription();

  const Settings old_settings = g_settings;
  std::unique_ptr<PIO::Device> old_device = std::move(g_pio_device);
  g_settings.pio_device_type = PIODeviceType::XplorerCart;
  g_settings.pio_flash_image_path = image.GetPath();
  g_settings.pio_flash_write_enable = false;
  ASSERT_TRUE(PIO::Initialize(&error)) << error.GetDescription();
  CPU::CodeCache::Reset();

  // SRAM is mapped in the upper bank.
  g_pio_device->WriteHandler(0x60001, 0x10);
  write(0x40000, get_code(2));
  std::vector<u8> state(PIO::GetMaxStateSize());
  StateWrapper write_sw(std::span<u8>(state), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
  ASSERT_TRUE(PIO::DoState(write_sw));

  // Replace the code in flash, SRAM, and then only the mapping.
  for (u32 i = 0; i < 3; i++)
  {
    SCOPED_TRACE(i);
    if (i == 0)
    {
      g_pio_device->WriteHandler(0x5555, 0xAA);
      g_pio_device->WriteHandler(0x2AAA, 0x55);
      g_pio_device->WriteHandler(0x5555, 0xA0);
      write(0, get_code(3));
    }
    else if (i == 1)
    {
      write(0x40000, get_code(3));
    }
    else
    {
      g_pio_device->WriteHandler(0x60001, 0x00);
    }

    CPU::CodeCache::Reset();
    EXPECT_EQ(run((i == 0) ? 0x9F000000 : 0x9F040000), 3u);

    StateWrapper read_sw(std::span<const u8>(state), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
    ASSERT_TRUE(PIO::DoState(read_sw));
    EXPECT_EQ(run(0x9F000000), 1u);
    EXPECT_EQ(run(0x9F040000), 2u);
  }

  PIO::Shutdown();
  g_pio_device = std::move(old_device);
  g_settings = old_settings;
  CPU::CodeCache::Reset();
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, SaveStates, ::testing::ValuesIn(EXECUTION_MODES), GetExecutionModeTestName);
