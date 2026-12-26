// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "sio.h"
#include "bus.h"
#include "cpu_core.h"
#include "host.h"
#include "interrupt_controller.h"
#include "performance_counters.h"
#include "settings.h"
#include "system.h"
#include "system_private.h"
#include "timing_event.h"

#include "util/imgui_manager.h"
#include "util/sockets.h"
#include "util/state_wrapper.h"
#include "util/translation.h"

#include "common/bitfield.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/log.h"
#include "common/small_string.h"
#include "common/timer.h"

#include "IconsEmoji.h"
#include "IconsFontAwesome.h"
#include "fmt/format.h"
#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

LOG_CHANNEL(SIO);

// The link cable is emulated with conservative synchronization. Each side sends timestamped events: a byte arrives
// when its stop bit has been sent, and line changes (DTR/RTS/BRK) arrive after a fixed delay, the "lookahead". As
// nothing the peer does can affect us sooner than that, we are free to run until the peer's last reported time plus
// the lookahead, and only have to wait for it when we get there. Time messages are sent regularly so the peer can
// keep running when there is no other traffic. Throughput is bounded by lookahead / one-way latency, so the
// lookahead has to be larger than the time it takes a message to reach the peer.
//
// The server decides the lookahead, and can change it while linked. Every message has the sender's current lookahead,
// which the client follows. It can go up at any time, but has to come down slowly, since nothing can take effect
// sooner than what the peer has already been promised, or overtake what was sent before it.
//
// The raw TCP server has none of this. Bytes are passed on as they are, so anything that can open a socket can be used
// as a terminal, and when they arrive depends on the host.
//
// Connections are made by the socket multiplexer's worker thread. After that, the core thread reads from the socket
// directly, and spins on it while waiting for the peer, so most messages are picked up without anything having to be
// woken up. The worker sleeps in epoll_wait()/WSAPoll(), so receiving on it would mean that every message has to wake
// it first, even when the core thread is spinning. If the core thread is asleep too, that's a second wakeup.
//
// One-way latency of 16 byte messages between two processes, measured with a standalone prototype of both designs
// (half of the round trip time, 40000 round trips, loopback TCP, Linux 7.2, 8 threads):
//
//                                            median    99%        99.9%
//   recv() on core thread, 200us spin        2.9us     9-11us     44-48us
//   recv() on core thread, no spin           47us      76-79us    120-124us
//   worker thread, 200us spin                51us      95-111us   188-199us
//   worker thread, no spin                   96us      156-158us  206-239us
//
// The worker would use up almost half of the default lookahead in the median case, and all of it at around the 99th
// percentile. Some games need a lookahead of 30us, which is less than a single wakeup.

namespace SIO {

static void TransmitEvent(void* param, TickCount ticks);
static void LinkEvent(void* param, TickCount ticks);

namespace {

enum : u32
{
  RX_FIFO_SIZE = 8,

  LINK_PROTOCOL_MAGIC = 0x4F495344, // DSIO
  LINK_PROTOCOL_VERSION = 2,

  // How often to check on a connection which isn't linked yet, or for data from a raw TCP client.
  LINK_POLL_TICKS = System::MASTER_CLOCK / 1000,

  // A peer that floods us with events is broken.
  MAX_PENDING_LINK_EVENTS = 4096,

  // The lookahead comes down by one tick for every this many ticks, so bytes arrive slightly closer together.
  LINK_LOOKAHEAD_DECREASE_INTERVAL = 16,

  MIN_LINK_LOOKAHEAD = 2,
};

// Spin for this long when waiting for the peer, before sleeping in the kernel, which adds latency.
static constexpr float LINK_SPIN_TIME_MS = 0.2f;

// Process host messages when the peer has been gone for this long (e.g. paused), so we can be paused/shut down too.
static constexpr float LINK_PUMP_MESSAGES_AFTER_MS = 100.0f;
static constexpr float LINK_PUMP_MESSAGES_INTERVAL_MS = 16.0f;

// Drop peers which connect but don't complete the handshake, otherwise they'd keep everyone else out.
static constexpr float LINK_HANDSHAKE_TIMEOUT_MS = 5000.0f;

// Don't hammer a server that isn't there yet.
static constexpr float LINK_CONNECT_RETRY_INTERVAL_MS = 1000.0f;

// How often the transfer rates on the OSD are updated.
static constexpr float LINK_STATS_UPDATE_INTERVAL_MS = 1000.0f;

static constexpr const char* LINK_OSD_KEY = "SIOLink";
static constexpr const char* LINK_WAITING_OSD_KEY = "SIOLinkWaiting";

union SIO_CTRL
{
  u16 bits;

  BitField<u16, bool, 0, 1> TXEN;
  BitField<u16, bool, 1, 1> DTROUTPUT;
  BitField<u16, bool, 2, 1> RXEN;
  BitField<u16, bool, 3, 1> TXOUTPUT;
  BitField<u16, bool, 4, 1> ACK;
  BitField<u16, bool, 5, 1> RTSOUTPUT;
  BitField<u16, bool, 6, 1> RESET;
  BitField<u16, u8, 8, 2> RXIMODE;
  BitField<u16, bool, 10, 1> TXINTEN;
  BitField<u16, bool, 11, 1> RXINTEN;
  BitField<u16, bool, 12, 1> DSRINTEN;

  // Acknowledge and reset are write-only, bits 13-15 always read as zero.
  static constexpr u16 READ_MASK = 0b00011111'10101111;
};

union SIO_STAT
{
  u32 bits;

  BitField<u32, bool, 0, 1> TXRDY;
  BitField<u32, bool, 1, 1> RXFIFONEMPTY;
  BitField<u32, bool, 2, 1> TXIDLE;
  BitField<u32, bool, 3, 1> RXPARITY;
  BitField<u32, bool, 4, 1> RXFIFOOVERRUN;
  BitField<u32, bool, 5, 1> RXBADSTOPBIT;
  BitField<u32, bool, 6, 1> RXINPUTLEVEL;
  BitField<u32, bool, 7, 1> DSRINPUTLEVEL;
  BitField<u32, bool, 8, 1> CTSINPUTLEVEL;
  BitField<u32, bool, 9, 1> INTR;
  BitField<u32, u32, 11, 15> TMR;

  // Only the error and interrupt flags are stored, the rest comes from the transmitter/receiver state.
  static constexpr u32 STORED_MASK = (1u << 3) | (1u << 4) | (1u << 5) | (1u << 9);
};

union SIO_MODE
{
  u16 bits;

  BitField<u16, u8, 0, 2> reload_factor;
  BitField<u16, u8, 2, 2> character_length;
  BitField<u16, bool, 4, 1> parity_enable;
  BitField<u16, u8, 5, 1> parity_type;
  BitField<u16, u8, 6, 2> stop_bit_length;

  static constexpr u16 WRITE_MASK = 0b00000000'11111111;
};

enum class LinkState : u8
{
  Disabled,
  Loopback,
  Waiting,
  Handshaking,
  Linked,
  Raw,
};

enum class LinkMessageType : u8
{
  Hello,
  HelloAck,
  Time,
  Lines,
  Byte,
  Busy,
};

enum : u8
{
  LINES_DTR = (1u << 0),
  LINES_RTS = (1u << 1),
  LINES_BRK = (1u << 2),
};

#pragma pack(push, 1)
struct LinkMessage
{
  u64 time;  // Sender's link time when the message was sent. Magic number for hello.
  u32 delay; // The event takes effect this many ticks after time.
  LinkMessageType type;
  u8 data;
  u16 pad;
  u32 lookahead; // Nothing sent from now on takes effect sooner than this many ticks after time.

  static LinkMessage Create(LinkMessageType type, u8 data, u64 time = 0, u32 delay = 0, u32 lookahead = 0)
  {
    return {.time = time, .delay = delay, .type = type, .data = data, .pad = 0, .lookahead = lookahead};
  }
};
#pragma pack(pop)
static_assert(sizeof(LinkMessage) == 20);

struct PendingLinkEvent
{
  GlobalTicks time;
  LinkMessageType type;
  u8 data;
};

class LinkSocket final : public BufferedStreamSocket
{
public:
  using BufferedStreamSocket::BufferedStreamSocket;

protected:
  void OnConnected() override;
  void OnDisconnected(const Error& error) override;
  void OnRead() override;
};

struct SIOState
{
  // Memory save states copy everything up to dsr_input as a block, so it has to be plain data.
  GlobalTicks baud_timer_start = 0; // When the baud rate was last written, which reloads the timer.

