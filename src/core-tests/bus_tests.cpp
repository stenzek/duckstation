// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_test_harness.h"

#include "core/cpu_code_cache.h"
#include "core/cpu_core_private.h"
#include "core/save_state_version.h"
#include "core/system.h"

#include "util/state_wrapper.h"

#include "common/error.h"

#include <array>

namespace {

struct BusMemory : public testing::Test
{
protected:
  void SetUp() override
  {
    m_old_settings = g_settings;
    g_settings = Settings{};
    g_settings.cpu_execution_mode = CPUExecutionMode::Interpreter;
    g_settings.cpu_fastmem_mode = CPUFastmemMode::Disabled;

    Error error;
    ASSERT_TRUE(CPU::CodeCache::ProcessStartup(&error)) << error.GetDescription();
    ASSERT_TRUE(Bus::AllocateMemory(false, &error)) << error.GetDescription();
    Bus::Initialize();
    CPU::CodeCache::Initialize();
    CPU::Initialize();
    Bus::Reset();
    CPU::Reset();
  }

  void TearDown() override
  {
    CPU::CodeCache::Shutdown();
    CPU::Shutdown();
    Bus::Shutdown();
    Bus::ReleaseMemory();
    CPU::CodeCache::ProcessShutdown();
    g_settings = m_old_settings;
  }

  static void SetWindow(u32 value)
  {
    // Use KSEG1 so the register remains accessible with cache isolation enabled.
    CPU::GetMemoryWriteHandler(0xBF801060, MemoryAccessSize::Word)(0xBF801060, value);
  }

  static u32 ReadWord(u32 address) { return CPU::GetMemoryReadHandler(address, MemoryAccessSize::Word)(address); }

  static void WriteWord(u32 address, u32 value)
  {
    CPU::GetMemoryWriteHandler(address, MemoryAccessSize::Word)(address, value);
  }

  static u32 Read(u32 address, MemoryAccessSize size) { return CPU::GetMemoryReadHandler(address, size)(address); }

  static void Write(u32 address, MemoryAccessSize size, u32 value)
  {
    CPU::GetMemoryWriteHandler(address, size)(address, value);
  }

  // BCC values from the hardware tests: running, TAG, TAG with DS clear, DS clear, IS1 clear.
  static constexpr u32 BCC_DEFAULT = 0x0001E988u;
  static constexpr u32 BCC_TAG_DS = 0x0001E98Cu;
  static constexpr u32 BCC_TAG = 0x0001E90Cu;
  static constexpr u32 BCC_NODS = 0x0001E908u;
  static constexpr u32 BCC_NOIS1 = 0x0001E188u;

  static void Isolate(u32 bcc)
  {
    CPU::g_state.cache_control.bits = bcc;
    CPU::g_state.cop0_regs.sr.Isc = true;
    CPU::UpdateMemoryPointers();
  }

