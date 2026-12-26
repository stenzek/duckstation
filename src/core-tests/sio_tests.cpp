// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "core/cpu_core.h"
#include "core/interrupt_controller.h"
#include "core/performance_counters.h"
#include "core/save_state_version.h"
#include "core/settings.h"
#include "core/sio.h"
#include "core/system.h"
#include "core/system_private.h"
#include "core/timing_event.h"

#include "util/state_wrapper.h"

#include "common/log.h"
#include "common/scoped_guard.h"
#include "common/timer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

enum : u32
{
  REG_DATA = 0x00,
  REG_STAT = 0x04,
  REG_MODE = 0x08,
  REG_CTRL = 0x0A,
  REG_BAUD = 0x0E,

  CR_TXEN = (1u << 0),
  CR_DTR = (1u << 1),
  CR_RXEN = (1u << 2),
  CR_ACK = (1u << 4),
  CR_RTS = (1u << 5),
  CR_RESET = (1u << 6),
  CR_RXIMODE_2 = (1u << 8),
  CR_TXIEN = (1u << 10),
  CR_RXIEN = (1u << 11),
  CR_DSRIEN = (1u << 12),

  SR_TXRDY = (1u << 0),
  SR_RXRDY = (1u << 1),
  SR_TXIDLE = (1u << 2),
  SR_OVERRUN = (1u << 4),
  SR_DSR = (1u << 7),
  SR_CTS = (1u << 8),
  SR_IRQ = (1u << 9),

  // x16, 8 data bits, no parity, 1 stop bit, and a reload value of 18: 117600 bps, 288 ticks per bit.
  MODE_8N1_X16 = 0x4E,
  BAUD_117600 = 18,
  BIT_TICKS = 288,
  FRAME_TICKS = BIT_TICKS * 10,

  CR_DEFAULT = CR_TXEN | CR_RXEN | CR_DTR | CR_RTS,
};

// The event loop needs at least one event, a real system always has some. Like the end of a frame, this is where calls
// from other threads are run, just more often.
static constexpr TickCount IDLE_EVENT_TICKS = System::MASTER_CLOCK / 1000;
static void IdleEvent(void*, TickCount)
{
  Host::PumpMessagesOnCoreThread(0);
}
static TimingEvent s_idle_event{"Idle", IDLE_EVENT_TICKS, IDLE_EVENT_TICKS, &IdleEvent, nullptr};

class SIOTest : public ::testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    TimingEvents::Initialize();
    System::UpdateOverclock(g_settings.cpu_overclock_numerator, g_settings.cpu_overclock_denominator,
                            g_settings.cpu_overclock_active);
    DeactivateAllEvents();
  }

  void SetUp() override
  {
    CPU::g_state.cop0_regs.sr.bits = 0;
    CPU::g_state.pending_ticks = 0;
    InterruptController::Reset();
    TimingEvents::Reset();
    s_idle_event.SetPeriodAndSchedule(IDLE_EVENT_TICKS);
    StartSIO(SIOLinkMode::Loopback);
  }

  void TearDown() override
  {
    SIO::Shutdown();
    g_settings.sio_link_mode = SIOLinkMode::OnDemand;
    DeactivateAllEvents();
  }

  static void StartSIO(SIOLinkMode mode)
  {
    g_settings.sio_link_mode = mode;
    SIO::Initialize();
  }

  static void DeactivateAllEvents()
  {
    while (TimingEvent* event = *TimingEvents::GetHeadEventPtr())
      event->Deactivate();
  }

  static GlobalTicks Now() { return TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks(); }

  static void Run(u32 ticks)
  {
    for (u32 i = 0; i < ticks; i++)
    {
      CPU::AddPendingTicks(1);
      if (CPU::GetPendingTicks() >= CPU::g_state.downcount)
        TimingEvents::RunEvents();
    }
  }

  static u32 Status() { return SIO::ReadRegister(REG_STAT, 4); }
  static u8 ReadByte() { return Truncate8(SIO::ReadRegister(REG_DATA, 1)); }

  static void Configure(u32 mode = MODE_8N1_X16, u32 baud = BAUD_117600, u32 ctrl = CR_DEFAULT)
  {
    SIO::WriteRegister(REG_MODE, mode);
    SIO::WriteRegister(REG_BAUD, baud);
    SIO::WriteRegister(REG_CTRL, ctrl);
  }

  /// Runs until a byte is received, and returns the number of ticks it took, or -1 on timeout.
  static s32 RunUntilReceived(u32 max_ticks = FRAME_TICKS * 100)
  {
    for (u32 i = 1; i <= max_ticks; i++)
    {
      Run(1);
      if (Status() & SR_RXRDY)
        return static_cast<s32>(i);
    }

    return -1;
  }

  /// Sends a byte, and waits until it has been sent. With the loopback plug, it is received at the same time.
  static void SendAndReceive(u8 value)
  {
    SIO::WriteRegister(REG_DATA, value);
    for (u32 i = 0; i < FRAME_TICKS * 2 && !(Status() & SR_TXIDLE); i++)
      Run(1);
    ASSERT_EQ(Status() & (SR_TXIDLE | SR_RXRDY), SR_TXIDLE | SR_RXRDY);
  }

  /// Returns true if the SIO has raised an IRQ since the last call.
  static bool TakeIRQ()
  {
    const u32 bit = 1u << static_cast<u32>(InterruptController::IRQ::SIO);
    const bool raised = (InterruptController::ReadRegister(0x00) & bit) != 0;
    InterruptController::WriteRegister(0x00, ~bit);
    return raised;
  }
};

} // namespace

TEST_F(SIOTest, ByteTakesOneCharacterFrame)
{
  Configure();
  SIO::WriteRegister(REG_DATA, 0x5A);

  // The holding register is free again as soon as the byte moves to the shift register.
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), SR_TXRDY);

  Run(FRAME_TICKS - 1);
  EXPECT_EQ(Status() & (SR_RXRDY | SR_TXIDLE), 0u);

  Run(1);
  EXPECT_EQ(Status() & (SR_RXRDY | SR_TXIDLE), SR_RXRDY | SR_TXIDLE);
  EXPECT_EQ(ReadByte(), 0x5A);
  EXPECT_EQ(Status() & SR_RXRDY, 0u);
}

TEST_F(SIOTest, ReloadFactors)
{
  // MR bits 0-1: 1=x1, 2=x16, 3=x64. The bit time is (reload * factor) & ~1, but at least the factor.
  static constexpr std::array<std::pair<u32, u32>, 3> factors = {{{1, 1}, {2, 16}, {3, 64}}};
  for (const auto& [mode, factor] : factors)
  {
    Configure(0x4C | mode);
    SIO::WriteRegister(REG_DATA, 0x01);
    EXPECT_EQ(RunUntilReceived(), static_cast<s32>(std::max((BAUD_117600 * factor) & ~1u, factor) * 10))
      << "factor " << factor;
    ReadByte();
  }

  // Zero stops the baud rate timer.
  Configure(0x4C);
  SIO::WriteRegister(REG_DATA, 0x01);
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 10), -1);
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), 0u);
}