  SIO_STAT stat = {};
  SIO_CTRL ctrl = {};
  SIO_MODE mode = {};
  u16 baud_rate = 0;

  // Incoming data is written to all unused entries, so empty reads return the last byte a few times.
  std::array<u8, RX_FIFO_SIZE> rx_fifo = {};
  u8 rx_fifo_pos = 0;
  u8 rx_fifo_count = 0;

  // Holding register (DR), and the shift register for the byte being sent.
  u8 tx_holding = 0;
  u8 tx_shift = 0;
  bool tx_holding_full = false;
  bool tx_shifting = false;
  bool tx_latched_txen = false;

  // Remote line levels. Without a cable, both inputs read as on.
  bool dsr_input = true;
  bool cts_input = true;
  bool rx_input_inverted = false;
  u8 sent_lines = 0;

  LinkState link_state = LinkState::Disabled;
  bool link_waiting_osd = false;
  bool link_connecting_osd = false;
  u32 link_lookahead = 0;
  u32 link_target_lookahead = 0;
  u32 link_recv_size = 0;
  u32 raw_recv_pos = 0; // Next byte in the receive buffer to pass on from a raw TCP client.
  Timer::Value link_handshake_timeout_time = 0;
  GlobalTicks link_epoch = 0;
  GlobalTicks link_horizon = 0; // Nothing from the peer can affect us before this.
  GlobalTicks link_last_send_time = 0;
  std::vector<PendingLinkEvent> pending_events;

  // Totals since the process was started.
  u32 bytes_sent = 0;
  u32 bytes_received = 0;
  Timer::Value wait_time = 0;

  // Rates for the OSD, and the totals when they were last updated. Only used by the video thread.
  u32 stats_bytes_sent = 0;
  u32 stats_bytes_received = 0;
  Timer::Value stats_wait_time = 0;
  Timer::Value stats_update_time = 0;
  float stats_transmit_rate = 0.0f;
  float stats_receive_rate = 0.0f;
  float stats_wait_percent = 0.0f;

  TimingEvent tx_event{"SIO Transmit", 1, 1, &SIO::TransmitEvent, nullptr};
  TimingEvent link_event{"SIO Link", 1, 1, &SIO::LinkEvent, nullptr};

  // The socket is still connecting if it's set while waiting for a peer.
  std::shared_ptr<ListenSocket> listen_socket;
  std::shared_ptr<LinkSocket> socket;
  SocketAddress server_address;       // Stored so that we don't need to keep looking up when trying to connect.
  Timer::Value link_connect_time = 0; // When to give up on the current attempt to connect, and try again.

  std::array<u8, 256> link_recv_buffer = {};
};

} // namespace

static GlobalTicks GetCurrentTicks();
static TickCount GetBitTicks();
static TickCount GetFrameTicks();
static u8 GetCharacterMask();
static u32 GetBaudTimer();
static u32 GetStatus();

static void SoftReset();
static void CatchUp();
static void UpdateIRQ();

static void TryStartTransmit();
static void ReceiveByte(u8 value);
static void UpdateLineOutputs();
static void SetLineInputs(u8 lines);

static u32 GetConfiguredLookahead();
static u32 GetLatencyMicroseconds(u32 lookahead);
static void CreateLink();
static void DestroyLink(std::string reason);
static void DropLink(std::string reason);
static void EstablishLink(GlobalTicks now);
static void OnLinkLost(std::string reason);
static void OnConnectFailed(const Error& error);
static bool IsLinkServer();
static bool OpenSockets(Error* error);
static void CloseSockets();
static void ConnectToServer();
static void OnSocketConnected(std::shared_ptr<LinkSocket> socket);
static void OnSocketDisconnected(const LinkSocket* socket, const Error& error);
static void RejectClient(LinkSocket* socket);
static void WriteToSocket(const void* data, size_t size);
static size_t ReadFromSocket(void* data, size_t size);
static void OnRawClientConnected();
static void UpdateRawConnection();
static void ReceiveRawByte();
static void SendLinkMessage(LinkMessageType type, u8 data, u32 min_delay);
static void ReceiveLinkMessages(GlobalTicks now);
static void HandleLinkMessage(const LinkMessage& msg, GlobalTicks now);
static void QueueLinkEvent(GlobalTicks time, LinkMessageType type, u8 data);
static void DeliverLinkEvents(GlobalTicks now);
static void WaitForPeer(GlobalTicks now);
static void UpdateLinkEvent();

static constexpr std::array<u32, 4> s_mul_factors = {{0, 1, 16, 64}};

ALIGN_TO_CACHE_LINE static SIOState s_state;

} // namespace SIO

void SIO::Initialize()
{
  Reset();
  CreateLink();
}

void SIO::Shutdown()
{
  // Don't display anything. OSD messages have already been cleared, so it would show up when the next system starts.
  DestroyLink({});
  s_state.tx_event.Deactivate();
}

void SIO::Reset()
{
  // The tick counter goes back to zero, so the link has to be set up again. Drop it before the line outputs change,
  // because we can't send valid timestamps anymore. Losing the peer changes the inputs, which shouldn't raise an IRQ.
  s_state.ctrl.bits = 0;
  DropLink(TRANSLATE_STR("SIO", "The system was reset."));

  SoftReset();
  s_state.rx_fifo.fill(0);
  s_state.rx_fifo_pos = 0;
  s_state.tx_latched_txen = false;
  s_state.baud_timer_start = 0;
  s_state.pending_events.clear();
  UpdateLinkEvent();
}

void SIO::UpdateSettings(const Settings& old_settings)
{
  if (g_settings.sio_link_mode == old_settings.sio_link_mode &&
      g_settings.sio_link_address == old_settings.sio_link_address &&
      g_settings.sio_link_port == old_settings.sio_link_port)
  {
    // This doesn't need a new connection. The client uses the server's latency, so its own setting is ignored.
    if (g_settings.sio_link_mode != SIOLinkMode::Client)
      s_state.link_target_lookahead = GetConfiguredLookahead();

    return;
  }

  DestroyLink(TRANSLATE_STR("SIO", "The connection was closed."));
  CreateLink();
}

bool SIO::IsLinkCableActive()
{
  return (s_state.link_state != LinkState::Disabled && s_state.link_state != LinkState::Loopback);
}

bool SIO::IsLinkServer()
{
  return static_cast<bool>(s_state.listen_socket);
}

bool SIO::IsLinkConnected()
{
  // NOTE: Racey read, but it doesn't matter if this is slightly out of date.
  const LinkState link_state = s_state.link_state;
  return (link_state == LinkState::Linked || link_state == LinkState::Raw);
}

void SIO::GetLinkStats(PerformanceStatList& stats)
{
  // NOTE: Racey reads, but it doesn't matter if these are slightly out of date.
  const Timer::Value current_time = Timer::GetCurrentValue();
  const Timer::Value elapsed_time = current_time - s_state.stats_update_time;
  if (elapsed_time >= Timer::ConvertMillisecondsToValue(LINK_STATS_UPDATE_INTERVAL_MS))
  {
    const u32 bytes_sent = s_state.bytes_sent;
    const u32 bytes_received = s_state.bytes_received;
    const Timer::Value wait_time = s_state.wait_time;
    const float elapsed_seconds = static_cast<float>(Timer::ConvertValueToSeconds(elapsed_time));
    s_state.stats_transmit_rate = static_cast<float>(bytes_sent - s_state.stats_bytes_sent) / elapsed_seconds;
    s_state.stats_receive_rate = static_cast<float>(bytes_received - s_state.stats_bytes_received) / elapsed_seconds;
    s_state.stats_wait_percent = static_cast<float>(static_cast<double>(wait_time - s_state.stats_wait_time) * 100.0 /
                                                    static_cast<double>(elapsed_time));
    s_state.stats_bytes_sent = bytes_sent;
    s_state.stats_bytes_received = bytes_received;
    s_state.stats_wait_time = wait_time;
    s_state.stats_update_time = current_time;
  }

  stats.emplace_back("SIO TX", TinyString::from_format(
                                 "{}/s", Host::FormatByteSize(static_cast<u64>(s_state.stats_transmit_rate), true)));
  stats.emplace_back("SIO RX", TinyString::from_format(
                                 "{}/s", Host::FormatByteSize(static_cast<u64>(s_state.stats_receive_rate), true)));
  if (s_state.link_state == LinkState::Linked)
  {
    stats.emplace_back("Link", TinyString::from_format("{} \u00B5s", GetLatencyMicroseconds(s_state.link_lookahead)));
    stats.emplace_back("Wait", TinyString::from_format("{:.0f}%", s_state.stats_wait_percent));
  }
}