  static bool SaveBus(std::vector<u8>* data)
  {
    data->resize(g_bus.ram_size + 64 * 1024);
    StateWrapper sw(std::span<u8>(*data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
    const bool result = Bus::DoState(sw);
    data->resize(sw.GetPosition());
    return result;
  }

  Settings m_old_settings;
};

} // namespace

TEST_F(BusMemory, DRAMWindowsMapRAMAndRejectUnmappedAccesses)
{
  // DRAM_CTRL bits 8..11, from the bank sizes in the hardware reference. Include asymmetric banks.
  static constexpr std::array<u32, 16> window_sizes_mb = {1, 1, 4, 4, 2, 5, 5, 8, 2, 2, 8, 8, 4, 10, 10, 16};
  for (const CPUFastmemMode mode : CPUTestHarness::FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    for (const CPURAMSize size :
         {CPURAMSize::Default, CPURAMSize::Expanded4MB, CPURAMSize::Expanded8MB, CPURAMSize::Expanded16MB})
    {
      SCOPED_TRACE(Settings::GetCPURAMSizeName(size));
      CPUTestHarness::ResetMemory(size, mode);
      for (u32 window = 0; window < window_sizes_mb.size(); window++)
      {
        SCOPED_TRACE(window);
        SetWindow((window << 8) | 0x88);
        const u32 mapped_size = window_sizes_mb[window] * 1048576;
        ASSERT_EQ(g_bus.ram_mapped_size, mapped_size);

        for (const u32 segment : {0u, 0x80000000u, 0xA0000000u})
        {
          SCOPED_TRACE(segment);
          for (u32 offset = 0; offset < mapped_size; offset += 1048576)
          {
            const u32 address = segment | (offset + 0x20000);
            SCOPED_TRACE(address);
            const u32 value = 0x12340000 | (offset / 1048576);
            CPU::g_state.bus_error = false;
            WriteWord(address, value);
            EXPECT_FALSE(CPU::g_state.bus_error);
            EXPECT_EQ(ReadWord(address), value);
            EXPECT_FALSE(CPU::g_state.bus_error);
            EXPECT_EQ(CPUTestHarness::Program::ReadRAM(address), value);
          }

          // Check the last mapped word and both kinds of access immediately outside the window.
          WriteWord(segment | (mapped_size - sizeof(u32)), 0xABCDEF01);
          EXPECT_EQ(ReadWord(segment | (mapped_size - sizeof(u32))), 0xABCDEF01u);
          CPU::g_state.bus_error = false;
          ReadWord(segment | mapped_size);
          EXPECT_TRUE(CPU::g_state.bus_error);
          CPU::g_state.bus_error = false;
          WriteWord(segment | mapped_size, 0);
          EXPECT_TRUE(CPU::g_state.bus_error);
          CPU::g_state.bus_error = false;
        }
      }
    }
  }
}

TEST_F(BusMemory, CacheIsolationPreservesKSEG1RAMWindow)
{
  for (const CPUFastmemMode mode : CPUTestHarness::FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    for (const CPURAMSize size :
         {CPURAMSize::Default, CPURAMSize::Expanded4MB, CPURAMSize::Expanded8MB, CPURAMSize::Expanded16MB})
    {
      SCOPED_TRACE(Settings::GetCPURAMSizeName(size));
      CPUTestHarness::ResetMemory(size, mode);
      CPU::g_state.cop0_regs.sr.Isc = true;
      CPU::UpdateMemoryPointers();
      for (u32 window = 0; window < 16; window++)
      {
        SCOPED_TRACE(window);
        SetWindow((window << 8) | 0x88);
        CPU::g_state.bus_error = false;
        WriteWord(0xA0020000, 0x12345678);
        EXPECT_EQ(ReadWord(0xA0020000), 0x12345678u);
        EXPECT_FALSE(CPU::g_state.bus_error);
        ReadWord(0xA0000000 | g_bus.ram_mapped_size);
        EXPECT_TRUE(CPU::g_state.bus_error);
        CPU::g_state.bus_error = false;
      }
      CPU::g_state.cop0_regs.sr.Isc = false;
      CPU::UpdateMemoryPointers();
    }
  }
}

TEST_F(BusMemory, CacheIsolatedLUTFastmemBaseIsWithinLUT)
{
  CPUTestHarness::ResetMemory(CPURAMSize::Default, CPUFastmemMode::LUT);
  u8** const lut = static_cast<u8**>(Bus::GetFastmemBase(false));
  u8** const isc_lut = static_cast<u8**>(Bus::GetFastmemBase(true));
  ASSERT_EQ(isc_lut, lut + Bus::FASTMEM_LUT_SIZE);

  // Nothing is directly mapped with the cache isolated, accesses have to fault and go through the handlers.
  for (const u32 address : {0x00100000u, 0x80100000u, 0xA0100000u})
  {
    SCOPED_TRACE(address);
    const u32 index = address >> Bus::FASTMEM_LUT_PAGE_SHIFT;
    EXPECT_EQ(lut[index] + address, g_bus.ram + (address & g_bus.ram_mask));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(isc_lut[index]) + address, 0u);
  }
}

TEST_F(BusMemory, CacheIsolatedTagModeAccessesTagOnly)
{
  // Line 0, word 0.
  constexpr u32 addr = 0x80014000u;
  Isolate(BCC_NODS);
  WriteWord(addr, 0xC0DE0000u);

  // Valid bits come from the data, the address from the store, and the code word is untouched.
  for (const u32 bcc : {BCC_TAG, BCC_TAG_DS})
  {
    SCOPED_TRACE(bcc);
    Isolate(bcc);
    Write(addr + 2, MemoryAccessSize::HalfWord, 0xAABBCC05u);
    EXPECT_EQ(CPU::g_state.icache_tags[0], addr | 0xAu);
    EXPECT_EQ(CPU::g_state.icache_data[0], 0xC0DE0000u);
    EXPECT_EQ(ReadWord(addr), 0x15u);
    EXPECT_EQ(ReadWord(addr + 0xC), 0x15u);
    EXPECT_EQ(ReadWord(0x00024000u), 0x05u);
  }

  // A scratchpad address matches only with the data cache enabled.
  Isolate(BCC_TAG);
  EXPECT_EQ(ReadWord(0x1F800000u), 0x05u);
  Isolate(BCC_TAG_DS);
  EXPECT_EQ(ReadWord(0x1F800000u), 0x15u);
  EXPECT_EQ(ReadWord(0x9F800000u), 0x15u);

  // Invalidating the line, as the BIOS does.
  Isolate(BCC_TAG);
  WriteWord(0, 0);
  EXPECT_EQ(CPU::g_state.icache_tags[0], CPU::ICACHE_INVALID_BITS);
  EXPECT_EQ(ReadWord(addr), 0u);
}

TEST_F(BusMemory, CacheIsolatedCodeStoresWriteWholeRegister)
{
  CPU::g_state.icache_tags[0] = 0x80014000u;
  for (const u32 bcc : {BCC_DEFAULT, BCC_NODS})
  {
    SCOPED_TRACE(bcc);
    Isolate(bcc);
    Write(0x80014001u, MemoryAccessSize::Byte, 0xAABBCC05u);
    EXPECT_EQ(CPU::g_state.icache_data[0], 0xAABBCC05u);
    Write(0x00014006u, MemoryAccessSize::HalfWord, 0x11223344u);
    EXPECT_EQ(CPU::g_state.icache_data[1], 0x11223344u);
    EXPECT_EQ(CPU::g_state.icache_tags[0], 0x80014000u);
    EXPECT_EQ(Truncate8(Read(0x80014001u, MemoryAccessSize::Byte)), 0xCCu);
    EXPECT_EQ(Truncate16(Read(0x80014006u, MemoryAccessSize::HalfWord)), 0x1122u);
    EXPECT_EQ(Read(0x80014004u, MemoryAccessSize::Word), 0x11223344u);
  }

  // With IS1 clear, nothing in the i-cache changes.
  Isolate(BCC_NOIS1);
  WriteWord(0x80014000u, 0x12345678u);
  Isolate(BCC_TAG & ~0x800u);
  WriteWord(0x80014000u, 0x12345678u);
  EXPECT_EQ(CPU::g_state.icache_data[0], 0xAABBCC05u);
  EXPECT_EQ(CPU::g_state.icache_tags[0], 0x80014000u);
}

TEST_F(BusMemory, CacheIsolatedScratchpadStores)
{
  std::memset(CPU::g_state.scratchpad.data(), 0x5A, CPU::g_state.scratchpad.size());

  // With the data cache enabled, the store also writes the scratchpad, but loads only read the code word.
  Isolate(BCC_DEFAULT);
  Write(0x1F800002u, MemoryAccessSize::HalfWord, 0x11223344u);
  EXPECT_EQ(CPU::g_state.icache_data[0], 0x11223344u);
  u32 spad;
  std::memcpy(&spad, &CPU::g_state.scratchpad[0], sizeof(spad));
  EXPECT_EQ(spad, 0x11223344u);
  CPU::g_state.icache_data[0] = 0xC0DE0000u;
  EXPECT_EQ(ReadWord(0x1F800000u), 0xC0DE0000u);

  // Otherwise only the code word, or tag, is written.
  Isolate(BCC_NODS);
  WriteWord(0x9F800004u, 0xAABBCC05u);
  EXPECT_EQ(CPU::g_state.icache_data[1], 0xAABBCC05u);
  Isolate(BCC_TAG_DS);
  WriteWord(0x1F800008u, 0xAABBCC05u);
  EXPECT_EQ(CPU::g_state.icache_tags[0], 0x1F800000u | 0xAu);
  std::memcpy(&spad, &CPU::g_state.scratchpad[4], sizeof(spad));
  EXPECT_EQ(spad, 0x5A5A5A5Au);
  std::memcpy(&spad, &CPU::g_state.scratchpad[8], sizeof(spad));
  EXPECT_EQ(spad, 0x5A5A5A5Au);
}

TEST_F(BusMemory, CacheIsolatedAccessesNeverBusError)
{
  // I/O gap, past the scratchpad, KUSEG above 512MB, KSEG2, past the RAM window, EXP1 and the cache control page.
  static constexpr std::array<u32, 7> addresses = {0x1F801404u, 0x1F800414u, 0x20000428u, 0xC000043Cu,
                                                   0x00800440u, 0x1F000454u, 0xFFFE0130u};
  Isolate(BCC_DEFAULT);
  for (const u32 address : addresses)
  {
    SCOPED_TRACE(address);
    CPU::g_state.bus_error = false;
    WriteWord(address, address);
    EXPECT_EQ(CPU::g_state.icache_data[(address & 0xFFCu) / 4], address);
    EXPECT_EQ(ReadWord(address), address);
    EXPECT_FALSE(CPU::g_state.bus_error);
  }
  EXPECT_EQ(CPU::g_state.cache_control.bits, BCC_DEFAULT);
}

TEST_F(BusMemory, MemoryRegionsRecognizeRAMMirrors)
{
  for (const CPURAMSize size : {CPURAMSize::Default, CPURAMSize::Expanded4MB, CPURAMSize::Expanded8MB})
  {
    SCOPED_TRACE(Settings::GetCPURAMSizeName(size));
    CPUTestHarness::ResetMemory(size, CPUFastmemMode::Disabled);
    for (u32 address = 0x10000; address < g_bus.ram_mapped_size; address += 0x200000)
    {
      SCOPED_TRACE(address);
      EXPECT_TRUE(Bus::GetMemoryRegionForAddress(address).has_value());
    }
  }
}

TEST_F(BusMemory, SearchMemoryFromRAMMirror)
{
  static constexpr std::array<u8, 4> pattern = {0x8A, 0xE3, 0x5F, 0xC2};
  static constexpr std::array<u8, 16> absent_pattern = {0x8A, 0xE3, 0x5F, 0xC2, 0x77, 0x91, 0x43, 0xB6,
                                                        0xEF, 0x12, 0x39, 0xA5, 0xDC, 0x68, 0x04, 0xF1};
  WriteWord(0x1000, 0xC25FE38A);

  // Mirrors search from the unmirrored address, and must not read past the end of RAM.
  EXPECT_EQ(Bus::SearchMemory(0x600000, pattern.data(), nullptr, static_cast<u32>(pattern.size())), 0x1000u);
  EXPECT_FALSE(Bus::SearchMemory(0x601004, absent_pattern.data(), nullptr, static_cast<u32>(absent_pattern.size()))
                 .has_value());
}

TEST_F(BusMemory, StateRestoresInstalledRAMAndWindowIndependentlyOfSettings)
{
  // This covers Bus serialization. System's file-save buffer allocation additionally requires a running VM.
  for (const CPUFastmemMode mode : CPUTestHarness::FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    for (const CPURAMSize size :
         {CPURAMSize::Default, CPURAMSize::Expanded4MB, CPURAMSize::Expanded8MB, CPURAMSize::Expanded16MB})
    {
      SCOPED_TRACE(Settings::GetCPURAMSizeName(size));
      CPUTestHarness::ResetMemory(size, mode);
      SetWindow(0xF88);
      const u32 ram_size = g_bus.ram_size;
      WriteWord(0x10000, 0x11223344);
      WriteWord(ram_size - sizeof(u32), 0x55667788);
      std::vector<u8> data;
      ASSERT_TRUE(SaveBus(&data));

      CPUTestHarness::ResetMemory(CPURAMSize::Default, mode);
      StateWrapper sw(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
      ASSERT_TRUE(Bus::DoState(sw));
      EXPECT_EQ(sw.GetPosition(), data.size());
      EXPECT_EQ(g_settings.cpu_ram_size, CPURAMSize::Default);
      EXPECT_EQ(g_bus.ram_size, ram_size);
      EXPECT_EQ(g_bus.ram_mask, ram_size - 1);
      EXPECT_EQ(g_bus.ram_mapped_size, 16u * 1048576);
      EXPECT_EQ(ReadWord(0x10000), 0x11223344u);
      EXPECT_EQ(ReadWord(ram_size - sizeof(u32)), 0x55667788u);

      // A subsequent Bus serialization must use the loaded machine size, which may differ from the setting.
      std::vector<u8> saved_again;
      ASSERT_TRUE(SaveBus(&saved_again));
      EXPECT_EQ(saved_again, data);
    }
  }
}

TEST_F(BusMemory, COP0ExecutionBreakpointRangeFollowsInstalledRAM)
{
  // The interpreter always uses the debug dispatcher before the game starts.
  g_settings.cpu_execution_mode = CPUExecutionMode::CachedInterpreter;
  const auto uses_debug_dispatcher_for_breakpoint = [](u32 bpc) {
    CPU::g_state.cop0_regs.BPC = bpc;
    CPU::g_state.cop0_regs.BPCM = 0xFFFFFFFFu;
    CPU::g_state.cop0_regs.dcic.debug_enable = true;
    CPU::g_state.cop0_regs.dcic.trap_enable = true;
    CPU::g_state.cop0_regs.dcic.kernel_debug_enable = true;
    CPU::g_state.cop0_regs.dcic.execution_breakpoint_enable = true;
    CPU::UpdateDebugDispatcherFlag();
    return CPU::g_state.using_debug_dispatcher;
  };

  // 2MB RAM keeps the original 8MB range.
  CPUTestHarness::ResetMemory(CPURAMSize::Default, CPUFastmemMode::Disabled);
  EXPECT_TRUE(uses_debug_dispatcher_for_breakpoint(0x80010000));
  EXPECT_FALSE(uses_debug_dispatcher_for_breakpoint(0x80800000));

  // Keep non-code addresses filtered rather than forcing normal execution into the debug interpreter.
  for (const u32 bpc : {0x81000000u, 0xBF800000u, 0xBF801000u})
    EXPECT_FALSE(uses_debug_dispatcher_for_breakpoint(bpc)) << std::hex << bpc;
#if 0 // EXP1 check is disabled in IsCop0ExecutionBreakpointUnmasked().
  EXPECT_TRUE(uses_debug_dispatcher_for_breakpoint(0xBF000000u));
#endif

  // Loading expanded RAM from a state must update the flag, since CPU state is restored first.
  CPUTestHarness::ResetMemory(CPURAMSize::Expanded16MB, CPUFastmemMode::Disabled);
  std::vector<u8> data;
  ASSERT_TRUE(SaveBus(&data));
  CPUTestHarness::ResetMemory(CPURAMSize::Default, CPUFastmemMode::Disabled);
  ASSERT_FALSE(uses_debug_dispatcher_for_breakpoint(0x80800000));
  StateWrapper sw(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
  ASSERT_TRUE(Bus::DoState(sw));
  EXPECT_TRUE(CPU::g_state.using_debug_dispatcher);
}

TEST_F(BusMemory, ForceFullRAMMapping)
{
  static constexpr u32 one_mb = 1048576;
  for (const CPUFastmemMode mode : CPUTestHarness::FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));

    // The retail BIOS window only covers 8MB of 16MB.
    CPUTestHarness::ResetMemory(CPURAMSize::Expanded16MB, mode);
    ASSERT_EQ(g_bus.ram_mapped_size, 8 * one_mb);
    CPU::g_state.bus_error = false;
    ReadWord(0x80900000);
    EXPECT_TRUE(CPU::g_state.bus_error);

    // Enabling maps the remainder without changing the register.
    g_settings.cpu_ram_size = CPURAMSize::Expanded16MBForced;
    Bus::UpdateMappedRAMSize();
    EXPECT_EQ(g_bus.ram_mapped_size, 16 * one_mb);
    EXPECT_EQ(ReadWord(0xBF801060), 0xB88u);
    for (const u32 segment : {0u, 0x80000000u, 0xA0000000u})
    {
      SCOPED_TRACE(segment);
      CPU::g_state.bus_error = false;
      WriteWord(segment | 0x900000, 0x12345678 + segment);
      EXPECT_EQ(ReadWord(segment | 0x900000), 0x12345678 + segment);
      EXPECT_EQ(ReadWord(segment | (16 * one_mb - sizeof(u32))), 0u);
      EXPECT_FALSE(CPU::g_state.bus_error);
    }

    // Applies on reset, and still honours a larger window than installed.
    Bus::Reset();
    EXPECT_EQ(g_bus.ram_mapped_size, 16 * one_mb);
    CPUTestHarness::ResetMemory(CPURAMSize::Default, mode);
    EXPECT_EQ(g_bus.ram_mapped_size, 8 * one_mb);
    SetWindow(0x888);
    EXPECT_EQ(g_bus.ram_mapped_size, 2 * one_mb);
    CPUTestHarness::ResetMemory(CPURAMSize::Expanded8MBForced, mode);
    SetWindow(0x888);
    EXPECT_EQ(g_bus.ram_mapped_size, 8 * one_mb);

    // Disabling restores the game's window.
    g_settings.cpu_ram_size = CPURAMSize::Expanded8MB;
    Bus::UpdateMappedRAMSize();
    EXPECT_EQ(g_bus.ram_mapped_size, 2 * one_mb);
    CPU::g_state.bus_error = false;
    ReadWord(0x80200000);
    EXPECT_TRUE(CPU::g_state.bus_error);

    // Loading a state with a different RAM size must recompute the mapping, even if the register is unchanged.
    CPUTestHarness::ResetMemory(CPURAMSize::Expanded16MBForced, mode);
    std::vector<u8> data;
    ASSERT_TRUE(SaveBus(&data));
    CPUTestHarness::ResetMemory(CPURAMSize::Expanded8MBForced, mode);
    ASSERT_EQ(g_bus.ram_mapped_size, 8 * one_mb);
    StateWrapper sw(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
    ASSERT_TRUE(Bus::DoState(sw));
    EXPECT_EQ(g_bus.ram_mapped_size, 16 * one_mb);
    CPU::g_state.bus_error = false;
    WriteWord(0x80900000, 0xCAFEF00D);
    EXPECT_EQ(ReadWord(0x80900000), 0xCAFEF00Du);
    EXPECT_FALSE(CPU::g_state.bus_error);
  }
}

TEST_F(BusMemory, ResetRestoresDefaultWindow)
{
  for (const CPUFastmemMode mode : CPUTestHarness::FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    CPUTestHarness::ResetMemory(CPURAMSize::Default, mode);
    SetWindow(0x088);
    ASSERT_EQ(g_bus.ram_mapped_size, 1048576u);
    Bus::Reset();
    EXPECT_EQ(g_bus.ram_mapped_size, 8u * 1048576);
    CPU::g_state.bus_error = false;
    WriteWord(0x80610000, 0x12345678);
    EXPECT_EQ(ReadWord(0x80010000), 0x12345678u);
    EXPECT_FALSE(CPU::g_state.bus_error);
  }
}

TEST_F(BusMemory, ResetRestoresWindowAfterReallocatingMemoryWithoutVM)
{
  for (const CPUFastmemMode mode : CPUTestHarness::FASTMEM_MODES)
  {
    SCOPED_TRACE(Settings::GetCPUFastmemModeName(mode));
    CPUTestHarness::ResetMemory(CPURAMSize::Default, mode);
    ASSERT_EQ(g_bus.ram_mapped_size, 8u * 1048576);
    ASSERT_FALSE(System::IsValid());
    Bus::Shutdown();
    Error error;
    ASSERT_TRUE(Bus::ReallocateMemoryMap(false, &error)) << error.GetDescription();
    Bus::Initialize();
    Bus::Reset();
    EXPECT_EQ(g_bus.ram_mapped_size, 8u * 1048576);
    CPU::g_state.bus_error = false;
    WriteWord(0x80610000, 0x12345678);
    EXPECT_EQ(ReadWord(0x80010000), 0x12345678u);
    EXPECT_FALSE(CPU::g_state.bus_error);
  }
}