TEST_F(SIOTest, FrameLengthFollowsMode)
{
  // 7 data bits, parity, 2 stop bits: 11 bits.
  Configure(0xD8 | 0x02);
  SIO::WriteRegister(REG_DATA, 0xFF);
  EXPECT_EQ(RunUntilReceived(), BIT_TICKS * 11);
  EXPECT_EQ(ReadByte(), 0x7F);

  // 5 data bits, no parity, 1.5 stop bits: 7.5 bits.
  Configure(0x80 | 0x02);
  SIO::WriteRegister(REG_DATA, 0xFF);
  EXPECT_EQ(RunUntilReceived(), BIT_TICKS * 15 / 2);
  EXPECT_EQ(ReadByte(), 0x1F);
}

TEST_F(SIOTest, ChangingBaudRateAppliesToNextByte)
{
  Configure();
  SIO::WriteRegister(REG_DATA, 0x01);
  SIO::WriteRegister(REG_BAUD, BAUD_117600 * 2);
  EXPECT_EQ(RunUntilReceived(), FRAME_TICKS);
  ReadByte();

  SIO::WriteRegister(REG_DATA, 0x02);
  EXPECT_EQ(RunUntilReceived(), FRAME_TICKS * 2);
}

TEST_F(SIOTest, ChangingBaudRateAfterByteFinished)
{
  Configure();
  SIO::WriteRegister(REG_DATA, 0x01);
  SIO::WriteRegister(REG_DATA, 0x02);

  // The CPU runs past the end of the first byte before events are processed. The second one has already started.
  Run(FRAME_TICKS - 1);
  CPU::AddPendingTicks(10);
  SIO::WriteRegister(REG_BAUD, BAUD_117600 * 2);
  EXPECT_EQ(ReadByte(), 0x01);
  EXPECT_EQ(RunUntilReceived(), FRAME_TICKS);
  EXPECT_EQ(ReadByte(), 0x02);
}

TEST_F(SIOTest, BaudTimerCountsDown)
{
  static constexpr auto timer = []() { return (Status() >> 11) & 0x7FFFu; };

  // Reloads with half of the register's value, regardless of the factor.
  Configure(MODE_8N1_X16, 100);
  SIO::WriteRegister(REG_BAUD, 100);
  EXPECT_EQ(timer(), 50u);
  Run(1);
  EXPECT_EQ(timer(), 49u);
  Run(48);
  EXPECT_EQ(timer(), 1u);
  Run(1);
  EXPECT_EQ(timer(), 50u);

  // Writing the register reloads the timer.
  Run(10);
  SIO::WriteRegister(REG_BAUD, 0xFFFF);
  EXPECT_EQ(timer(), 0x7FFFu);

  // Doesn't run when the factor is zero.
  SIO::WriteRegister(REG_MODE, MODE_8N1_X16 & ~3u);
  EXPECT_EQ(timer(), 0u);
}

TEST_F(SIOTest, StartingBaudTimerSendsHeldByte)
{
  // A reload factor of zero stops the timer, so the byte stays in the holding register.
  Configure(MODE_8N1_X16 & ~3u);
  SIO::WriteRegister(REG_DATA, 0x66);
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 10), -1);
  EXPECT_EQ(Status() & SR_TXRDY, 0u);

  SIO::WriteRegister(REG_MODE, MODE_8N1_X16);
  EXPECT_EQ(RunUntilReceived(), FRAME_TICKS);
  EXPECT_EQ(ReadByte(), 0x66);
}

TEST_F(SIOTest, HoldingAndShiftRegisters)
{
  Configure();
  SIO::WriteRegister(REG_DATA, 0x11);
  SIO::WriteRegister(REG_DATA, 0x22);
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), 0u);

  // The second byte starts as soon as the first one has been sent.
  Run(FRAME_TICKS);
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE | SR_RXRDY), SR_TXRDY | SR_RXRDY);
  Run(FRAME_TICKS);
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), SR_TXRDY | SR_TXIDLE);
  EXPECT_EQ(ReadByte(), 0x11);
  EXPECT_EQ(ReadByte(), 0x22);
}

TEST_F(SIOTest, CTSGatesTransmit)
{
  // The loopback plug connects our RTS to our CTS.
  Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN);
  EXPECT_EQ(Status() & (SR_CTS | SR_TXRDY), 0u);

  SIO::WriteRegister(REG_DATA, 0x33);
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 10), -1);

  SIO::WriteRegister(REG_CTRL, CR_TXEN | CR_RXEN | CR_RTS);
  EXPECT_EQ(Status() & SR_CTS, SR_CTS);
  EXPECT_EQ(RunUntilReceived(), FRAME_TICKS);
  EXPECT_EQ(ReadByte(), 0x33);
}

TEST_F(SIOTest, TXENIsLatchedOnDataWrite)
{
  // TXEN set when writing, cleared before the transfer can start: it still starts.
  Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN);
  SIO::WriteRegister(REG_DATA, 0x44);
  SIO::WriteRegister(REG_CTRL, CR_RXEN | CR_RTS);
  EXPECT_EQ(RunUntilReceived(), FRAME_TICKS);
  EXPECT_EQ(ReadByte(), 0x44);

  // TXEN clear when writing: nothing happens.
  SIO::WriteRegister(REG_CTRL, CR_RXEN);
  SIO::WriteRegister(REG_DATA, 0x55);
  SIO::WriteRegister(REG_CTRL, CR_RXEN | CR_RTS);
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 10), -1);
}

TEST_F(SIOTest, OverrunOverwritesLastEntry)
{
  Configure();
  for (u8 i = 1; i <= 9; i++)
    SendAndReceive(i);

  EXPECT_EQ(Status() & SR_OVERRUN, SR_OVERRUN);
  for (u8 i = 1; i <= 7; i++)
    EXPECT_EQ(ReadByte(), i);
  EXPECT_EQ(ReadByte(), 9);
  EXPECT_EQ(Status() & SR_RXRDY, 0u);

  // Acknowledge clears the overrun flag.
  SIO::WriteRegister(REG_CTRL, CR_DEFAULT | CR_ACK);
  EXPECT_EQ(Status() & SR_OVERRUN, 0u);
}

TEST_F(SIOTest, ReadWidths)
{
  Configure();
  SendAndReceive(0x11);
  SendAndReceive(0x22);

  // A 16-bit read previews the second entry, but only removes one.
  EXPECT_EQ(SIO::ReadRegister(REG_DATA, 2) & 0xFFFFu, 0x2211u);
  EXPECT_EQ(Status() & SR_RXRDY, SR_RXRDY);
  EXPECT_EQ(ReadByte(), 0x22);
  EXPECT_EQ(Status() & SR_RXRDY, 0u);

  // A 32-bit read removes four, whether they were there or not. The unused entries hold copies of the last byte.
  SendAndReceive(0x01);
  SendAndReceive(0x02);
  SendAndReceive(0x03);
  EXPECT_EQ(SIO::ReadRegister(REG_DATA, 4), 0x03030201u);
  EXPECT_EQ(Status() & SR_RXRDY, 0u);

  // The rest of the copies can still be read, then it reads as zero.
  for (u32 i = 0; i < 4; i++)
    EXPECT_EQ(ReadByte(), 0x03);
  EXPECT_EQ(ReadByte(), 0x00);
}