bool SIO::DoState(StateWrapper& sw)
{
  sw.Do(&s_state.ctrl.bits);
  sw.Do(&s_state.stat.bits);
  sw.Do(&s_state.mode.bits);
  sw.Do(&s_state.baud_rate);

  if (sw.GetVersion() >= 110) [[likely]]
  {
    sw.Do(&s_state.rx_fifo);
    sw.Do(&s_state.rx_fifo_pos);
    sw.Do(&s_state.rx_fifo_count);
    sw.Do(&s_state.tx_holding);
    sw.Do(&s_state.tx_shift);
    sw.Do(&s_state.tx_holding_full);
    sw.Do(&s_state.tx_shifting);
    sw.Do(&s_state.tx_latched_txen);
    sw.Do(&s_state.baud_timer_start);
  }
  else if (sw.IsReading())
  {
    s_state.rx_fifo.fill(0);
    s_state.rx_fifo_pos = 0;
    s_state.rx_fifo_count = 0;
    s_state.tx_holding_full = false;
    s_state.tx_shifting = false;
    s_state.tx_latched_txen = false;
    s_state.baud_timer_start = 0;
  }

  if (sw.IsReading())
  {
    s_state.stat.bits &= SIO_STAT::STORED_MASK;
    s_state.rx_fifo_pos &= (RX_FIFO_SIZE - 1);
    s_state.rx_fifo_count = std::min<u8>(s_state.rx_fifo_count, RX_FIFO_SIZE);

    // The timing events restore the transmit timing.
    if (s_state.tx_shifting)
      s_state.tx_event.SetPeriodAndSchedule(GetFrameTicks());
    else
      s_state.tx_event.Deactivate();

    // Link events belong to the peer's timeline.
    s_state.pending_events.clear();
  }

  return !sw.HasError();
}

bool SIO::DoMemoryState(StateWrapper& sw)
{
  sw.DoBytes(&s_state, OFFSETOF(SIOState, dsr_input));

  if (sw.IsReading())
  {
    // The timing events restore the transmit timing.
    if (s_state.tx_shifting)
      s_state.tx_event.SetPeriodAndSchedule(GetFrameTicks());
    else
      s_state.tx_event.Deactivate();

    // Link events belong to the peer's timeline.
    s_state.pending_events.clear();
  }

  return !sw.HasError();
}

void SIO::RescheduleAfterStateLoad()
{
  // Changing the lines can start sending a byte, so this can't be done until the tick counter has been loaded.
  if (s_state.link_state == LinkState::Loopback)
  {
    s_state.sent_lines = 0xFF;
    UpdateLineOutputs();
  }
  else
  {
    // The tick counter has jumped, so the link has to be set up again.
    DropLink(TRANSLATE_STR("SIO", "A save state was loaded."));
  }

  // CTS may have been off when the state was saved, but on now.
  TryStartTransmit();
  UpdateIRQ();

  // The link event may not be in the state, in which case its timing is from before the load.
  UpdateLinkEvent();
}

GlobalTicks SIO::GetCurrentTicks()
{
  return TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks();
}

TickCount SIO::GetBitTicks()
{
  // A reload factor of zero stops the baud rate timer.
  const u32 factor = s_mul_factors[s_state.mode.reload_factor];
  if (factor == 0)
    return 0;

  return static_cast<TickCount>(std::max<u32>((s_state.baud_rate * factor) & ~u32(1), factor));
}

TickCount SIO::GetFrameTicks()
{
  // Start bit, 5-8 data bits, optional parity, and 1/1.5/2 stop bits. Counted in half bits for the 1.5 case.
  static constexpr std::array<u32, 4> stop_half_bits = {{2, 2, 3, 4}};
  const u32 half_bits = (1u + 5u + s_state.mode.character_length + BoolToUInt32(s_state.mode.parity_enable)) * 2u +
                        stop_half_bits[s_state.mode.stop_bit_length];
  return static_cast<TickCount>((static_cast<u32>(GetBitTicks()) * half_bits) / 2u);
}

u8 SIO::GetCharacterMask()
{
  return static_cast<u8>(0xFFu >> (3u - s_state.mode.character_length));
}

u32 SIO::GetBaudTimer()
{
  // Counts down from half of the baud rate register, and reloads when it reaches zero. Unlike SIO0, the reload value
  // isn't multiplied by the factor, instead it reloads that many times more often per bit.
  const u32 reload = s_state.baud_rate / 2u;
  if (reload == 0 || s_mul_factors[s_state.mode.reload_factor] == 0)
    return 0;

  return reload - static_cast<u32>((GetCurrentTicks() - s_state.baud_timer_start) % reload);
}

u32 SIO::GetStatus()
{
  SIO_STAT stat = s_state.stat;
  stat.TXRDY = !s_state.tx_holding_full && s_state.cts_input;
  stat.RXFIFONEMPTY = (s_state.rx_fifo_count > 0);
  stat.TXIDLE = !s_state.tx_holding_full && !s_state.tx_shifting;
  stat.RXINPUTLEVEL = s_state.rx_input_inverted;
  stat.DSRINPUTLEVEL = s_state.dsr_input;
  stat.CTSINPUTLEVEL = s_state.cts_input;
  stat.TMR = GetBaudTimer();
  return stat.bits;
}

void SIO::SoftReset()
{
  // CR, MR and BR all read back as zero, the error and IRQ flags are cleared, a byte being sent is aborted, and the
  // RX FIFO is emptied. The FIFO contents are kept, they can still be read back.
  s_state.ctrl.bits = 0;
  s_state.mode.bits = 0;
  s_state.baud_rate = 0;
  s_state.stat.bits = 0;
  s_state.rx_fifo_count = 0;
  s_state.tx_holding_full = false;
  s_state.tx_shifting = false;
  s_state.tx_event.Deactivate();
  InterruptController::SetLineState(InterruptController::IRQ::SIO, false);

  UpdateLineOutputs();
}

void SIO::CatchUp()
{
  // The CPU can run slightly past an event before it fires, so bring everything up to date before it's observed.
  s_state.tx_event.InvokeEarly();
  if (!s_state.pending_events.empty())
  {
    const GlobalTicks now = GetCurrentTicks();
    if (s_state.pending_events.front().time <= now)
    {
      DeliverLinkEvents(now);
      UpdateLinkEvent();
    }
  }
}

void SIO::UpdateIRQ()
{
  // The interrupt conditions are levels: acknowledging while one is still true raises the IRQ again.
  if (s_state.stat.INTR)
    return;

  // TX interrupts happen when either TXRDY or TXIDLE is set.
  const bool tx_ready = !s_state.tx_holding_full && (s_state.cts_input || !s_state.tx_shifting);
  if ((s_state.ctrl.TXINTEN && tx_ready) ||
      (s_state.ctrl.RXINTEN && s_state.rx_fifo_count >= (1u << s_state.ctrl.RXIMODE)) ||
      (s_state.ctrl.DSRINTEN && s_state.dsr_input))
  {
    DEBUG_LOG("SIO IRQ raised");
    s_state.stat.INTR = true;
    InterruptController::SetLineState(InterruptController::IRQ::SIO, true);
  }
}

