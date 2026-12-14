// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_test_harness.h"

#include "core/dma.h"
#include "core/mdec.h"
#include "core/spu.h"

namespace {

using namespace CPUTestHarness;
using namespace Mips::Encoder;

class DMAExecution : public ExecutionModeTest
{
};

} // namespace

TEST_P(DMAExecution, ChoppedManualDMARunsWhileGPUTransferIsSliced)
{
  const Settings old_settings = g_settings;
  g_settings.dma_max_slice_cycles = 32;
  g_settings.dma_halt_cycles = 16;
  DMA::Reset();

  // An empty GPU linked list that loops back to itself keeps exhausting its DMA slice without sending GPU commands.
  const u32 node_address = RAM_TEST_ADDR & g_bus.ram_mask;
  std::memcpy(&g_bus.ram[node_address], &node_address, sizeof(node_address));
  DMA::WriteRegister(0x70, 0);
  DMA::WriteRegister(0x20, node_address);
  DMA::WriteRegister(0x28, 0x01000401);
  DMA::SetRequest(DMA::Channel::GPU, true);
  DMA::SetRequest(DMA::Channel::SPU, true);
  DMA::WriteRegister(0x70, 0x00080800);

  // A chopped manual transfer is delayed by halting DMA. When the halt ends, the GPU runs first and halts again, which
  // must not keep the manual transfer waiting until the linked list ends (CDROM reads in Tondemo Crisis).
  DMA::WriteRegister(0x40, node_address + 0x1000);
  DMA::WriteRegister(0x44, 16);
  DMA::WriteRegister(0x48, 0x01100101);
  EXPECT_NE(DMA::ReadRegister(0x48) & (1u << 24), 0u);

  Program prog;
  prog.LoadImmediate(Reg::T0, 128);
  prog.Emit(addiu(Reg::T0, Reg::T0, -1));
  prog.Emit(bne(Reg::T0, Reg::R0, -8));
  prog.Emit(nop());
  prog.Run();

  EXPECT_NE(DMA::ReadRegister(0x28) & (1u << 24), 0u);
  EXPECT_EQ(DMA::ReadRegister(0x48) & (1u << 24), 0u);

  DMA::Reset();
  SPU::Reset();
  g_settings = old_settings;
}

TEST_P(DMAExecution, SPURequestDMARunsWhileGPUTransferIsSliced)
{
  const Settings old_settings = g_settings;
  g_settings.dma_max_slice_cycles = 32;
  g_settings.dma_halt_cycles = 16;
  DMA::Reset();
  SPU::Reset();

  // Keep the GPU channel busy with an empty linked list which loops back to itself.
  const u32 node_address = RAM_TEST_ADDR & g_bus.ram_mask;
  std::memcpy(&g_bus.ram[node_address], &node_address, sizeof(node_address));
  DMA::WriteRegister(0x70, 0);
  DMA::WriteRegister(0x20, node_address);
  DMA::WriteRegister(0x28, 0x01000401);
  DMA::SetRequest(DMA::Channel::GPU, true);
  DMA::WriteRegister(0x70, 0x00080800);
  DMA::WriteRegister(0x74, 0x00900000);

  // The first block fills the SPU FIFO immediately. Subsequent blocks must be allowed to run when the FIFO drains,
  // even though the GPU keeps exhausting its slice. Otherwise the game's sound transfer wait never completes.
  SPU::WriteRegister(0x1F801DAA - 0x1F801C00, 0xC020);
  DMA::WriteRegister(0x40, node_address + 0x1000);
  DMA::WriteRegister(0x44, 0x00040010);
  DMA::WriteRegister(0x48, 0x01000201);
  EXPECT_NE(DMA::ReadRegister(0x48) & (1u << 24), 0u);
  EXPECT_EQ(DMA::ReadRegister(0x44) >> 16, 3u);

  Program prog;
  prog.LoadImmediate(Reg::T0, 4096);
  prog.Emit(addiu(Reg::T0, Reg::T0, -1));
  prog.Emit(bne(Reg::T0, Reg::R0, -8));
  prog.Emit(nop());
  prog.Run();

  EXPECT_NE(DMA::ReadRegister(0x28) & (1u << 24), 0u);
  EXPECT_EQ(DMA::ReadRegister(0x48) & (1u << 24), 0u);
  EXPECT_EQ(DMA::ReadRegister(0x44) >> 16, 0u);
  EXPECT_NE(DMA::ReadRegister(0x74) & (1u << 28), 0u);

  DMA::Reset();
  SPU::Reset();
  g_settings = old_settings;
}

TEST_P(DMAExecution, MDECMonoOutputFillsWholeDMABlocks)
{
  // Mono blocks are 8 or 16 words, the DMA has to wait until there are enough of them for its 32 word blocks.
  static constexpr u32 NUM_DMA_BLOCKS = 4;
  static constexpr u32 NUM_WORDS = NUM_DMA_BLOCKS * 32;

  for (const u32 depth : {0u, 1u})
  {
    SCOPED_TRACE(testing::Message() << "depth=" << depth);
    DMA::Reset();
    MDEC::Reset();
    MDEC::WriteRegister(4, 1u << 29);

    // A zero scale table makes every pixel mid-grey.
    MDEC::WriteRegister(0, 3u << 29);
    for (u32 i = 0; i < 32; i++)
      MDEC::WriteRegister(0, 0);

    const u32 address = RAM_TEST_ADDR & g_bus.ram_mask;
    std::memset(&g_bus.ram[address], 0, NUM_WORDS * sizeof(u32));
    DMA::WriteRegister(0x70, 0x00000080);
    DMA::WriteRegister(0x10, address);
    DMA::WriteRegister(0x14, (NUM_DMA_BLOCKS << 16) | 32);
    DMA::WriteRegister(0x18, 0x01000200);

    const u32 num_blocks = NUM_WORDS / ((depth == 0) ? 8 : 16);
    MDEC::WriteRegister(0, (1u << 29) | (depth << 27) | num_blocks);
    for (u32 i = 0; i < num_blocks; i++)
      MDEC::WriteRegister(0, 0xFE000400u);

    Program prog;
    prog.LoadImmediate(Reg::T0, 16384);
    prog.Emit(addiu(Reg::T0, Reg::T0, -1));
    prog.Emit(bne(Reg::T0, Reg::R0, -8));
    prog.Emit(nop());
    prog.Run();

    // The command is also complete, i.e. no output was skipped.
    EXPECT_EQ(DMA::ReadRegister(0x18) & (1u << 24), 0u);
    EXPECT_EQ(MDEC::ReadRegister(4) & (1u << 29), 0u);
    for (u32 i = 0; i < NUM_WORDS; i++)
      ASSERT_EQ(Program::ReadRAM(address + i * sizeof(u32)), (depth == 0) ? 0x88888888u : 0x80808080u) << "word " << i;
  }

  MDEC::Reset();
  DMA::Reset();
}

INSTANTIATE_TEST_SUITE_P(ExecutionModes, DMAExecution, ::testing::ValuesIn(EXECUTION_MODES), GetExecutionModeTestName);