TEST_F(SIOTest, RXIRQThresholdAndAcknowledge)
{
  const u32 ctrl = CR_DEFAULT | CR_RXIEN | CR_RXIMODE_2;
  Configure(MODE_8N1_X16, BAUD_117600, ctrl);
  EXPECT_FALSE(TakeIRQ());

  SendAndReceive(0x01);
  EXPECT_FALSE(TakeIRQ());
  SendAndReceive(0x02);
  EXPECT_TRUE(TakeIRQ());
  EXPECT_EQ(Status() & SR_IRQ, SR_IRQ);

  // Still two bytes in the FIFO, so acknowledging raises it again.
  SIO::WriteRegister(REG_CTRL, ctrl | CR_ACK);
  EXPECT_TRUE(TakeIRQ());
  EXPECT_EQ(Status() & SR_IRQ, SR_IRQ);

  ReadByte();
  SIO::WriteRegister(REG_CTRL, ctrl | CR_ACK);
  EXPECT_FALSE(TakeIRQ());
  EXPECT_EQ(Status() & SR_IRQ, 0u);
}

TEST_F(SIOTest, TXAndDSRIRQsAreLevels)
{
  // The transmitter is idle, so enabling the TX interrupt raises it straight away.
  Configure(MODE_8N1_X16, BAUD_117600, CR_RXEN | CR_RTS | CR_TXIEN);
  EXPECT_TRUE(TakeIRQ());
  SIO::WriteRegister(REG_CTRL, CR_RXEN | CR_RTS | CR_ACK);
  EXPECT_FALSE(TakeIRQ());

  // DSR is our DTR through the loopback plug.
  SIO::WriteRegister(REG_CTRL, CR_RXEN | CR_DSRIEN);
  EXPECT_FALSE(TakeIRQ());
  SIO::WriteRegister(REG_CTRL, CR_RXEN | CR_DSRIEN | CR_DTR);
  EXPECT_TRUE(TakeIRQ());
  SIO::WriteRegister(REG_CTRL, CR_RXEN | CR_DSRIEN | CR_DTR | CR_ACK);
  EXPECT_TRUE(TakeIRQ());
}

TEST_F(SIOTest, ResetClearsPort)
{
  Configure(MODE_8N1_X16, BAUD_117600, CR_DEFAULT | CR_TXIEN);
  EXPECT_TRUE(TakeIRQ());
  SIO::WriteRegister(REG_DATA, 0x01);
  Run(FRAME_TICKS / 2);

  // CR, MR and BR read back as zero, the byte being sent is aborted, and the IRQ is cleared.
  SIO::WriteRegister(REG_CTRL, CR_RESET | CR_DEFAULT);
  EXPECT_EQ(SIO::ReadRegister(REG_CTRL, 2), 0u);
  EXPECT_EQ(SIO::ReadRegister(REG_MODE, 2), 0u);
  EXPECT_EQ(SIO::ReadRegister(REG_BAUD, 2), 0u);
  EXPECT_EQ(Status(), SR_TXIDLE);

  // The IRQ line went low, so the next IRQ is seen.
  Configure(MODE_8N1_X16, BAUD_117600, CR_DEFAULT | CR_TXIEN);
  EXPECT_TRUE(TakeIRQ());
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 2), -1);
}

TEST_F(SIOTest, RXENDisabledDropsAndClears)
{
  Configure();
  SendAndReceive(0x01);
  SIO::WriteRegister(REG_CTRL, CR_TXEN | CR_DTR | CR_RTS);
  EXPECT_EQ(Status() & SR_RXRDY, 0u);

  SIO::WriteRegister(REG_DATA, 0x02);
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 2), -1);
}

TEST_F(SIOTest, NoCable)
{
  SIO::Shutdown();
  StartSIO(SIOLinkMode::OnDemand);

  // Without a cable, DSR and CTS read as on, and bytes go nowhere.
  Configure();
  EXPECT_EQ(Status() & (SR_DSR | SR_CTS | SR_TXRDY | SR_TXIDLE), SR_DSR | SR_CTS | SR_TXRDY | SR_TXIDLE);
  SIO::WriteRegister(REG_DATA, 0x01);
  EXPECT_EQ(Status() & SR_TXIDLE, 0u);
  EXPECT_EQ(RunUntilReceived(FRAME_TICKS * 2), -1);
  EXPECT_EQ(Status() & SR_TXIDLE, SR_TXIDLE);
}

TEST_F(SIOTest, TTYLogsTransmittedBytes)
{
  static constexpr auto log_callback = [](void* param, Log::MessageCategory category, const char*,
                                          std::string_view message) {
    if (Log::UnpackChannel(category) == Log::Channel::TTY)
      static_cast<std::string*>(param)->append(message);
  };
  const auto send = [](std::string_view str) {
    for (const char ch : str)
    {
      SIO::WriteRegister(REG_DATA, static_cast<u8>(ch));
      Run(FRAME_TICKS + 1);
    }
  };

  SIO::Shutdown();
  StartSIO(SIOLinkMode::TTY);

  std::string output;
  Log::RegisterCallback(log_callback, &output);

  // Nothing is sent until the port is set up, apart from the byte left in the holding register.
  send("abc");
  Configure();
  Run(FRAME_TICKS + 1);
  send("hello\n");

  Log::UnregisterCallback(log_callback, &output);
  EXPECT_EQ(output, "chello");
}

TEST_F(SIOTest, LinkStats)
{
  const auto get_stats = []() {
    PerformanceStatList stats;
    SIO::GetLinkStats(stats);
    std::string ret;
    for (const PerformanceStat& stat : stats)
      ret.append(stat.label).append("=").append(stat.value.view()).append(";");
    return ret;
  };

  // Rates are only updated once a second.
  Configure();
  get_stats();
  for (u32 i = 0; i < 100; i++)
  {
    SendAndReceive(static_cast<u8>(i));
    ReadByte();
  }
  Timer::NanoSleep(1100000000);
  const std::string stats = get_stats();
  EXPECT_TRUE(stats.starts_with("SIO TX=")) << stats;
  EXPECT_TRUE(stats.contains(";SIO RX=")) << stats;
  EXPECT_FALSE(stats.contains("=0 ")) << stats;
  EXPECT_FALSE(stats.contains("Link=")) << stats;

  // Stats are only displayed when connected to something.
  EXPECT_FALSE(SIO::IsLinkConnected());
}

TEST_F(SIOTest, OldSaveStatesOnlyHaveRegisters)
{
  // CTRL, STAT, MODE and BAUD. Anything after that belongs to the next component.
  static constexpr size_t REGISTERS_SIZE = 10;
  const std::array<u8, 64> data = {};
  for (const u32 version : {SAVE_STATE_MINIMUM_VERSION, 95u, 109u})
  {
    StateWrapper sw(std::span<const u8>(data), StateWrapper::Mode::Read, version);
    EXPECT_TRUE(SIO::DoState(sw));
    EXPECT_EQ(sw.GetPosition(), REGISTERS_SIZE) << "version " << version;
  }
}