u32 SIO::ReadRegister(u32 offset, u32 read_size)
{
  switch (offset)
  {
    case 0x00: // SIO_DATA
    {
      CatchUp();

      // Up to three more entries can be previewed. 16-bit reads only remove one entry, 32-bit reads remove four.
      u32 res = 0;
      for (u32 i = 0; i < 4; i++)
        res |= ZeroExtend32(s_state.rx_fifo[(s_state.rx_fifo_pos + i) % RX_FIFO_SIZE]) << (i * 8);

      const u32 count = (read_size == 4) ? 4 : 1;
      for (u32 i = 0; i < count; i++)
      {
        // Entries read back as zero after they have been read, once all the copies of the last byte are used up.
        s_state.rx_fifo[s_state.rx_fifo_pos] = 0;
        s_state.rx_fifo_pos = (s_state.rx_fifo_pos + 1) % RX_FIFO_SIZE;
        s_state.rx_fifo_count -= BoolToUInt8(s_state.rx_fifo_count > 0);
      }

      DEBUG_LOG("Read SIO_DATA -> 0x{:08X}", res);
      return res;
    }

    case 0x04: // SIO_STAT
    {
      CatchUp();

      const u32 bits = GetStatus();
      TRACE_LOG("Read SIO_STAT -> 0x{:08X}", bits);
      return bits;
    }

    case 0x08: // SIO_MODE
      return ZeroExtend32(s_state.mode.bits);

    case 0x0A: // SIO_CTRL
      return ZeroExtend32(s_state.ctrl.bits & SIO_CTRL::READ_MASK);

    case 0x0E: // SIO_BAUD
      return ZeroExtend32(s_state.baud_rate);

    [[unlikely]] default:
      ERROR_LOG("Unknown register read: 0x{:X}", offset);
      return UINT32_C(0xFFFFFFFF);
  }
}

void SIO::WriteRegister(u32 offset, u32 value)
{
  switch (offset)
  {
    case 0x00: // SIO_DATA
    {
      DEBUG_LOG("SIO_DATA <- 0x{:02X}", value);
      CatchUp();

      // Writing while the holding register is full overwrites the old value. The current TXEN is latched, and the
      // transfer still starts if TXEN is cleared afterwards.
      s_state.tx_holding = Truncate8(value);
      s_state.tx_holding_full = true;
      s_state.tx_latched_txen = s_state.ctrl.TXEN;
      TryStartTransmit();
      UpdateIRQ();
      return;
    }

    case 0x0A: // SIO_CTRL
    {
      DEBUG_LOG("SIO_CTRL <- 0x{:04X}", value);
      CatchUp();

      s_state.ctrl.bits = Truncate16(value);
      if (s_state.ctrl.RESET)
      {
        SoftReset();
      }
      else
      {
        if (s_state.ctrl.ACK)
        {
          s_state.stat.RXPARITY = false;
          s_state.stat.RXFIFOOVERRUN = false;
          s_state.stat.RXBADSTOPBIT = false;
          s_state.stat.INTR = false;
          InterruptController::SetLineState(InterruptController::IRQ::SIO, false);
          s_state.ctrl.ACK = false;
        }

        if (!s_state.ctrl.RXEN)
          s_state.rx_fifo_count = 0;
      }

      UpdateLineOutputs();
      TryStartTransmit();
      UpdateIRQ();
      return;
    }

    case 0x08: // SIO_MODE
    {
      DEBUG_LOG("SIO_MODE <- 0x{:08X}", value);
      CatchUp();

      // This can start the baud rate timer, with a byte already waiting to be sent.
      s_state.mode.bits = Truncate16(value) & SIO_MODE::WRITE_MASK;
      TryStartTransmit();
      UpdateIRQ();
      return;
    }

    case 0x0E: // SIO_BAUD
    {
      DEBUG_LOG("SIO_BAUD <- 0x{:08X}", value);
      CatchUp();
      s_state.baud_rate = Truncate16(value);
      s_state.baud_timer_start = GetCurrentTicks();
      return;
    }

    [[unlikely]] default:
      ERROR_LOG("Unknown register write: 0x{:X} <- 0x{:08X}", offset, value);
      return;
  }
}

void SIO::TryStartTransmit()
{
  if (s_state.tx_shifting || !s_state.tx_holding_full || !s_state.cts_input ||
      !(s_state.ctrl.TXEN || s_state.tx_latched_txen))
  {
    return;
  }

  const TickCount frame_ticks = GetFrameTicks();
  if (frame_ticks == 0)
    return;

  s_state.tx_shift = s_state.tx_holding;
  s_state.tx_holding_full = false;
  s_state.tx_shifting = true;
  s_state.tx_event.SetPeriodAndSchedule(frame_ticks);

  const u8 value = s_state.tx_shift & GetCharacterMask();
  DEBUG_LOG("Transmitting 0x{:02X} over {} ticks", value, frame_ticks);
  s_state.bytes_sent++;

  // The peer receives the byte once the stop bit has been sent. Nothing can arrive sooner than the lookahead
  // over the link though, so faster rates get some extra latency, but keep their throughput.
  if (s_state.link_state == LinkState::Linked)
  {
    SendLinkMessage(LinkMessageType::Byte, value, static_cast<u32>(frame_ticks));
  }
  else if (s_state.link_state == LinkState::Raw)
  {
    // Stop sending when the client isn't keeping up. CTS goes back on once everything has been sent.
    WriteToSocket(&value, sizeof(value));
    if (s_state.socket->HasUnsentData())
      s_state.cts_input = false;
  }
  else if (g_settings.sio_link_mode == SIOLinkMode::TTY)
  {
    Bus::AddTTYCharacter(static_cast<char>(value));
  }
}

void SIO::TransmitEvent(void* param, TickCount ticks)
{
  s_state.tx_event.Deactivate();
  s_state.tx_shifting = false;

  // With the loopback plug, the receiving end is this port too.
  if (s_state.link_state == LinkState::Loopback)
    ReceiveByte(s_state.tx_shift);

  TryStartTransmit();
  UpdateIRQ();
}

void SIO::ReceiveByte(u8 value)
{
  if (!s_state.ctrl.RXEN)
    return;

  value &= GetCharacterMask();
  DEBUG_LOG("Received 0x{:02X}", value);
  s_state.bytes_received++;

  if (s_state.rx_fifo_count == RX_FIFO_SIZE)
  {
    // The last entry is overwritten when the FIFO is full.
    WARNING_LOG("RX FIFO overrun");
    s_state.rx_fifo[(s_state.rx_fifo_pos + RX_FIFO_SIZE - 1) % RX_FIFO_SIZE] = value;
    s_state.stat.RXFIFOOVERRUN = true;
  }
  else
  {
    for (u32 i = s_state.rx_fifo_count; i < RX_FIFO_SIZE; i++)
      s_state.rx_fifo[(s_state.rx_fifo_pos + i) % RX_FIFO_SIZE] = value;
    s_state.rx_fifo_count++;
  }

  UpdateIRQ();
}

void SIO::UpdateLineOutputs()
{
  const u8 lines = (s_state.ctrl.DTROUTPUT ? LINES_DTR : 0) | (s_state.ctrl.RTSOUTPUT ? LINES_RTS : 0) |
                   (s_state.ctrl.TXOUTPUT ? LINES_BRK : 0);
  if (lines == s_state.sent_lines)
    return;

  s_state.sent_lines = lines;
  if (s_state.link_state == LinkState::Loopback)
    SetLineInputs(lines);
  else if (s_state.link_state == LinkState::Linked)
    SendLinkMessage(LinkMessageType::Lines, lines, 0);
}

void SIO::SetLineInputs(u8 lines)
{
  // Peer's DTR is our DSR, and its RTS is our CTS.
  DEBUG_LOG("Remote lines: DTR={} RTS={} BRK={}", (lines & LINES_DTR) != 0, (lines & LINES_RTS) != 0,
            (lines & LINES_BRK) != 0);
  s_state.dsr_input = (lines & LINES_DTR) != 0;
  s_state.cts_input = (lines & LINES_RTS) != 0;
  s_state.rx_input_inverted = (lines & LINES_BRK) != 0;
  TryStartTransmit();
  UpdateIRQ();
}

