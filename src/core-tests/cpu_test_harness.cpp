// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_test_harness.h"

#include "core/cpu_code_cache.h"
#include "core/cpu_core.h"
#include "core/cpu_core_private.h"
#include "core/dma.h"
#include "core/interrupt_controller.h"
#include "core/pad.h"
#include "core/pio.h"
#include "core/save_state_version.h"
#include "core/sio.h"
#include "core/spu.h"
#include "core/system.h"
#include "core/system_private.h"
#include "core/timers.h"
#include "core/timing_event.h"

#include "util/state_wrapper.h"

#include "common/error.h"

using namespace Mips::Encoder;

namespace CPUTestHarness {

void Program::LoadImmediate(Reg reg, u32 value)
{
  Emit(lui(reg, static_cast<u16>(value >> 16)));
  Emit(ori(reg, reg, static_cast<u16>(value)));
}

u32 Program::StoreResult(Reg reg)
{
  const u32 slot = m_num_results++;
  Emit(lui(Reg::T9, static_cast<u16>(RESULTS_BASE >> 16)));
  Emit(sw(reg, static_cast<s16>(slot * sizeof(u32)), Reg::T9));
  return slot;
}

void Program::Run(u32 runs)
{
  RunAt(PROGRAM_BASE, runs);
}

void Program::RunAt(u32 address, u32 runs)
{
  std::vector<u32> code;
  code.push_back(lui(Reg::AT, static_cast<u16>(ADDR_EXIT >> 16)));
  code.insert(code.end(), m_code.begin(), m_code.end());
  code.push_back(sb(Reg::R0, static_cast<s16>(ADDR_EXIT & 0xFFFFu), Reg::AT));
  // Manual protection does not split blocks at page boundaries. End the block even though the store exits execution.
  code.push_back(j(address + static_cast<u32>((code.size() - 1) * sizeof(u32))));
  code.push_back(nop());

  DeactivateCRTCEvent();

  // Get rid of the previous program, this also makes the pages it was in writable again.
  CPU::CodeCache::InvalidateAllRAMBlocks();
  std::memcpy(&g_bus.ram[address & g_bus.ram_mask], code.data(), code.size() * sizeof(u32));
  CPU::ClearICache();
  for (u32 i = 0; i < runs; i++)
  {
    CPU::SetPC(address);
    CPU::Execute();
  }
}

void DeactivateCRTCEvent()
{
  for (TimingEvent** event = TimingEvents::GetHeadEventPtr(); *event;)
  {
    if (std::strcmp((*event)->GetName(), "GPU CRTC Tick") == 0)
      (*event)->Deactivate();
    else
      event = &(*event)->next;
  }
}

void ExecutionModeTest::SetUpTestSuite()
{
  g_settings.cpu_execution_mode = CPUExecutionMode::Interpreter;
  g_settings.pcsx_expansion_region_enable = true;
  g_settings.audio_backend = AudioBackend::Null;

  Error error;
  ASSERT_TRUE(CPU::CodeCache::ProcessStartup(&error)) << error.GetDescription();
  ASSERT_TRUE(Bus::AllocateMemory(false, &error)) << error.GetDescription();
  Bus::Initialize();
  ASSERT_TRUE(CPU::CodeCache::Initialize(&error)) << error.GetDescription();
  CPU::Initialize();
  TimingEvents::Initialize();
  // EXP1 code reads go to the PIO device.
  ASSERT_TRUE(PIO::Initialize(&error)) << error.GetDescription();
  System::UpdateOverclock(g_settings.cpu_overclock_numerator, g_settings.cpu_overclock_denominator,
                          g_settings.cpu_overclock_active);
  Bus::Reset();

  // Otherwise the interpreter stays on the debug dispatcher waiting for the entry point.
  System::SetGameStarted();
  CPU::Reset();

  InterruptController::Reset();
  Timers::Initialize();
  DMA::Initialize();
  SPU::Initialize();
  SPU::SetAudioOutputMuted(true);
  Pad::Initialize();
  SIO::Initialize();

  // The CPU needs something to count down to.
  s_event = std::make_unique<TimingEvent>("Test Event", 1000000, 1000000, [](void*, TickCount) {}, nullptr);
  s_event->Activate();
}

void ExecutionModeTest::TearDownTestSuite()
{
  if (!s_event)
    return;

  s_event->Deactivate();
  s_event.reset();
  SIO::Shutdown();
  Pad::Shutdown();
  SPU::Shutdown();
  SPU::SetAudioOutputMuted(false);
  DMA::Shutdown();
  Timers::Shutdown();
  while (TimingEvent* event = *TimingEvents::GetHeadEventPtr())
    event->Deactivate();
  PIO::Shutdown();
  CPU::CodeCache::Shutdown();
  CPU::Shutdown();
  Bus::Shutdown();
  Bus::ReleaseMemory();
  CPU::CodeCache::ProcessShutdown();
}

} // namespace CPUTestHarness

void CPUTestHarness::ResetMemory(CPURAMSize ram_size, CPUFastmemMode fastmem_mode)
{
  CPU::CodeCache::Shutdown();
  CPU::Shutdown();
  Bus::Shutdown();
  g_settings.cpu_ram_size = ram_size;
  g_settings.cpu_fastmem_mode = fastmem_mode;
  Bus::Initialize();
  Error error;
  ASSERT_TRUE(CPU::CodeCache::Initialize(&error)) << error.GetDescription();
  CPU::Initialize();
  Bus::Reset();
  CPU::Reset();
  // Dispatcher functions depend on the fastmem mode, so regenerate them after applying the configuration.
  CPU::CodeCache::Reset();
}

void CPUTestHarness::TestMemoryState(const char* name, const std::function<bool(StateWrapper&)>& do_state,
                                     const std::function<bool(StateWrapper&)>& do_memory_state,
                                     const std::function<void()>& reset)
{
  SCOPED_TRACE(name);
  const auto save = [](const std::function<bool(StateWrapper&)>& func) {
    std::vector<u8> data(4 * 1024 * 1024);
    StateWrapper sw(std::span<u8>(data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
    EXPECT_TRUE(func(sw));
    data.resize(sw.GetPosition());
    return data;
  };

  const std::vector<u8> file_state = save(do_state);
  const std::vector<u8> memory_state = save(do_memory_state);
  reset();
  EXPECT_FALSE(save(do_state) == file_state);

  StateWrapper sw(std::span<const u8>(memory_state), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
  EXPECT_TRUE(do_memory_state(sw));
  EXPECT_EQ(sw.GetPosition(), memory_state.size());
  EXPECT_TRUE(save(do_state) == file_state);
}