TEST_F(SIOTest, HeldByteIsSentAfterLoadingState)
{
  static constexpr auto do_state = [](StateWrapper& sw) {
    ASSERT_TRUE(SIO::DoState(sw));
    ASSERT_TRUE(TimingEvents::DoState(sw));
    if (sw.IsReading())
      SIO::RescheduleAfterStateLoad();
  };

  // RTS is off, which turns CTS off through the loopback plug, so the byte stays in the holding register.
  Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN);
  SIO::WriteRegister(REG_DATA, 0x42);
  EXPECT_EQ(Status() & SR_TXRDY, 0u);

  std::array<u8, 4096> data = {};
  StateWrapper writer(std::span<u8>(data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
  do_state(writer);

  // Without a cable CTS is on, so it's sent. The tick counter is much higher than in the state before loading.
  SIO::Shutdown();
  StartSIO(SIOLinkMode::OnDemand);
  Run(FRAME_TICKS * 100);
  StateWrapper reader(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
  do_state(reader);
  EXPECT_EQ(reader.GetPosition(), writer.GetPosition());
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), SR_TXRDY);
  Run(FRAME_TICKS);
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), SR_TXRDY | SR_TXIDLE);
}

#ifndef _WIN32

namespace {

// Matches LinkMessage in sio.cpp.
#pragma pack(push, 1)
struct LinkMessage
{
  u64 time;
  u32 delay;
  u8 type;
  u8 data;
  u16 pad;
  u32 lookahead;
};
#pragma pack(pop)
static_assert(sizeof(LinkMessage) == 20);

enum : u8
{
  MSG_HELLO = 0,
  MSG_HELLO_ACK = 1,
  MSG_TIME = 2,
  MSG_LINES = 3,
};

class SIOLinkTest : public SIOTest
{
protected:
  void SetUp() override
  {
    CPU::g_state.cop0_regs.sr.bits = 0;
    CPU::g_state.pending_ticks = 0;
    InterruptController::Reset();
    TimingEvents::Reset();
    s_idle_event.SetPeriodAndSchedule(IDLE_EVENT_TICKS);
  }

  /// Runs a server in this process, and a client in a child process, which echoes every byte plus one back. Returns
  /// the round trip time of each byte, which should not depend on how the two processes are scheduled.
  static std::vector<GlobalTicks> RunEcho(u16 latency_us, u32 count, void (*before_byte)(u32 index) = nullptr)
  {
    g_settings.sio_link_address = "127.0.0.1";
    g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
    g_settings.sio_link_latency = latency_us;

    // This has to be done before starting the server, because the child process won't have its worker thread.
    int ready[2];
    if (pipe(ready) != 0)
    {
      ADD_FAILURE() << "Failed to create pipe";
      return {};
    }

    const pid_t pid = fork();
    if (pid == 0)
    {
      close(ready[1]);
      char signal;
      if (read(ready[0], &signal, 1) != 1)
        _exit(1);
      close(ready[0]);
      _exit(RunEchoClient(count));
    }

    close(ready[0]);
    if (pid < 0)
    {
      close(ready[1]);
      ADD_FAILURE() << "Failed to fork echo client";
      return {};
    }

    // Only allow the child to connect once our server owns the port.
    StartSIO(SIOLinkMode::Server);
    const bool started = SIO::IsLinkCableActive() && write(ready[1], "1", 1) == 1;
    close(ready[1]);
    if (!started)
    {
      waitpid(pid, nullptr, 0);
      ADD_FAILURE() << "Failed to start echo server";
      return {};
    }

    // Both sides only drive RTS, so DSR going off means the peer's lines have arrived.
    std::vector<GlobalTicks> round_trips;
    Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN | CR_RTS);
    for (u32 i = 0; i < 100000000 && (Status() & SR_DSR); i++)
      Run(1);

    if (!(Status() & SR_DSR))
    {
      for (u32 i = 0; i < count; i++)
      {
        if (before_byte)
          before_byte(i);

        const GlobalTicks start = Now();
        SIO::WriteRegister(REG_DATA, i);
        if (RunUntilReceived(FRAME_TICKS * 1000) < 0)
          break;

        round_trips.push_back(Now() - start);
        EXPECT_EQ(ReadByte(), static_cast<u8>(i + 1));

        // Shake up the real-time scheduling, the emulated timing should be unaffected.
        if ((i % 4) == 1)
          usleep(2000);
      }
    }

    SIO::Shutdown();

    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "client status " << status;
    return round_trips;
  }

  /// Runs until something arrives at our end, or it is closed. The worker thread needs some time to accept connections.
  static void RunUntilReadable(int fd)
  {
    u8 value;
    for (u32 i = 0; i < 500 && recv(fd, &value, sizeof(value), MSG_PEEK | MSG_DONTWAIT) < 0; i++)
    {
      Run(IDLE_EVENT_TICKS * 2);
      usleep(10000);
    }
  }