u32 SIO::GetConfiguredLookahead()
{
  return std::max<u32>(
    static_cast<u32>((static_cast<u64>(g_settings.sio_link_latency) * System::MASTER_CLOCK) / 1000000u),
    MIN_LINK_LOOKAHEAD);
}

u32 SIO::GetLatencyMicroseconds(u32 lookahead)
{
  return static_cast<u32>((static_cast<u64>(lookahead) * 1000000u + System::MASTER_CLOCK / 2) / System::MASTER_CLOCK);
}

void SIO::CreateLink()
{
  s_state.link_target_lookahead = GetConfiguredLookahead();

  switch (g_settings.sio_link_mode)
  {
    case SIOLinkMode::Loopback:
    {
      INFO_LOG("Loopback plug connected to serial port.");
      s_state.link_state = LinkState::Loopback;
      s_state.sent_lines = 0xFF;
      UpdateLineOutputs();
    }
    break;

    case SIOLinkMode::Server:
    case SIOLinkMode::Client:
    case SIOLinkMode::RawServer:
    {
      const bool is_raw = (g_settings.sio_link_mode == SIOLinkMode::RawServer);

      if (Error error; !OpenSockets(&error))
      {
        CloseSockets();
        ERROR_LOG("Failed to create serial port connection: {}", error.GetDescription());
        Host::AddIconOSDMessage(OSDMessageType::Error, LINK_OSD_KEY, ICON_EMOJI_WARNING,
                                is_raw ? TRANSLATE_STR("SIO", "Raw TCP Server Failed") :
                                         TRANSLATE_STR("SIO", "Link Cable Setup Failed"),
                                error.TakeDescription());
        Host::OnLinkCableStopped();
        break;
      }

      s_state.link_state = LinkState::Waiting;
      if (IsLinkServer())
      {
        Host::AddIconOSDMessage(OSDMessageType::Info, LINK_OSD_KEY, ICON_FA_LINK,
                                is_raw ? TRANSLATE_STR("SIO", "Raw TCP Server Started") :
                                         TRANSLATE_STR("SIO", "Link Cable Server Started"),
                                fmt::format(TRANSLATE_FS("SIO", "Waiting for a connection on {}:{}."),
                                            g_settings.sio_link_address, g_settings.sio_link_port));
      }
      else
      {
        // Replaced when the link is established, or the first attempt fails. No icon displays a spinner.
        Host::AddIconOSDMessage(OSDMessageType::Persistent, LINK_OSD_KEY, "",
                                TRANSLATE_STR("SIO", "Connecting Link Cable"),
                                fmt::format(TRANSLATE_FS("SIO", "Connecting to {}:{}..."), g_settings.sio_link_address,
                                            g_settings.sio_link_port));
        s_state.link_connecting_osd = true;
        ConnectToServer();
      }

      Host::OnLinkCableStarted(g_settings.sio_link_mode);
    }
    break;

    default:
      break;
  }

  UpdateLinkEvent();
}

void SIO::DestroyLink(std::string reason)
{
  DropLink(std::move(reason));
  if (IsLinkCableActive())
  {
    CloseSockets();
    Host::OnLinkCableStopped();
  }

  s_state.link_state = LinkState::Disabled;
  s_state.pending_events.clear();
  s_state.link_event.Deactivate();

  if (s_state.link_connecting_osd)
  {
    Host::RemoveKeyedOSDMessage(LINK_OSD_KEY);
    s_state.link_connecting_osd = false;
  }

  // Without a cable, DSR and CTS read as on.
  SetLineInputs(LINES_DTR | LINES_RTS);
}

void SIO::DropLink(std::string reason)
{
  if (s_state.link_state != LinkState::Handshaking && s_state.link_state != LinkState::Linked)
    return;

  s_state.socket->Close();
  OnLinkLost(std::move(reason));
}

void SIO::EstablishLink(GlobalTicks now)
{
  INFO_LOG("Link cable established, lookahead is {} ticks.", s_state.link_lookahead);

  Host::AddIconOSDMessage(
    OSDMessageType::Info, LINK_OSD_KEY, ICON_FA_LINK, TRANSLATE_STR("SIO", "Link Cable Connected"),
    fmt::format(TRANSLATE_FS("SIO", "{} \u00B5s latency"), GetLatencyMicroseconds(s_state.link_lookahead)));

  s_state.link_connecting_osd = false;
  s_state.link_state = LinkState::Linked;
  s_state.link_epoch = now;
  s_state.link_horizon = now + s_state.link_lookahead;
  s_state.link_last_send_time = now;
  s_state.pending_events.clear();

  // Until the peer's lines arrive, ours stay as they were without a cable.
  s_state.sent_lines = 0xFF;
  UpdateLineOutputs();
}

void SIO::OnLinkLost(std::string reason)
{
  if (s_state.link_state == LinkState::Linked)
  {
    WARNING_LOG("Link cable disconnected.");
    if (!reason.empty())
    {
      Host::AddIconOSDMessage(OSDMessageType::Warning, LINK_OSD_KEY, ICON_FA_LINK_SLASH,
                              TRANSLATE_STR("SIO", "Link Cable Disconnected"), std::move(reason));
    }
  }

  else if (s_state.link_state == LinkState::Raw)
  {
    Host::AddIconOSDMessage(OSDMessageType::Info, LINK_OSD_KEY, ICON_FA_LINK_SLASH,
                            TRANSLATE_STR("SIO", "Raw TCP Client Disconnected"), std::move(reason));
  }

  if (s_state.link_waiting_osd)
  {
    Host::RemoveKeyedOSDMessage(LINK_WAITING_OSD_KEY);
    s_state.link_waiting_osd = false;
  }

  s_state.link_state = LinkState::Waiting;
  s_state.socket.reset();
  s_state.link_recv_size = 0;
  s_state.pending_events.clear();
  SetLineInputs(LINES_DTR | LINES_RTS);
}

void SIO::OnConnectFailed(const Error& error)
{
  DEV_LOG("Failed to connect to link cable server: {}", error.GetDescription());

  // We keep trying, in case the server is started later, but only the first failure is shown.
  if (!s_state.link_connecting_osd)
    return;

  Host::AddIconOSDMessage(OSDMessageType::Error, LINK_OSD_KEY, ICON_EMOJI_WARNING,
                          TRANSLATE_STR("SIO", "Link Cable Connection Failed"),
                          fmt::format(TRANSLATE_FS("SIO", "Could not connect to {}:{}, still trying.\n{}"),
                                      g_settings.sio_link_address, g_settings.sio_link_port, error.GetDescription()));
  s_state.link_connecting_osd = false;
}

bool SIO::OpenSockets(Error* error)
{
  const std::optional<SocketAddress> address = SocketAddress::Resolve(
    SocketAddress::Type::IPv4, g_settings.sio_link_address.c_str(), g_settings.sio_link_port, error);
  if (!address.has_value())
    return false;

  if (g_settings.sio_link_mode == SIOLinkMode::Client)
  {
    s_state.server_address = address.value();
    s_state.link_connect_time = 0;
    return true;
  }

  SocketMultiplexer* const multiplexer = System::GetSocketMultiplexer(error);
  if (!multiplexer)
    return false;

  s_state.listen_socket = multiplexer->CreateListenSocket<LinkSocket>(address.value(), error);
  return IsLinkServer();
}

void SIO::CloseSockets()
{
  // This includes any clients that we haven't been told about yet.
  if (s_state.listen_socket)
    s_state.listen_socket->CloseWithClients();
  s_state.listen_socket.reset();

  if (s_state.socket)
    s_state.socket->Close();
  s_state.socket.reset();

  System::ReleaseSocketMultiplexer();
}

void SIO::ConnectToServer()
{
  const Timer::Value current_time = Timer::GetCurrentValue();
  if (current_time < s_state.link_connect_time)
    return;

  Error error;
  if (s_state.socket)
  {
    // Older versions of WSAPoll() never report a failed connection.
    const std::shared_ptr<LinkSocket> socket = std::move(s_state.socket);
    socket->Close();
    Error::SetStringView(&error, "Connection timed out.");
    OnConnectFailed(error);
  }

  s_state.link_connect_time = current_time + Timer::ConvertMillisecondsToValue(LINK_CONNECT_RETRY_INTERVAL_MS);
  if (SocketMultiplexer* const multiplexer = System::GetSocketMultiplexer(&error))
    s_state.socket = multiplexer->ConnectStreamSocketAsync<LinkSocket>(s_state.server_address, &error);
  if (!s_state.socket)
    OnConnectFailed(error);
}

void SIO::LinkSocket::OnConnected()
{
  // Messages are tiny, and the peer is usually waiting for them.
  SetNagleBuffering(false);

  // The core thread reads from the socket itself.
  DisableReadEvents();

  Host::RunOnCoreThread([socket = std::static_pointer_cast<LinkSocket>(shared_from_this())]() mutable {
    OnSocketConnected(std::move(socket));
  });
}

void SIO::LinkSocket::OnDisconnected(const Error& error)
{
  Host::RunOnCoreThread([socket = std::static_pointer_cast<LinkSocket>(shared_from_this()), error = Error(error)]() {
    OnSocketDisconnected(socket.get(), error);
  });
}

void SIO::LinkSocket::OnRead()
{
}

void SIO::OnSocketConnected(std::shared_ptr<LinkSocket> socket)
{
  // The link may have been closed or changed in the meantime.
  if (!socket->IsConnected())
    return;

  // A raw TCP client may have gone already, if it left data behind. The next one doesn't have to wait for that.
  if (s_state.link_state != LinkState::Waiting && s_state.socket->IsConnected())
  {
    RejectClient(socket.get());
    return;
  }

  s_state.socket = std::move(socket);
  s_state.link_recv_size = 0;
  if (g_settings.sio_link_mode == SIOLinkMode::RawServer)
  {
    OnRawClientConnected();
    UpdateLinkEvent();
    return;
  }

  s_state.link_state = LinkState::Handshaking;
  s_state.link_handshake_timeout_time =
    Timer::GetCurrentValue() + Timer::ConvertMillisecondsToValue(LINK_HANDSHAKE_TIMEOUT_MS);
  if (IsLinkServer())
  {
    s_state.link_lookahead = s_state.link_target_lookahead;
    const LinkMessage hello = LinkMessage::Create(LinkMessageType::Hello, LINK_PROTOCOL_VERSION, LINK_PROTOCOL_MAGIC, 0,
                                                  s_state.link_lookahead);
    WriteToSocket(&hello, sizeof(hello));
  }

  UpdateLinkEvent();
}

void SIO::OnSocketDisconnected(const LinkSocket* socket, const Error& error)
{
  // Losing the peer is noticed when reading from the socket, this is only for when it couldn't be connected.
  if (s_state.link_state != LinkState::Waiting || s_state.socket.get() != socket)
    return;

  s_state.socket.reset();
  OnConnectFailed(error);
}

void SIO::RejectClient(LinkSocket* socket)
{
  INFO_LOG("Rejecting client {}, already connected.", socket->GetRemoteAddress().ToString());

  if (s_state.link_state == LinkState::Raw)
  {
    static constexpr std::string_view busy_message = "Another client is already connected.\r\n";
    socket->Write(busy_message.data(), busy_message.size());
  }
  else
  {
    const LinkMessage msg = LinkMessage::Create(LinkMessageType::Busy, LINK_PROTOCOL_VERSION);
    socket->Write(&msg, sizeof(msg));
  }

  socket->Close();
}

void SIO::WriteToSocket(const void* data, size_t size)
{
  // Part of a message is no use to the peer. Not being able to buffer it means that the peer has stopped reading.
  if (s_state.socket->Write(data, size, false) != size)
    s_state.socket->Close();
}

size_t SIO::ReadFromSocket(void* data, size_t size)
{
  // Skip the socket's buffer, it's only filled by the worker thread.
  return s_state.socket->StreamSocket::Read(data, size);
}

void SIO::OnRawClientConnected()
{
  // DSR and CTS are already on, the same as without a cable.
  s_state.link_state = LinkState::Raw;
  s_state.raw_recv_pos = 0;
  Host::AddIconOSDMessage(OSDMessageType::Info, LINK_OSD_KEY, ICON_FA_LINK,
                          TRANSLATE_STR("SIO", "Raw TCP Client Connected"),
                          TRANSLATE_STR("SIO", "The serial port is now connected to the client."));
}

void SIO::UpdateRawConnection()
{
  if (!s_state.cts_input && !s_state.socket->HasUnsentData())
    SetLineInputs(LINES_DTR | LINES_RTS);

  ReceiveRawByte();

  // The disconnect can't be seen until everything the client sent has been read, and we don't want to lose it.
  if (!s_state.socket->IsConnected() && s_state.raw_recv_pos == s_state.link_recv_size)
    OnLinkLost(TRANSLATE_STR("SIO", "The client closed the connection."));
}

void SIO::ReceiveRawByte()
{
  // Only read more once everything has been passed on, so that the client is held back instead of losing data.
  if (s_state.raw_recv_pos == s_state.link_recv_size)
  {
    s_state.raw_recv_pos = 0;
    s_state.link_recv_size =
      static_cast<u32>(ReadFromSocket(s_state.link_recv_buffer.data(), s_state.link_recv_buffer.size()));
    if (s_state.link_recv_size == 0)
      return;
  }

  // Terminals don't know when the port is ready, so keep the data until it is.
  if (!s_state.ctrl.RXEN || s_state.rx_fifo_count == RX_FIFO_SIZE || GetFrameTicks() == 0)
  {
    s_state.socket->CheckForDisconnect();
    return;
  }

  ReceiveByte(s_state.link_recv_buffer[s_state.raw_recv_pos++]);
}

void SIO::SendLinkMessage(LinkMessageType type, u8 data, u32 min_delay)
{
  // The CPU can run slightly past the link event and send something, before the event runs at its earlier time.
  const GlobalTicks now = std::max(GetCurrentTicks(), s_state.link_last_send_time);

  // Decreasing slower than time passes means that now + lookahead never goes backwards.
  const u64 max_decrease = (now - s_state.link_last_send_time) / LINK_LOOKAHEAD_DECREASE_INTERVAL;
  if (s_state.link_target_lookahead + max_decrease < s_state.link_lookahead)
    s_state.link_lookahead -= static_cast<u32>(max_decrease);
  else
    s_state.link_lookahead = s_state.link_target_lookahead;

  const LinkMessage msg = LinkMessage::Create(type, data, now - s_state.link_epoch,
                                              std::max(min_delay, s_state.link_lookahead), s_state.link_lookahead);
  WriteToSocket(&msg, sizeof(msg));
  s_state.link_last_send_time = now;
}

void SIO::ReceiveLinkMessages(GlobalTicks now)
{
  for (;;)
  {
    const size_t size = ReadFromSocket(s_state.link_recv_buffer.data() + s_state.link_recv_size,
                                       s_state.link_recv_buffer.size() - s_state.link_recv_size);
    if (size == 0)
      return;

    s_state.link_recv_size += static_cast<u32>(size);

    u32 pos = 0;
    for (; (s_state.link_recv_size - pos) >= sizeof(LinkMessage); pos += sizeof(LinkMessage))
    {
      LinkMessage msg;
      std::memcpy(&msg, &s_state.link_recv_buffer[pos], sizeof(msg));
      HandleLinkMessage(msg, now);
      if (s_state.link_state != LinkState::Handshaking && s_state.link_state != LinkState::Linked)
        return;
    }

    s_state.link_recv_size -= pos;
    std::memmove(s_state.link_recv_buffer.data(), &s_state.link_recv_buffer[pos], s_state.link_recv_size);
  }
}