  /// Starts a server and connects to it, so that the peer can be played by hand.
  static void StartServerAndConnect(u16 latency_us, int* fd, LinkMessage* hello)
  {
    g_settings.sio_link_address = "127.0.0.1";
    g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
    g_settings.sio_link_latency = latency_us;
    StartSIO(SIOLinkMode::Server);
    ASSERT_TRUE(SIO::IsLinkCableActive());

    *fd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(*fd, 0);
    const timeval timeout = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(*fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(g_settings.sio_link_port);
    ASSERT_EQ(connect(*fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
    RunUntilReadable(*fd);

    ASSERT_EQ(recv(*fd, hello, sizeof(*hello), MSG_WAITALL), static_cast<ssize_t>(sizeof(*hello)));
    ASSERT_EQ(hello->type, MSG_HELLO);
  }

  static void ChangeLatency(u16 latency_us)
  {
    const Settings old_settings = g_settings;
    g_settings.sio_link_latency = latency_us;
    SIO::UpdateSettings(old_settings);
  }

  static int RunEchoClient(u32 count)
  {
    // The server's latency is used by both sides, so ours shouldn't make a difference.
    g_settings.sio_link_latency = 500;
    StartSIO(SIOLinkMode::Client);
    Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN | CR_RTS);

    u32 echoed = 0;
    bool linked = false;
    for (u32 i = 0; i < 400000000; i++)
    {
      Run(1);

      // Keep going until the server hangs up, otherwise our last byte could be dropped with the connection.
      const u32 status = Status();
      linked |= !(status & SR_DSR);
      if (linked && (status & SR_DSR))
        break;

      if (status & SR_RXRDY)
      {
        SIO::WriteRegister(REG_DATA, ReadByte() + 1u);
        echoed++;

        // Changing our own latency shouldn't do anything, dropping the link would lose bytes.
        ChangeLatency(static_cast<u16>(500 + echoed));
      }

      if ((i % 7919) == 0)
        usleep(1000);
    }

    SIO::Shutdown();
    return (echoed == count) ? 0 : 1;
  }
};

} // namespace

TEST_F(SIOLinkTest, RoundTripIsTwiceTheLookahead)
{
  // 120us is 4064 ticks, longer than a character, so bytes are delayed to the lookahead.
  static constexpr GlobalTicks LOOKAHEAD = static_cast<u64>(120) * System::MASTER_CLOCK / 1000000;
  const std::vector<GlobalTicks> round_trips = RunEcho(120, 16);
  ASSERT_EQ(round_trips.size(), 16u);
  for (const GlobalTicks rt : round_trips)
    EXPECT_EQ(rt, LOOKAHEAD * 2);
}

TEST_F(SIOLinkTest, RoundTripIsTwiceTheFrameTime)
{
  // 30us is 1016 ticks, shorter than a character, so bytes arrive when their stop bit has been sent.
  const std::vector<GlobalTicks> round_trips = RunEcho(30, 16);
  ASSERT_EQ(round_trips.size(), 16u);
  for (const GlobalTicks rt : round_trips)
    EXPECT_EQ(rt, FRAME_TICKS * 2);
}

TEST_F(SIOLinkTest, ServerCanChangeLatencyWhileLinked)
{
  static constexpr auto to_ticks = [](u64 us) { return us * System::MASTER_CLOCK / 1000000; };
  static constexpr auto log_callback = [](void* param, Log::MessageCategory category, const char*,
                                          std::string_view message) {
    if (Log::UnpackLevel(category) <= Log::Level::Warning || message.contains("Link Cable Disconnected"))
      static_cast<std::string*>(param)->append(message).push_back('\n');
  };

  std::string warnings;
  Log::RegisterCallback(log_callback, &warnings);

  // Go up and back down again, with enough bytes in between for both sides to settle.
  const std::vector<GlobalTicks> round_trips = RunEcho(120, 96, [](u32 index) {
    if (index == 16)
      ChangeLatency(1000);
    else if (index == 32)
      ChangeLatency(120);
  });

  Log::UnregisterCallback(log_callback, &warnings);

  // Only from shutting down at the end, which isn't displayed, otherwise it would show up in the next system. Nothing
  // arrived late, and the link was never dropped.
  EXPECT_EQ(warnings, "Link cable disconnected.\n");

  ASSERT_EQ(round_trips.size(), 96u);
  EXPECT_EQ(round_trips[15], to_ticks(120) * 2);
  EXPECT_EQ(round_trips[31], to_ticks(1000) * 2);
  EXPECT_EQ(round_trips[95], to_ticks(120) * 2);

  // It comes down gradually.
  for (u32 i = 33; i < 96; i++)
    EXPECT_LE(round_trips[i], round_trips[i - 1]) << "byte " << i;
  EXPECT_GT(round_trips[33], to_ticks(500) * 2);
}

TEST_F(SIOLinkTest, HostNamesResolveToIPv4)
{
  static constexpr auto log_callback = [](void* param, Log::MessageCategory, const char*, std::string_view message) {
    if (message.starts_with("OSD ["))
      static_cast<std::string*>(param)->append(message).push_back('\n');
  };

  // This is often ::1 first otherwise, which nothing is listening on.
  g_settings.sio_link_address = "localhost";
  g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
  sockaddr_in sa = {};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons(g_settings.sio_link_port);
  const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  ASSERT_GE(listener, 0);
  const int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  ASSERT_EQ(bind(listener, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
  ASSERT_EQ(listen(listener, 1), 0);

  std::string osd;
  Log::RegisterCallback(log_callback, &osd);
  const ScopedGuard unregister_callback([&osd]() { Log::UnregisterCallback(log_callback, &osd); });
  StartSIO(SIOLinkMode::Client);
  int server = -1;
  for (u32 i = 0; i < 100 && server < 0; i++)
  {
    Run(IDLE_EVENT_TICKS * 2);
    usleep(10000);
    server = accept(listener, nullptr, nullptr);
  }
  EXPECT_GE(server, 0);
  EXPECT_FALSE(osd.contains("Link Cable Connection Failed")) << osd;
  close(server);
  close(listener);
}

TEST_F(SIOLinkTest, ConnectionProgressIsDisplayed)
{
  static constexpr auto log_callback = [](void* param, Log::MessageCategory, const char*, std::string_view message) {
    if (message.starts_with("OSD ["))
      static_cast<std::vector<std::string>*>(param)->emplace_back(message);
  };

  g_settings.sio_link_address = "127.0.0.1";
  // Reserve a port without listening so retries cannot reach an unrelated service.
  const int reserved = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(reserved, 0);
  ScopedGuard release_port([reserved]() { close(reserved); });
  sockaddr_in sa = {};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(reserved, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
  socklen_t length = sizeof(sa);
  ASSERT_EQ(getsockname(reserved, reinterpret_cast<sockaddr*>(&sa), &length), 0);
  g_settings.sio_link_port = ntohs(sa.sin_port);

  std::vector<std::string> messages;
  Log::RegisterCallback(log_callback, &messages);

  // Nothing is listening yet. Only the first failure is displayed, not the retries after it.
  StartSIO(SIOLinkMode::Client);
  EXPECT_EQ(messages.size(), 1u);
  for (u32 i = 0; i < 25; i++)
  {
    Run(System::MASTER_CLOCK / 500);
    usleep(50000);
  }
  SIO::Shutdown();
  release_port.Run();
  StartSIO(SIOLinkMode::Server);
  SIO::Shutdown();

  Log::UnregisterCallback(log_callback, &messages);
  ASSERT_EQ(messages.size(), 3u);
  EXPECT_NE(messages[0].find("Connecting Link Cable\nConnecting to 127.0.0.1:"), std::string::npos) << messages[0];
  EXPECT_NE(messages[1].find("Link Cable Connection Failed\nCould not connect to 127.0.0.1:"), std::string::npos)
    << messages[1];
  EXPECT_NE(messages[2].find("Link Cable Server Started\nWaiting for a connection on 127.0.0.1:"), std::string::npos)
    << messages[2];
}

TEST_F(SIOLinkTest, BusyServerRejectsOtherClients)
{
  static constexpr auto log_callback = [](void* param, Log::MessageCategory, const char*, std::string_view message) {
    if (message.starts_with("OSD ["))
      static_cast<std::string*>(param)->append(message).push_back('\n');
  };
  static constexpr size_t MESSAGE_SIZE = 20;

  g_settings.sio_link_address = "127.0.0.1";
  g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
  sockaddr_in sa = {};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons(g_settings.sio_link_port);
  const timeval timeout = {.tv_sec = 5, .tv_usec = 0};

  // The first client gets a hello, and the second gets a different message, then the connection is closed.
  StartSIO(SIOLinkMode::Server);
  ASSERT_TRUE(SIO::IsLinkCableActive());
  std::array<int, 2> clients;
  std::array<std::array<u8, MESSAGE_SIZE>, 2> messages;
  for (size_t i = 0; i < clients.size(); i++)
  {
    clients[i] = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(clients[i], 0);
    setsockopt(clients[i], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ASSERT_EQ(connect(clients[i], reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);

    RunUntilReadable(clients[i]);
    ASSERT_EQ(recv(clients[i], messages[i].data(), MESSAGE_SIZE, MSG_WAITALL), static_cast<ssize_t>(MESSAGE_SIZE));
  }
  EXPECT_NE(messages[0], messages[1]);
  u8 dummy;
  EXPECT_EQ(recv(clients[1], &dummy, sizeof(dummy), 0), 0);
  EXPECT_EQ(recv(clients[0], &dummy, sizeof(dummy), MSG_DONTWAIT), -1);
  close(clients[0]);
  close(clients[1]);
  SIO::Shutdown();

  // Play the message back to a client, which should display it, and not try again straight away.
  const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  ASSERT_GE(listener, 0);
  const int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  ASSERT_EQ(bind(listener, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
  ASSERT_EQ(listen(listener, 1), 0);

  std::string osd;
  Log::RegisterCallback(log_callback, &osd);
  const ScopedGuard unregister_callback([&osd]() { Log::UnregisterCallback(log_callback, &osd); });
  StartSIO(SIOLinkMode::Client);
  int server = -1;
  for (u32 i = 0; i < 100 && server < 0; i++)
  {
    Run(IDLE_EVENT_TICKS);
    usleep(1000);
    server = accept(listener, nullptr, nullptr);
  }
  ASSERT_GE(server, 0);
  ASSERT_EQ(send(server, messages[1].data(), MESSAGE_SIZE, 0), static_cast<ssize_t>(MESSAGE_SIZE));
  close(server);
  for (u32 i = 0; i < 100 && !osd.contains("Link Cable Connection Failed"); i++)
  {
    Run(IDLE_EVENT_TICKS);
    usleep(1000);
  }

  EXPECT_NE(osd.find("The server is already connected to another client."), std::string::npos) << osd;
  EXPECT_EQ(accept(listener, nullptr, nullptr), -1);
  close(listener);
}

TEST_F(SIOLinkTest, SilentPeerTimesOut)
{
  static constexpr auto log_callback = [](void* param, Log::MessageCategory, const char*, std::string_view message) {
    static_cast<std::string*>(param)->append(message).push_back('\n');
  };
  static constexpr auto run_until_logged = [](const std::string& log, std::string_view str) {
    for (u32 i = 0; i < 800 && !log.contains(str); i++)
    {
      Run(System::MASTER_CLOCK / 500);
      usleep(10000);
    }
    return log.contains(str);
  };

  g_settings.sio_link_address = "127.0.0.1";
  g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
  sockaddr_in sa = {};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  // Never accepts, so the client connects but doesn't hear anything. Use another process to wait for both at once.
  const int listener = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listener, 0);
  ASSERT_EQ(bind(listener, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
  ASSERT_EQ(listen(listener, 4), 0);
  sockaddr_in listener_sa = {};
  socklen_t listener_sa_len = sizeof(listener_sa);
  ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&listener_sa), &listener_sa_len), 0);

  std::string log;
  const pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0)
  {
    Log::RegisterCallback(log_callback, &log);
    g_settings.sio_link_port = ntohs(listener_sa.sin_port);
    StartSIO(SIOLinkMode::Client);
    _exit(run_until_logged(log, "The server did not respond.") ? 0 : 1);
  }

  Log::RegisterCallback(log_callback, &log);
  const ScopedGuard unregister_callback([&log]() { Log::UnregisterCallback(log_callback, &log); });
  const ScopedGuard reap_client = [pid, listener]() {
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "client status " << status;
    close(listener);
  };
  StartSIO(SIOLinkMode::Server);
  ASSERT_TRUE(SIO::IsLinkCableActive());

  // Only send part of a message.
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  sa.sin_port = htons(g_settings.sio_link_port);
  ASSERT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
  const std::array<u8, 10> partial_message = {};
  ASSERT_EQ(send(fd, partial_message.data(), partial_message.size(), 0), static_cast<ssize_t>(partial_message.size()));
  EXPECT_TRUE(run_until_logged(log, "handshake timed out"));

  close(fd);
}

TEST_F(SIOLinkTest, ClientCanReconnect)
{
  static constexpr auto log_callback = [](void* param, Log::MessageCategory, const char*, std::string_view message) {
    if (message.starts_with("OSD ["))
      static_cast<std::string*>(param)->append(message).push_back('\n');
  };
  static constexpr size_t TYPE_OFFSET = 12;
  static constexpr u8 MSG_HELLO = 0;
  static constexpr u8 MSG_HELLO_ACK = 1;

  g_settings.sio_link_address = "127.0.0.1";
  g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
  sockaddr_in sa = {};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons(g_settings.sio_link_port);
  const timeval timeout = {.tv_sec = 5, .tv_usec = 0};

  std::string osd;
  Log::RegisterCallback(log_callback, &osd);
  const ScopedGuard unregister_callback([&osd]() { Log::UnregisterCallback(log_callback, &osd); });
  StartSIO(SIOLinkMode::Server);
  ASSERT_TRUE(SIO::IsLinkCableActive());
  for (u32 i = 0; i < 2; i++)
  {
    osd.clear();
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ASSERT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
    RunUntilReadable(fd);

    // The protocol version is in the same place in the acknowledgement.
    std::array<u8, 20> message;
    ASSERT_EQ(recv(fd, message.data(), message.size(), MSG_WAITALL), static_cast<ssize_t>(message.size()));
    ASSERT_EQ(message[TYPE_OFFSET], MSG_HELLO);
    message[TYPE_OFFSET] = MSG_HELLO_ACK;
    ASSERT_EQ(send(fd, message.data(), message.size(), 0), static_cast<ssize_t>(message.size()));
    for (u32 j = 0; j < System::MASTER_CLOCK / 100 && !osd.contains("Link Cable Connected"); j++)
      Run(1);
    EXPECT_TRUE(osd.contains("Link Cable Connected")) << osd;

    close(fd);
    for (u32 j = 0; j < System::MASTER_CLOCK / 100 && !osd.contains("Link Cable Disconnected"); j++)
      Run(1);
    EXPECT_TRUE(osd.contains("Link Cable Disconnected")) << osd;
  }
}

TEST_F(SIOLinkTest, SystemResetDropsLinkBeforeChangingLines)
{
  LinkMessage hello;
  int fd;
  ASSERT_NO_FATAL_FAILURE(StartServerAndConnect(1000, &fd, &hello));

  // Turn our lines off, and let the server run for long enough to see it.
  const std::array<LinkMessage, 3> messages = {{
    {.time = 0, .delay = 0, .type = MSG_HELLO_ACK, .data = hello.data, .pad = 0, .lookahead = 0},
    {.time = 0, .delay = hello.lookahead, .type = MSG_LINES, .data = 0, .pad = 0, .lookahead = hello.lookahead},
    {.time = hello.lookahead * 100, .delay = 0, .type = MSG_TIME, .data = 0, .pad = 0, .lookahead = hello.lookahead},
  }};
  ASSERT_EQ(send(fd, messages.data(), sizeof(messages), 0), static_cast<ssize_t>(sizeof(messages)));
  for (u32 i = 0; i < hello.lookahead * 50 && (Status() & SR_DSR); i++)
    Run(1);
  ASSERT_EQ(Status() & SR_DSR, 0u);

  // DSR goes back on when the link is dropped, which shouldn't raise an IRQ after the reset.
  Configure(MODE_8N1_X16, BAUD_117600, CR_DEFAULT | CR_DSRIEN);
  TakeIRQ();
  CPU::g_state.pending_ticks = 0;
  TimingEvents::Reset();
  InterruptController::Reset();
  SIO::Reset();
  EXPECT_FALSE(TakeIRQ());
  EXPECT_EQ(Status() & (SR_DSR | SR_CTS | SR_IRQ), SR_DSR | SR_CTS);

  // Time never goes backwards, and the connection is closed.
  u64 last_time = 0;
  LinkMessage msg;
  ssize_t size;
  while ((size = recv(fd, &msg, sizeof(msg), MSG_WAITALL)) == static_cast<ssize_t>(sizeof(msg)))
  {
    EXPECT_GE(msg.time, last_time);
    EXPECT_LT(msg.time, static_cast<u64>(System::MASTER_CLOCK));
    last_time = msg.time;
  }
  EXPECT_EQ(size, 0);
  close(fd);
}

TEST_F(SIOLinkTest, LoadingStateWhileLinkedSendsHeldByte)
{
  static constexpr auto do_state = [](StateWrapper& sw) {
    ASSERT_TRUE(SIO::DoState(sw));
    ASSERT_TRUE(TimingEvents::DoState(sw));
    if (sw.IsReading())
      SIO::RescheduleAfterStateLoad();
  };

  StartSIO(SIOLinkMode::Loopback);
  Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN);
  SIO::WriteRegister(REG_DATA, 0x42);
  std::array<u8, 4096> data = {};
  StateWrapper writer(std::span<u8>(data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
  do_state(writer);
  SIO::Shutdown();

  LinkMessage hello;
  int fd;
  ASSERT_NO_FATAL_FAILURE(StartServerAndConnect(1000, &fd, &hello));
  const LinkMessage ack = {.type = MSG_HELLO_ACK, .data = hello.data};
  ASSERT_EQ(send(fd, &ack, sizeof(ack), 0), static_cast<ssize_t>(sizeof(ack)));
  u8 dummy;
  for (u32 i = 0; i < System::MASTER_CLOCK / 100 && recv(fd, &dummy, sizeof(dummy), MSG_PEEK | MSG_DONTWAIT) < 0; i++)
    Run(1);
  ASSERT_EQ(recv(fd, &dummy, sizeof(dummy), MSG_PEEK | MSG_DONTWAIT), 1);

  // Loading drops the link, which turns CTS on. The byte has to be timed from the loaded tick counter.
  StateWrapper reader(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
  do_state(reader);
  EXPECT_EQ(Status() & (SR_CTS | SR_TXRDY | SR_TXIDLE), SR_CTS | SR_TXRDY);
  Run(FRAME_TICKS);
  EXPECT_EQ(Status() & (SR_TXRDY | SR_TXIDLE), SR_TXRDY | SR_TXIDLE);
  close(fd);
}

TEST_F(SIOLinkTest, LoweringLatencyNeverBreaksPromise)
{
  static constexpr u32 OVERSHOOT_TICKS = 40;

  LinkMessage hello;
  int fd;
  ASSERT_NO_FATAL_FAILURE(StartServerAndConnect(10000, &fd, &hello));
  const LinkMessage ack = {.type = MSG_HELLO_ACK, .data = hello.data};
  ASSERT_EQ(send(fd, &ack, sizeof(ack), 0), static_cast<ssize_t>(sizeof(ack)));

  LinkMessage msg;
  for (u32 i = 0; i < System::MASTER_CLOCK / 100 && recv(fd, &msg, sizeof(msg), MSG_PEEK | MSG_DONTWAIT) < 0; i++)
  {
    Run(1);
  }
  ASSERT_EQ(recv(fd, &msg, sizeof(msg), MSG_PEEK | MSG_DONTWAIT), static_cast<ssize_t>(sizeof(msg)));

  // We haven't sent our time, so the server has to wait for us after one lookahead. Stop just before that.
  const GlobalTicks horizon = Now() - msg.time + hello.lookahead;
  Configure(MODE_8N1_X16, BAUD_117600, CR_TXEN | CR_RXEN);
  ChangeLatency(120);
  while (Now() < horizon - 1)
    Run(1);

  // The CPU runs past the horizon and changes a line, before the event which waits for us runs.
  CPU::AddPendingTicks(OVERSHOOT_TICKS + 1);
  SIO::WriteRegister(REG_CTRL, CR_TXEN | CR_RXEN | CR_RTS);
  std::thread peer([fd, &hello]() {
    usleep(5000);
    const LinkMessage time_msg = {.time = hello.lookahead, .type = MSG_TIME, .lookahead = hello.lookahead};
    send(fd, &time_msg, sizeof(time_msg), 0);
  });
  TimingEvents::RunEvents();
  peer.join();
  SIO::WriteRegister(REG_DATA, 0x55);
  SIO::Shutdown();

  // Nothing can take effect sooner than what has already been promised.
  u64 promised_time = 0;
  u32 count = 0;
  while (recv(fd, &msg, sizeof(msg), MSG_WAITALL) == static_cast<ssize_t>(sizeof(msg)))
  {
    EXPECT_GE(msg.time + msg.delay, promised_time) << "message " << count;
    EXPECT_GE(msg.time + msg.lookahead, promised_time) << "message " << count;
    promised_time = msg.time + msg.lookahead;
    count++;
  }
  EXPECT_GT(count, 3u);
  close(fd);
}

namespace {

class SIORawTest : public SIOLinkTest
{
protected:
  void SetUp() override
  {
    SIOLinkTest::SetUp();
    Log::RegisterCallback(&LogCallback, &m_log);
    g_settings.sio_link_address = "127.0.0.1";
    g_settings.sio_link_port = static_cast<u16>(20000 + (getpid() % 20000));
    StartSIO(SIOLinkMode::RawServer);
    ASSERT_TRUE(SIO::IsLinkCableActive());
    Configure();
  }

  void TearDown() override
  {
    for (const int fd : m_sockets)
      close(fd);
    SIOLinkTest::TearDown();
    Log::UnregisterCallback(&LogCallback, &m_log);
  }

  static void LogCallback(void* param, Log::MessageCategory, const char*, std::string_view message)
  {
    static_cast<std::string*>(param)->append(message).push_back('\n');
  }

  /// Connects a client, and lets the server accept it.
  int Connect(int recv_buffer_size = 0)
  {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    m_sockets.push_back(fd);
    const timeval timeout = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (recv_buffer_size > 0)
      setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recv_buffer_size, sizeof(recv_buffer_size));

    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(g_settings.sio_link_port);
    m_log.clear();
    EXPECT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)), 0);
    for (u32 i = 0; i < 500 && !m_log.contains("Raw TCP Client Connected") && !m_log.contains("Rejecting client"); i++)
    {
      Run(IDLE_EVENT_TICKS);
      usleep(1000);
    }
    return fd;
  }

  void Close(int fd)
  {
    std::erase(m_sockets, fd);
    close(fd);
    Run(POLL_TICKS * 2);
  }

  static void Send(int fd, std::string_view data)
  {
    EXPECT_EQ(send(fd, data.data(), data.size(), 0), static_cast<ssize_t>(data.size()));
  }

  static std::string Receive(int fd, size_t size)
  {
    std::string ret(size, '\0');
    const ssize_t received = recv(fd, ret.data(), size, MSG_WAITALL);
    ret.resize(static_cast<size_t>(std::max<ssize_t>(received, 0)));
    return ret;
  }

  static constexpr u32 POLL_TICKS = System::MASTER_CLOCK / 1000;

  std::vector<int> m_sockets;
  std::string m_log;
};

} // namespace

TEST_F(SIORawTest, BytesAreUnmodified)
{
  const int fd = Connect();

  // Nothing is sent until the game does, and every value is passed on.
  u8 value;
  EXPECT_EQ(recv(fd, &value, sizeof(value), MSG_DONTWAIT), -1);

  std::string data;
  for (u32 i = 0; i < 256; i++)
    data.push_back(static_cast<char>(i));

  for (const char ch : data)
  {
    SIO::WriteRegister(REG_DATA, static_cast<u8>(ch));
    Run(FRAME_TICKS);
  }
  EXPECT_EQ(Receive(fd, data.size()), data);

  Send(fd, data);
  std::string received;
  while (received.size() < data.size() && RunUntilReceived() >= 0)
    received.push_back(static_cast<char>(ReadByte()));
  EXPECT_EQ(received, data);
}

TEST_F(SIORawTest, ReceivedBytesArePaced)
{
  const int fd = Connect();
  Send(fd, "0123456789ABCDEF");
  ASSERT_GE(RunUntilReceived(), 0);
  EXPECT_EQ(ReadByte(), '0');
  for (const char ch : std::string_view("1234"))
  {
    EXPECT_EQ(RunUntilReceived(), FRAME_TICKS);
    EXPECT_EQ(ReadByte(), ch);
  }

  // The rest is kept until there is space in the FIFO.
  Run(FRAME_TICKS * 20);
  EXPECT_EQ(Status() & SR_OVERRUN, 0u);
  for (const char ch : std::string_view("56789ABCDEF"))
  {
    ASSERT_TRUE((Status() & SR_RXRDY) || RunUntilReceived() >= 0);
    EXPECT_EQ(ReadByte(), ch);
  }
}

TEST_F(SIORawTest, NoGapsBetweenReads)
{
  // More than the receive buffer holds, so it takes several reads.
  const int fd = Connect();
  Send(fd, std::string(600, 'A'));
  ASSERT_GE(RunUntilReceived(), 0);
  ReadByte();
  for (u32 i = 1; i < 600; i++)
  {
    ASSERT_EQ(RunUntilReceived(), FRAME_TICKS) << "byte " << i;
    ReadByte();
  }
}

TEST_F(SIORawTest, DataIsKeptUntilReceiverIsEnabled)
{
  const int fd = Connect();
  SIO::WriteRegister(REG_CTRL, CR_TXEN);
  Send(fd, "AB");
  Run(POLL_TICKS * 4);
  EXPECT_EQ(Status() & SR_RXRDY, 0u);

  SIO::WriteRegister(REG_CTRL, CR_DEFAULT);
  ASSERT_GE(RunUntilReceived(), 0);
  EXPECT_EQ(ReadByte(), 'A');
  ASSERT_GE(RunUntilReceived(), 0);
  EXPECT_EQ(ReadByte(), 'B');
}

TEST_F(SIORawTest, SlowClientTurnsCTSOff)
{
  const int fd = Connect(4096);

  // The fastest rate, otherwise filling up the socket buffers would take forever.
  Configure(0x4D, 1);
  std::string sent;
  for (u32 i = 0; i < 20000000 && (Status() & SR_CTS); i++)
  {
    if (Status() & SR_TXRDY)
    {
      sent.push_back(static_cast<char>(i * 7));
      SIO::WriteRegister(REG_DATA, static_cast<u8>(sent.back()));
    }
    Run(10);
  }
  ASSERT_EQ(Status() & (SR_CTS | SR_TXRDY), 0u);
  EXPECT_NE(Status() & SR_DSR, 0u);

  // This one has to wait.
  sent.push_back('!');
  SIO::WriteRegister(REG_DATA, '!');
  Run(POLL_TICKS * 4);
  EXPECT_EQ(Status() & (SR_CTS | SR_TXIDLE), 0u);

  std::string received;
  std::array<char, 4096> buffer;
  for (u32 i = 0; i < 100000 && received.size() < sent.size(); i++)
  {
    const ssize_t size = recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (size > 0)
      received.append(buffer.data(), static_cast<size_t>(size));
    else
      usleep(100);
    Run(1000);
  }
  EXPECT_NE(Status() & SR_CTS, 0u);
  EXPECT_TRUE(received == sent) << received.size() << " of " << sent.size() << " bytes";
}

TEST_F(SIORawTest, OneClientAtATime)
{
  const int first = Connect();
  const int second = Connect();

  static constexpr std::string_view busy_message = "Another client is already connected.\r\n";
  EXPECT_EQ(Receive(second, 100), busy_message);

  SIO::WriteRegister(REG_DATA, 'A');
  Run(FRAME_TICKS);
  EXPECT_EQ(Receive(first, 1), "A");

  // Sending without a client isn't an error, and the next one doesn't see any of it, nor what the last one left.
  Send(first, "0123456789ABCDEF");
  Run(POLL_TICKS * 2);
  Close(first);
  SIO::WriteRegister(REG_CTRL, CR_TXEN);
  SIO::WriteRegister(REG_CTRL, CR_DEFAULT);
  SIO::WriteRegister(REG_DATA, 'B');
  Run(FRAME_TICKS * 2);
  EXPECT_EQ(Status() & (SR_DSR | SR_CTS | SR_TXIDLE), SR_DSR | SR_CTS | SR_TXIDLE);

  const int third = Connect();
  SIO::WriteRegister(REG_CTRL, CR_TXEN);
  SIO::WriteRegister(REG_CTRL, CR_DEFAULT);
  SIO::WriteRegister(REG_DATA, 'C');
  Send(third, "D");
  ASSERT_GE(RunUntilReceived(), 0);
  EXPECT_EQ(ReadByte(), 'D');
  EXPECT_EQ(Receive(third, 1), "C");
}

TEST_F(SIORawTest, DataIsDeliveredAfterClientDisconnects)
{
  // e.g. piping a file through netcat. This is more than the receive buffer holds.
  std::string data;
  for (u32 i = 0; i < 1024; i++)
    data.push_back(static_cast<char>(i * 7));

  const int fd = Connect();
  SIO::WriteRegister(REG_CTRL, CR_TXEN);
  Send(fd, data);
  Close(fd);
  Run(POLL_TICKS * 4);

  SIO::WriteRegister(REG_CTRL, CR_DEFAULT);
  for (const char ch : data)
  {
    ASSERT_TRUE((Status() & SR_RXRDY) || RunUntilReceived() >= 0);
    EXPECT_EQ(ReadByte(), static_cast<u8>(ch));
  }
}

TEST_F(SIORawTest, ConnectionSurvivesReset)
{
  const int fd = Connect();
  CPU::g_state.pending_ticks = 0;
  TimingEvents::Reset();
  InterruptController::Reset();
  SIO::Reset();
  Configure();

  Send(fd, "A");
  ASSERT_GE(RunUntilReceived(), 0);
  EXPECT_EQ(ReadByte(), 'A');
  SIO::WriteRegister(REG_DATA, 'B');
  Run(FRAME_TICKS);
  EXPECT_EQ(Receive(fd, 1), "B");
}

#endif