void SIO::HandleLinkMessage(const LinkMessage& msg, GlobalTicks now)
{
  if (s_state.link_state == LinkState::Linked)
  {
    const GlobalTicks sent_time = s_state.link_epoch + msg.time;
    s_state.link_horizon = std::max(s_state.link_horizon, sent_time + msg.lookahead);
    if (!IsLinkServer())
      s_state.link_target_lookahead = std::max<u32>(msg.lookahead, MIN_LINK_LOOKAHEAD);

    switch (msg.type)
    {
      case LinkMessageType::Time:
        return;

      case LinkMessageType::Lines:
      case LinkMessageType::Byte:
      {
        if (msg.delay < msg.lookahead) [[unlikely]]
          break;

        QueueLinkEvent(sent_time + msg.delay, msg.type, msg.data);
        return;
      }

      default:
        break;
    }
  }
  else if (IsLinkServer())
  {
    // Our hello was acknowledged, both sides start their link clocks here.
    if (msg.type == LinkMessageType::HelloAck && msg.data == LINK_PROTOCOL_VERSION)
    {
      EstablishLink(now);
      return;
    }
  }
  else
  {
    if (msg.type == LinkMessageType::Hello && msg.time == LINK_PROTOCOL_MAGIC && msg.data == LINK_PROTOCOL_VERSION)
    {
      // The server decides the lookahead, both sides have to use the same value. The acknowledgement has to go out
      // before anything else, so the server is linked by the time our first message arrives.
      const LinkMessage ack = LinkMessage::Create(LinkMessageType::HelloAck, LINK_PROTOCOL_VERSION);
      WriteToSocket(&ack, sizeof(ack));
      s_state.link_lookahead = std::max<u32>(msg.lookahead, MIN_LINK_LOOKAHEAD);
      s_state.link_target_lookahead = s_state.link_lookahead;
      EstablishLink(now);
      return;
    }

    if (msg.type == LinkMessageType::Busy)
    {
      Error error;
      Error::SetStringView(&error, "The server is already connected to another client.");
      OnConnectFailed(error);
      DropLink({});
      return;
    }
  }

  ERROR_LOG("Unexpected link message type {} (data {}, delay {}), dropping link.", static_cast<u32>(msg.type), msg.data,
            msg.delay);

  s_state.link_connecting_osd = false;
  DropLink({});
  Host::AddIconOSDMessage(
    OSDMessageType::Error, LINK_OSD_KEY, ICON_EMOJI_WARNING, TRANSLATE_STR("SIO", "Link Cable Error"),
    TRANSLATE_STR("SIO", "Unexpected data received, is the other player using the same version?"));
}

void SIO::QueueLinkEvent(GlobalTicks time, LinkMessageType type, u8 data)
{
  if (s_state.pending_events.size() >= MAX_PENDING_LINK_EVENTS) [[unlikely]]
  {
    ERROR_LOG("Too many pending link events, dropping link.");
    DropLink(TRANSLATE_STR("SIO", "Too much data was received."));
    return;
  }

  // Bytes and line changes have different delays, so they don't necessarily arrive in time order.
  const auto it = std::upper_bound(s_state.pending_events.begin(), s_state.pending_events.end(), time,
                                   [](GlobalTicks t, const PendingLinkEvent& ev) { return t < ev.time; });
  s_state.pending_events.insert(it, PendingLinkEvent{time, type, data});
}

void SIO::DeliverLinkEvents(GlobalTicks now)
{
  u32 count = 0;
  for (; count < s_state.pending_events.size() && s_state.pending_events[count].time <= now; count++)
  {
    // Copy, since receiving may drop the link.
    const PendingLinkEvent ev = s_state.pending_events[count];
    if (ev.time < now && s_state.link_state == LinkState::Linked) [[unlikely]]
      WARNING_LOG("Link event arrived {} ticks late", now - ev.time);

    if (ev.type == LinkMessageType::Byte)
      ReceiveByte(ev.data);
    else
      SetLineInputs(ev.data);
  }

  s_state.pending_events.erase(s_state.pending_events.begin(),
                               s_state.pending_events.begin() + std::min<size_t>(count, s_state.pending_events.size()));
}

void SIO::WaitForPeer(GlobalTicks now)
{
  // The peer may be waiting on us too, so make sure it knows where we are.
  SendLinkMessage(LinkMessageType::Time, 0, 0);

  const Timer::Value start_time = Timer::GetCurrentValue();
  const Timer::Value spin_until = start_time + Timer::ConvertMillisecondsToValue(LINK_SPIN_TIME_MS);
  Timer::Value last_time = start_time;
  Timer::Value next_pump_time = start_time + Timer::ConvertMillisecondsToValue(LINK_PUMP_MESSAGES_AFTER_MS);

  while (s_state.link_state == LinkState::Linked && s_state.link_horizon <= now)
  {
    const Timer::Value current_time = Timer::GetCurrentValue();
    if (current_time >= spin_until)
      s_state.socket->WaitForData(1);

    ReceiveLinkMessages(now);

    // Execution can be stopped below without returning here, so this can't be left until the end.
    const Timer::Value wait_time = Timer::GetCurrentValue() - last_time;
    last_time += wait_time;
    s_state.wait_time += wait_time;

    // The link is dropped if the peer sends something invalid.
    if (s_state.link_state != LinkState::Linked)
      break;

    if (!s_state.socket->IsConnected())
    {
      OnLinkLost(TRANSLATE_STR("SIO", "The connection to the other player was lost."));
      return;
    }

    if (current_time >= next_pump_time && System::IsValid())
    {
      // The peer is paused, or stuck. Keep the UI responsive, and allow pausing/shutting down while we wait.
      if (!s_state.link_waiting_osd)
      {
        Host::AddIconOSDMessage(OSDMessageType::Persistent, LINK_WAITING_OSD_KEY, ICON_FA_HOURGLASS,
                                TRANSLATE_STR("SIO", "Waiting For Link Cable"),
                                TRANSLATE_STR("SIO", "The other player is paused or not responding."));
        s_state.link_waiting_osd = true;
      }

      // If execution stops, come straight back here when it resumes, rather than running past the horizon.
      next_pump_time = current_time + Timer::ConvertMillisecondsToValue(LINK_PUMP_MESSAGES_INTERVAL_MS);
      s_state.link_event.Schedule(0);
      Host::PumpMessagesOnCoreThread();
      System::CheckForAndExitExecution();
    }
  }

  if (s_state.link_waiting_osd)
  {
    Host::RemoveKeyedOSDMessage(LINK_WAITING_OSD_KEY);
    s_state.link_waiting_osd = false;
  }
}

void SIO::UpdateLinkEvent()
{
  GlobalTicks next_time;
  const GlobalTicks now = GetCurrentTicks();
  switch (s_state.link_state)
  {
    case LinkState::Waiting:
    {
      // There's nothing to do on the server until a client connects.
      if (IsLinkServer())
      {
        s_state.link_event.Deactivate();
        return;
      }

      next_time = now + LINK_POLL_TICKS;
    }
    break;

    case LinkState::Handshaking:
      next_time = now + LINK_POLL_TICKS;
      break;

    case LinkState::Linked:
    {
      // Stop when we reach the peer's horizon, or when the peer needs to hear from us again.
      next_time = std::min(s_state.link_horizon, s_state.link_last_send_time + s_state.link_lookahead / 2);
      if (!s_state.pending_events.empty())
        next_time = std::min(next_time, s_state.pending_events.front().time);
    }
    break;

    case LinkState::Raw:
    {
      // Bytes can't arrive faster than the baud rate. If we've just passed on the last byte, there may be more to read.
      const u32 frame_ticks = static_cast<u32>(GetFrameTicks());
      const bool has_data = (s_state.link_recv_size > 0);
      if (has_data && frame_ticks > 0)
        next_time = now + frame_ticks;
      else
        next_time = now + std::max<u32>(frame_ticks, LINK_POLL_TICKS);
    }
    break;

    default:
    {
      s_state.link_event.Deactivate();
      return;
    }
  }

  s_state.link_event.SetPeriodAndSchedule((next_time > now) ? static_cast<TickCount>(next_time - now) : 0);
}

void SIO::LinkEvent(void* param, TickCount ticks)
{
  const GlobalTicks now = GetCurrentTicks();

  switch (s_state.link_state)
  {
    case LinkState::Waiting:
      ConnectToServer();
      break;

    case LinkState::Handshaking:
    {
      ReceiveLinkMessages(now);
      if (s_state.link_state != LinkState::Handshaking)
        break;

      if (!s_state.socket->IsConnected())
      {
        if (!IsLinkServer())
        {
          Error error;
          Error::SetStringView(&error, "The server closed the connection.");
          OnConnectFailed(error);
        }

        OnLinkLost(TRANSLATE_STR("SIO", "The connection to the other player was lost."));
      }
      else if (Timer::GetCurrentValue() >= s_state.link_handshake_timeout_time)
      {
        WARNING_LOG("Link cable handshake timed out.");
        if (!IsLinkServer())
        {
          Error error;
          Error::SetStringView(&error, "The server did not respond.");
          OnConnectFailed(error);
        }

        DropLink({});
      }
    }
    break;

    case LinkState::Linked:
    {
      ReceiveLinkMessages(now);
      if (s_state.link_state == LinkState::Linked && s_state.link_horizon <= now)
        WaitForPeer(now);

      if (s_state.link_state != LinkState::Linked)
        break;

      if (!s_state.socket->IsConnected())
      {
        OnLinkLost(TRANSLATE_STR("SIO", "The connection to the other player was lost."));
        break;
      }

      if (now >= (s_state.link_last_send_time + s_state.link_lookahead / 2))
        SendLinkMessage(LinkMessageType::Time, 0, 0);
    }
    break;

    case LinkState::Raw:
      UpdateRawConnection();
      break;

    default:
      break;
  }

  DeliverLinkEvents(now);
  UpdateLinkEvent();
}

void SIO::DrawDebugStateWindow(float scale)
{
  static constexpr std::array<const char*, 6> link_state_names = {
    {"Disabled", "Loopback", "Waiting for peer", "Handshaking", "Linked", "Raw TCP"}};
  static constexpr std::array<const char*, 4> stop_bit_names = {{"Invalid", "1", "1.5", "2"}};

  const float left = ImGui::GetCursorPosX();
  const float button_width =
    ImGui::CalcTextSize(ICON_FA_COPY " Copy State").x + ImGui::GetStyle().FramePadding.x * 2.0f;
  ImGui::SetCursorPosX(left + ImGui::GetContentRegionAvail().x - button_width);
  const bool copy_state = ImGui::Button(ICON_FA_COPY " Copy State");
  if (copy_state)
    ImGui::LogToClipboard();
  ImGui::SameLine(left);
  ImGui::PushFont(nullptr, std::ceil(18.0f * scale), 0.0f);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(link_state_names[static_cast<u8>(s_state.link_state)]);
  ImGui::PopFont();
  ImGui::Spacing();

  constexpr ImGuiTableFlags table_flags =
    ImGuiTableFlags_RowBg | ImGuiTableFlags_PadOuterX | ImGuiTableFlags_SizingStretchSame;
  static constexpr auto label = [](const char* text) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    color.w *= 0.7f;
    ImGui::TextColored(color, "%s", text);
    ImGui::TableNextColumn();
  };
  static constexpr auto flag = [](const char* text, bool value) {
    label(text);
    ImGui::TextUnformatted(value ? "Yes" : "No");
  };

  ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(10.0f * scale, ImGui::GetStyle().CellPadding.y));
  ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, ImVec4(1.0f, 1.0f, 1.0f, 0.035f));
  if (ImGui::BeginTable("layout", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV))
  {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::SeparatorText("Link");
    if (ImGui::BeginTable("link", 2, table_flags))
    {
      const bool linked = (s_state.link_state == LinkState::Linked);
      label("Lookahead");
      if (linked)
        ImGui::Text("%u ticks", s_state.link_lookahead);
      else
        ImGui::TextUnformatted("None");
      label("Can run for");
      if (linked)
        ImGui::Text("%lld ticks", static_cast<long long>(s_state.link_horizon - GetCurrentTicks()));
      else
        ImGui::TextUnformatted("Unlimited");
      label("Pending events");
      ImGui::Text("%u", static_cast<u32>(s_state.pending_events.size()));
      ImGui::EndTable();
    }

    ImGui::SeparatorText("Configuration");
    if (ImGui::BeginTable("configuration", 2, table_flags))
    {
      const TickCount bit_ticks = GetBitTicks();
      label("Baud rate");
      if (bit_ticks > 0)
        ImGui::Text("%u bps", static_cast<u32>(System::MASTER_CLOCK) / static_cast<u32>(bit_ticks));
      else
        ImGui::TextUnformatted("Stopped");
      label("Reload value");
      ImGui::Text("%u", s_state.baud_rate);
      label("Reload factor");
      ImGui::Text("%u", s_mul_factors[s_state.mode.reload_factor]);
      label("Data bits");
      ImGui::Text("%u", 5u + s_state.mode.character_length);
      label("Parity");
      ImGui::TextUnformatted(s_state.mode.parity_enable ? (s_state.mode.parity_type ? "Odd" : "Even") : "None");
      label("Stop bits");
      ImGui::TextUnformatted(stop_bit_names[s_state.mode.stop_bit_length]);
      ImGui::EndTable();
    }

    ImGui::SeparatorText("Data");
    if (ImGui::BeginTable("data", 2, table_flags))
    {
      label("Holding register");
      if (s_state.tx_holding_full)
        ImGui::Text("0x%02X", s_state.tx_holding);
      else
        ImGui::TextUnformatted("Empty");
      label("Shift register");
      if (s_state.tx_shifting)
        ImGui::Text("0x%02X", s_state.tx_shift);
      else
        ImGui::TextUnformatted("Empty");
      label("RX FIFO");
      TinyString fifo;
      for (u32 i = 0; i < s_state.rx_fifo_count; i++)
        fifo.append_format("{}{:02X}", (i == 0) ? "" : " ", s_state.rx_fifo[(s_state.rx_fifo_pos + i) % RX_FIFO_SIZE]);
      ImGui::TextWrapped("%s", fifo.empty() ? "Empty" : fifo.c_str());
      ImGui::EndTable();
    }

    ImGui::TableSetColumnIndex(1);
    ImGui::SeparatorText("Status");
    if (ImGui::BeginTable("status", 2, table_flags))
    {
      SIO_STAT stat;
      stat.bits = GetStatus();
      flag("TX ready", stat.TXRDY);
      flag("TX idle", stat.TXIDLE);
      flag("RX ready", stat.RXFIFONEMPTY);
      flag("Parity error", stat.RXPARITY);
      flag("RX overrun", stat.RXFIFOOVERRUN);
      flag("Bad stop bit", stat.RXBADSTOPBIT);
      flag("RX inverted", stat.RXINPUTLEVEL);
      flag("DSR", stat.DSRINPUTLEVEL);
      flag("CTS", stat.CTSINPUTLEVEL);
      flag("IRQ", stat.INTR);
      ImGui::EndTable();
    }

    ImGui::SeparatorText("Control");
    if (ImGui::BeginTable("control", 2, table_flags))
    {
      flag("TX enable", s_state.ctrl.TXEN);
      flag("RX enable", s_state.ctrl.RXEN);
      flag("DTR", s_state.ctrl.DTROUTPUT);
      flag("RTS", s_state.ctrl.RTSOUTPUT);
      flag("TX inverted", s_state.ctrl.TXOUTPUT);
      flag("TX IRQ enable", s_state.ctrl.TXINTEN);
      flag("RX IRQ enable", s_state.ctrl.RXINTEN);
      flag("DSR IRQ enable", s_state.ctrl.DSRINTEN);
      label("RX IRQ threshold");
      ImGui::Text("%u / %u bytes", 1u << s_state.ctrl.RXIMODE, static_cast<u32>(RX_FIFO_SIZE));
      ImGui::EndTable();
    }
    ImGui::EndTable();
  }

  ImGui::PopStyleColor();
  ImGui::PopStyleVar();
  if (copy_state)
    ImGui::LogFinish();
}
