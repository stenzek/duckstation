// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_test_harness.h"

#include "core/cdrom.h"
#include "core/cdrom.inl"
#include "core/cdrom_async_reader.h"
#include "core/cpu_core.h"
#include "core/interrupt_controller.h"
#include "core/save_state_version.h"
#include "core/settings.h"
#include "core/system.h"
#include "core/timing_event.h"

#include "util/cd_image.h"
#include "util/state_wrapper.h"

#include "common/scoped_guard.h"
#include "common/timer.h"
#include "common/types.h"
#include "common/xorshift_prng.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <vector>

namespace {

using RingBuffer = std::array<s16, CDROM::XA_RESAMPLE_RING_BUFFER_SIZE>;

// Original scalar implementations, which the vectorized versions in cdrom.inl must match exactly.
static s16 ReferenceZigZagInterpolate(const s16* ringbuf, u32 table_index, u32 p)
{
  static constexpr std::array<std::array<s16, 29>, 7> tables = {
    {{0,      0x0,     0x0,     0x0,    0x0,     -0x0002, 0x000A,  -0x0022, 0x0041, -0x0054,
      0x0034, 0x0009,  -0x010A, 0x0400, -0x0A78, 0x234C,  0x6794,  -0x1780, 0x0BCD, -0x0623,
      0x0350, -0x016D, 0x006B,  0x000A, -0x0010, 0x0011,  -0x0008, 0x0003,  -0x0001},
     {0,       0x0,    0x0,     -0x0002, 0x0,    0x0003,  -0x0013, 0x003C,  -0x004B, 0x00A2,
      -0x00E3, 0x0132, -0x0043, -0x0267, 0x0C9D, 0x74BB,  -0x11B4, 0x09B8,  -0x05BF, 0x0372,
      -0x01A8, 0x00A6, -0x001B, 0x0005,  0x0006, -0x0008, 0x0003,  -0x0001, 0x0},
     {0,      0x0,     -0x0001, 0x0003,  -0x0002, -0x0005, 0x001F,  -0x004A, 0x00B3, -0x0192,
      0x02B1, -0x039E, 0x04F8,  -0x05A6, 0x7939,  -0x05A6, 0x04F8,  -0x039E, 0x02B1, -0x0192,
      0x00B3, -0x004A, 0x001F,  -0x0005, -0x0002, 0x0003,  -0x0001, 0x0,     0x0},
     {0,       -0x0001, 0x0003,  -0x0008, 0x0006, 0x0005,  -0x001B, 0x00A6, -0x01A8, 0x0372,
      -0x05BF, 0x09B8,  -0x11B4, 0x74BB,  0x0C9D, -0x0267, -0x0043, 0x0132, -0x00E3, 0x00A2,
      -0x004B, 0x003C,  -0x0013, 0x0003,  0x0,    -0x0002, 0x0,     0x0,    0x0},
     {-0x0001, 0x0003,  -0x0008, 0x0011,  -0x0010, 0x000A, 0x006B,  -0x016D, 0x0350, -0x0623,
      0x0BCD,  -0x1780, 0x6794,  0x234C,  -0x0A78, 0x0400, -0x010A, 0x0009,  0x0034, -0x0054,
      0x0041,  -0x0022, 0x000A,  -0x0001, 0x0,     0x0001, 0x0,     0x0,     0x0},
     {0x0002,  -0x0008, 0x0010,  -0x0023, 0x002B, 0x001A,  -0x00EB, 0x027B,  -0x0548, 0x0AFA,
      -0x16FA, 0x53E0,  0x3C07,  -0x1249, 0x080E, -0x0347, 0x015B,  -0x0044, -0x0017, 0x0046,
      -0x0023, 0x0011,  -0x0005, 0x0,     0x0,    0x0,     0x0,     0x0,     0x0},
     {-0x0005, 0x0011,  -0x0023, 0x0046, -0x0017, -0x0044, 0x015B,  -0x0347, 0x080E, -0x1249,
      0x3C07,  0x53E0,  -0x16FA, 0x0AFA, -0x0548, 0x027B,  -0x00EB, 0x001A,  0x002B, -0x0023,
      0x0010,  -0x0008, 0x0002,  0x0,    0x0,     0x0,     0x0,     0x0,     0x0}}};

  const s16* table = tables[table_index].data();
  s32 sum = 0;
  for (u32 i = 0; i < 29; i++)
    sum += (static_cast<s32>(ringbuf[(p - i) & 0x1F]) * static_cast<s32>(table[i])) >> 15;

  return static_cast<s16>(std::clamp<s32>(sum, -0x8000, 0x7FFF));
}

static s16 ReferenceInterpolate18900(const s16* ringbuf, u32 table_index, u32 p)
{
  static constexpr std::array<std::array<s16, 25>, 7> tables = {{
    {{0x0,     -0x5,  0x11,   -0x23, 0x46,  -0x17, -0x44, 0x15b, -0x347, 0x80e, -0x1249, 0x3c07, 0x53e0,
      -0x16fa, 0xafa, -0x548, 0x27b, -0xeb, 0x1a,  0x2b,  -0x23, 0x10,   -0x8,  0x2,     0x0}},
    {{0x0,     -0x2,  0xa,    -0x22, 0x41,   -0x54, 0x34, 0x9,   -0x10a, 0x400, -0xa78, 0x234c, 0x6794,
      -0x1780, 0xbcd, -0x623, 0x350, -0x16d, 0x6b,  0xa,  -0x10, 0x11,   -0x8,  0x3,    -0x1}},
    {{-0x2,    0x0,   0x3,    -0x13, 0x3c,   -0x4b, 0xa2,  -0xe3, 0x132, -0x43, -0x267, 0xc9d, 0x74bb,
      -0x11b4, 0x9b8, -0x5bf, 0x372, -0x1a8, 0xa6,  -0x1b, 0x5,   0x6,   -0x8,  0x3,    -0x1}},
    {{-0x1,   0x3,   -0x2,   -0x5,  0x1f,   -0x4a, 0xb3,  -0x192, 0x2b1, -0x39e, 0x4f8, -0x5a6, 0x7939,
      -0x5a6, 0x4f8, -0x39e, 0x2b1, -0x192, 0xb3,  -0x4a, 0x1f,   -0x5,  -0x2,   0x3,   -0x1}},
    {{-0x1,  0x3,    -0x8,  0x6,   0x5,   -0x1b, 0xa6,  -0x1a8, 0x372, -0x5bf, 0x9b8, -0x11b4, 0x74bb,
      0xc9d, -0x267, -0x43, 0x132, -0xe3, 0xa2,  -0x4b, 0x3c,   -0x13, 0x3,    0x0,   -0x2}},
    {{-0x1,   0x3,    -0x8,  0x11,   -0x10, 0xa,  0x6b,  -0x16d, 0x350, -0x623, 0xbcd, -0x1780, 0x6794,
      0x234c, -0xa78, 0x400, -0x10a, 0x9,   0x34, -0x54, 0x41,   -0x22, 0xa,    -0x2,  0x0}},
    {{0x0,    0x2,     -0x8,  0x10,   -0x23, 0x2b,  0x1a,  -0xeb, 0x27b, -0x548, 0xafa, -0x16fa, 0x53e0,
      0x3c07, -0x1249, 0x80e, -0x347, 0x15b, -0x44, -0x17, 0x46,  -0x23, 0x11,   -0x5,  0x0}},
  }};

  const s16* table = tables[table_index].data();
  s32 sum = 0;
  for (u32 i = 0; i < 25; i++)
    sum += (static_cast<s32>(ringbuf[(p + 32 - 25 + i) & 0x1F]) * static_cast<s32>(table[i]));

  return static_cast<s16>(std::clamp<s32>(sum >> 15, -0x8000, 0x7FFF));
}

// Compares both filters against their reference for every table and ring buffer position.
static void ExpectMatchesReference(const RingBuffer& ringbuf)
{
  for (u32 table_index = 0; table_index < CDROM::XA_RESAMPLE_NUM_TABLES; table_index++)
  {
    for (u32 p = 0; p < CDROM::XA_RESAMPLE_RING_BUFFER_SIZE; p++)
    {
      SCOPED_TRACE(testing::Message() << "table_index=" << table_index << " p=" << p);
      EXPECT_EQ(CDROM::XAZigZagInterpolate(ringbuf.data(), table_index, p),
                ReferenceZigZagInterpolate(ringbuf.data(), table_index, p));
      EXPECT_EQ(CDROM::XAInterpolate18900(ringbuf.data(), table_index, p),
                ReferenceInterpolate18900(ringbuf.data(), table_index, p));
    }
  }
}

// Scalar decoder, written from the sector layout rather than shared with cdrom.inl.
template<bool IS_STEREO, bool IS_8BIT>
static void ReferenceDecodeXAADPCMChunks(const u8* chunk_ptr, s16* samples, std::array<s32, 4>& last_samples)
{
  static constexpr std::array<s32, 4> filter_table_pos = {{0, 60, 115, 98}};
  static constexpr std::array<s32, 4> filter_table_neg = {{0, 0, -52, -55}};
  static constexpr u32 num_blocks = IS_8BIT ? 4 : 8;

  for (u32 chunk = 0; chunk < 18; chunk++)
  {
    for (u32 block = 0; block < num_blocks; block++)
    {
      const u8 header = chunk_ptr[4 + block];
      const u8 shift = ((header & 0x0F) > 12) ? 9 : (header & 0x0F);
      const u8 filter = header >> 4;
      const s32 filter_pos = (filter < 4) ? filter_table_pos[filter] : 0;
      const s32 filter_neg = (filter < 4) ? filter_table_neg[filter] : 0;
      const u32 channel = IS_STEREO ? (block & 1) : 0;

      for (u32 word = 0; word < 28; word++)
      {
        const u8 byte = IS_8BIT ? chunk_ptr[16 + word * 4 + block] : chunk_ptr[16 + word * 4 + block / 2];
        const u8 nibble = (block & 1) ? (byte >> 4) : (byte & 0x0F);
        const s16 input = static_cast<s16>(IS_8BIT ? (byte << 8) : (nibble << 12));
        const s32 output = std::clamp((input >> shift) + ((last_samples[channel * 2] * filter_pos) >> 6) +
                                        ((last_samples[channel * 2 + 1] * filter_neg) >> 6),
                                      -32768, 32767);
        last_samples[channel * 2 + 1] = last_samples[channel * 2];
        last_samples[channel * 2] = output;

        const u32 index = IS_STEREO ? ((block / 2) * 56 + word * 2 + channel) : (block * 28 + word);
        samples[index] = static_cast<s16>(output);
      }
    }

    samples += num_blocks * 28;
    chunk_ptr += 128;
  }
}

template<bool IS_STEREO, bool IS_8BIT>
static void TestXADecode()
{
  // Covers every header value, with the history carried over between sectors.
  XorShift128PlusPlus rng(0x58414450u);
  std::array<s32, 4> history = {};
  std::array<s32, 4> reference_history = {};
  for (u32 iteration = 0; iteration < 256; iteration++)
  {
    SCOPED_TRACE(testing::Message() << "iteration=" << iteration);

    std::array<u8, 18 * 128> data;
    for (u8& value : data)
      value = static_cast<u8>(rng.NextRange(256));
    data[4] = static_cast<u8>(iteration);

    std::array<s16, CDROM::XA_ADPCM_SAMPLES_PER_SECTOR_4BIT> samples = {};
    std::array<s16, CDROM::XA_ADPCM_SAMPLES_PER_SECTOR_4BIT> reference_samples = {};
    CDROM::DecodeXAADPCMChunks<IS_STEREO, IS_8BIT>(data.data(), samples.data(), history.data());
    ReferenceDecodeXAADPCMChunks<IS_STEREO, IS_8BIT>(data.data(), reference_samples.data(), reference_history);
    ASSERT_EQ(samples, reference_samples);
    ASSERT_EQ(history, reference_history);
  }
}

} // namespace

TEST(CDROM, XADecodeMatchesReference)
{
  TestXADecode<false, false>();
  TestXADecode<false, true>();
  TestXADecode<true, false>();
  TestXADecode<true, true>();
}

TEST(CDROM, XAResampleMatchesReferenceRandom)
{
  std::mt19937 rng(0x58414450u);
  std::uniform_int_distribution<s32> dist(std::numeric_limits<s16>::min(), std::numeric_limits<s16>::max());

  for (u32 iteration = 0; iteration < 1000; iteration++)
  {
    RingBuffer ringbuf;
    for (s16& sample : ringbuf)
      sample = static_cast<s16>(dist(rng));

    SCOPED_TRACE(testing::Message() << "iteration=" << iteration);
    ExpectMatchesReference(ringbuf);
  }
}

// Full-scale input, to cover the output clamp and the largest possible products.
TEST(CDROM, XAResampleMatchesReferenceFullScale)
{
  static constexpr s16 min = std::numeric_limits<s16>::min();
  static constexpr s16 max = std::numeric_limits<s16>::max();

  RingBuffer ringbuf;
  ringbuf.fill(min);
  ExpectMatchesReference(ringbuf);
  ringbuf.fill(max);
  ExpectMatchesReference(ringbuf);

  // Alternating signs at each period that fits in the ring buffer.
  for (u32 period = 1; period <= CDROM::XA_RESAMPLE_RING_BUFFER_SIZE / 2; period *= 2)
  {
    for (u32 i = 0; i < CDROM::XA_RESAMPLE_RING_BUFFER_SIZE; i++)
      ringbuf[i] = ((i / period) & 1) ? min : max;

    SCOPED_TRACE(testing::Message() << "period=" << period);
    ExpectMatchesReference(ringbuf);
  }
}

// A single non-zero sample picks out one coefficient at a time, catching any misaligned or missing tap.
TEST(CDROM, XAResampleMatchesReferenceImpulse)
{
  for (u32 i = 0; i < CDROM::XA_RESAMPLE_RING_BUFFER_SIZE; i++)
  {
    for (const s16 value : {std::numeric_limits<s16>::min(), std::numeric_limits<s16>::max()})
    {
      RingBuffer ringbuf = {};
      ringbuf[i] = value;

      SCOPED_TRACE(testing::Message() << "impulse=" << i << " value=" << value);
      ExpectMatchesReference(ringbuf);
    }
  }
}

namespace {

/// Single data track disc, with the 2 second pregap and the sectors themselves synthesized.
class TestDiscImage final : public CDImage
{
public:
  explicit TestDiscImage(u32 data_sectors)
  {
    static constexpr u32 PREGAP_FRAMES = 2 * FRAMES_PER_SECOND;

    SubChannelQ::Control control = {};
    control.data = true;

    Index pregap = {};
    pregap.track_number = 1;
    pregap.index_number = 0;
    pregap.start_lba_in_track = static_cast<LBA>(-static_cast<s32>(PREGAP_FRAMES));
    pregap.length = PREGAP_FRAMES;
    pregap.mode = TrackMode::Mode2Form1;
    pregap.control = control;
    pregap.is_pregap = true;
    m_indices.push_back(pregap);

    Index data = {};
    data.file_sector_size = DATA_SECTOR_SIZE;
    data.start_lba_on_disc = PREGAP_FRAMES;
    data.track_number = 1;
    data.index_number = 1;
    data.length = data_sectors;
    data.mode = TrackMode::Mode2Form1;
    data.control = control;
    m_indices.push_back(data);

    m_tracks.push_back(
      Track{1, PREGAP_FRAMES, 0, PREGAP_FRAMES + data_sectors, TrackMode::Mode2Form1, SubchannelMode::None, control});
    m_lba_count = PREGAP_FRAMES + data_sectors;
    AddLeadOutIndex();
    Seek(1, Position{0, 0, 0});
  }

  void SetPhysicalDevice(bool physical) { m_is_physical_device = physical; }

  bool ReadSubChannelQ(SubChannelQ* subq, const Index& index, LBA lba_in_index) override
  {
    subq_reads++;
    if (!CDImage::ReadSubChannelQ(subq, index, lba_in_index))
      return false;
    if (invalid_subq)
      subq->crc ^= 1;
    return true;
  }

  u32 subq_reads = 0;
  bool invalid_subq = false;
  std::atomic<LBA> fail_lba{~static_cast<LBA>(0)};
  std::atomic<u32> read_delay_ms{0};

protected:
  bool ReadSectorFromIndex(void* buffer, const Index& index, LBA lba_in_index) override
  {
    // Only fails once, so a second read of the same sector succeeds. Called from the async reader's worker thread.
    if (const u32 delay_ms = read_delay_ms.load(std::memory_order_relaxed); delay_ms > 0)
      Timer::NanoSleep(delay_ms * UINT64_C(1000000));

    LBA lba = index.start_lba_on_disc + lba_in_index;
    if (fail_lba.compare_exchange_strong(lba, ~static_cast<LBA>(0)))
      return false;

    std::memset(buffer, 0, index.file_sector_size);
    return true;
  }
};

/// Drives the CDROM through its registers only, the way a game does with interrupts masked.
class CDROMControllerTest : public ::testing::Test
{
protected:
  enum : u8
  {
    INT_DATA_READY = 1,
    INT_COMPLETE = 2,
    INT_ACK = 3,
    INT_ERROR = 5,

    STAT_MOTOR_ON = 0x02,
    STAT_READING = 0x20,
    STAT_SEEKING = 0x40,
  };

  /// One interrupt, as seen by the host after acknowledging it.
  struct Response
  {
    u8 cause;
    std::vector<u8> bytes;
    GlobalTicks time; // relative to the last command write
  };

  static void SetUpTestSuite()
  {
    TimingEvents::Initialize();
    System::UpdateOverclock(g_settings.cpu_overclock_numerator, g_settings.cpu_overclock_denominator,
                            g_settings.cpu_overclock_active);
    DeactivateAllEvents();
  }

  void SetUp() override
  {
    m_old_settings = g_settings;
    g_settings.cdrom_readahead_sectors = 0;
    g_settings.cdrom_read_speedup = 1;
    g_settings.cdrom_seek_speedup = 1;
    g_settings.cdrom_auto_disc_change = false;
    g_settings.cdrom_mechacon_version = CDROMMechaconVersion::VC1A;
    CPU::g_state.cop0_regs.sr.bits = 0;
    CPU::g_state.pending_ticks = 0;
    DeactivateAllEvents();
    TimingEvents::Reset();
    InterruptController::Reset();

    // Time can't advance without something to count down to.
    m_idle_event.Activate();
    ASSERT_TRUE(CDROM::Initialize(nullptr, DiscRegion::NonPS1, {}, {}, {}, nullptr));

    std::unique_ptr<CDImage> image = std::make_unique<TestDiscImage>(70 * CDImage::FRAMES_PER_MINUTE);
    m_disc = static_cast<TestDiscImage*>(image.get());
    ASSERT_TRUE(CDROM::InsertMedia(image, DiscRegion::NTSC_U, {}, {}, {}, nullptr));

    // Let the motor spin up, and clear the shell open bit.
    Run(Seconds(2.0));
    ASSERT_EQ(Command(0x01).cause, INT_ACK);
  }

  void StopReader()
  {
    m_disc->read_delay_ms = 0;
    g_settings.cdrom_physical_readahead_sectors = 0;
    CDROM::UpdateReadaheadSectors();
    CDROMAsyncReader::ProcessShutdown();
  }

  void TearDown() override
  {
    CDROM::Shutdown();
    DeactivateAllEvents();
    g_settings = m_old_settings;
  }

  static void DeactivateAllEvents()
  {
    while (TimingEvent* event = *TimingEvents::GetHeadEventPtr())
      event->Deactivate();
  }

  static GlobalTicks Seconds(double seconds)
  {
    return static_cast<GlobalTicks>(seconds * static_cast<double>(System::MASTER_CLOCK));
  }

  static GlobalTicks Milliseconds(double ms) { return Seconds(ms / 1000.0); }

  static double ToMilliseconds(GlobalTicks ticks)
  {
    return static_cast<double>(ticks) * 1000.0 / static_cast<double>(System::MASTER_CLOCK);
  }

  static GlobalTicks Now() { return TimingEvents::GetGlobalTickCounter() + CPU::GetPendingTicks(); }

  /// Advances emulated time without any register accesses.
  static void Run(GlobalTicks ticks)
  {
    const GlobalTicks end = Now() + ticks;
    while (Now() < end)
    {
      const GlobalTicks remaining = end - Now();
      const TickCount until_event = std::max<TickCount>(CPU::g_state.downcount - CPU::GetPendingTicks(), 1);
      CPU::AddPendingTicks(static_cast<TickCount>(std::min<GlobalTicks>(remaining, until_event)));
      if (CPU::GetPendingTicks() >= CPU::g_state.downcount)
        TimingEvents::RunEvents();
    }
  }

  static u8 ReadCause()
  {
    CDROM::WriteRegister(0, 1);
    return CDROM::ReadRegister(3) & 0x1F;
  }

  void WriteCommand(u8 command, std::initializer_list<u8> params = {})
  {
    CDROM::WriteRegister(0, 0);
    for (const u8 param : params)
      CDROM::WriteRegister(2, param);
    CDROM::WriteRegister(1, command);
    m_command_time = Now();
  }

  /// Polls for an interrupt for up to the specified time, then acknowledges it before reading the response.
  std::optional<Response> WaitForInterrupt(GlobalTicks timeout)
  {
    static constexpr GlobalTicks POLL_TICKS = 300; // ~9 us

    const GlobalTicks end = Now() + timeout;
    while (Now() < end)
    {
      const u8 cause = ReadCause() & 0x07;
      if (cause != 0)
      {
        Response response{cause, {}, Now() - m_command_time};
        CDROM::WriteRegister(0, 1);
        CDROM::WriteRegister(3, 0x07);
        CDROM::WriteRegister(0, 0);
        while (CDROM::ReadRegister(0) & 0x20)
          response.bytes.push_back(CDROM::ReadRegister(1));
        return response;
      }

      Run(POLL_TICKS);
    }

    return std::nullopt;
  }

  /// Writes a command and returns its first response.
  Response Command(u8 command, std::initializer_list<u8> params = {})
  {
    WriteCommand(command, params);
    std::optional<Response> response = WaitForInterrupt(Milliseconds(50));
    EXPECT_TRUE(response.has_value()) << "no response to command " << static_cast<u32>(command);
    return response.value_or(Response{0, {0}, 0});
  }

  /// Seeks to the specified position (BCD) and reads the given number of sectors at single speed.
  void ReadSectors(std::initializer_list<u8> msf, u32 count)
  {
    ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x02, msf).cause, INT_ACK);
    ASSERT_EQ(Command(0x06).cause, INT_ACK);
    for (u32 i = 0; i < count; i++)
    {
      const std::optional<Response> sector = WaitForInterrupt(Seconds(2.0));
      ASSERT_TRUE(sector.has_value());
      ASSERT_EQ(sector->cause, INT_DATA_READY);
    }
  }

  static std::vector<u8> SaveState(bool memory_state)
  {
    std::vector<u8> data(512 * 1024);
    StateWrapper sw(std::span<u8>(data), StateWrapper::Mode::Write, SAVE_STATE_VERSION);
    EXPECT_TRUE(memory_state ? CDROM::DoMemoryState(sw) : CDROM::DoState(sw));
    EXPECT_TRUE(TimingEvents::DoState(sw));
    data.resize(sw.GetPosition());
    return data;
  }

  static void LoadState(const std::vector<u8>& data, bool memory_state)
  {
    StateWrapper sw(std::span<const u8>(data), StateWrapper::Mode::Read, SAVE_STATE_VERSION);
    EXPECT_TRUE(memory_state ? CDROM::DoMemoryState(sw) : CDROM::DoState(sw));
    EXPECT_TRUE(TimingEvents::DoState(sw));
  }

  TestDiscImage* m_disc = nullptr;
  Settings m_old_settings;
  TimingEvent m_idle_event{"Test Idle", 1000000, 1000000, [](void*, TickCount) {}, nullptr};
  GlobalTicks m_command_time = 0;
  GlobalTicks m_last_duration = 0;
};

} // namespace

// The held position is worked out from the time since it last moved, which can be longer than 2^32 ticks.
TEST_F(CDROMControllerTest, HoldPositionAdvancesAfterLongPause)
{
  static constexpr GlobalTicks SECTOR_TICKS = System::MASTER_CLOCK / 75;
  static constexpr u32 SECTORS_PER_TRACK = 9; // minutes 1-4

  const auto get_position = [this]() {
    const Response response = Command(0x11); // GetlocP
    EXPECT_EQ(response.bytes.size(), 8u);
    if (response.bytes.size() != 8)
      return 0u;
    const auto bcd = [](u8 value) { return static_cast<u32>((value >> 4) * 10 + (value & 0x0F)); };
    return (bcd(response.bytes[5]) * 60 + bcd(response.bytes[6])) * 75 + bcd(response.bytes[7]);
  };

  ReadSectors({0x02, 0x00, 0x00}, 2);
  ASSERT_EQ(Command(0x09).cause, INT_ACK); // Pause
  const std::optional<Response> paused = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(paused.has_value());
  ASSERT_EQ(paused->cause, INT_COMPLETE);

  // 2^32 ticks is 9510.7 sectors, so with the command delays this moves 9515 or 9516 sectors around the 9 sector loop.
  // If the elapsed time wraps, it only moves 4 or 5.
  const u32 start = get_position();
  Run((GlobalTicks{1} << 32) + (SECTOR_TICKS * 9) / 2);
  const u32 moved = (get_position() + SECTORS_PER_TRACK - start) % SECTORS_PER_TRACK;
  EXPECT_TRUE(moved == 2 || moved == 3) << moved;
}

TEST_F(CDROMControllerTest, StopCompletes)
{
  const Response ack = Command(0x08);
  EXPECT_EQ(ack.cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), 0x00);
  EXPECT_EQ(Command(0x01).bytes.at(0), 0x00);
}

// Hardware: Stop's acknowledge no longer has the read bit, but the motor is still on.
TEST_F(CDROMControllerTest, StopWhileReadingAcknowledgesWithoutReadBit)
{
  ReadSectors({0x30, 0x22, 0x57}, 16);
  const Response ack = Command(0x08);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), STAT_MOTOR_ON);
}

// Hardware: GetID's INT2 arrives right after its acknowledge is cleared.
TEST_F(CDROMControllerTest, GetIDCompletesAfterAcknowledge)
{
  ASSERT_EQ(Command(0x1A).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Milliseconds(0.2));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes, (std::vector<u8>{STAT_MOTOR_ON, 0x00, 0x20, 0x00, 'S', 'C', 'E', 'A'}));
}

TEST_F(CDROMControllerTest, SeekCompletes)
{
  ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
}

TEST_F(CDROMControllerTest, GetlocPDuringPhysicalSeek)
{
  const Response before = Command(0x11);
  m_disc->SetPhysicalDevice(true);
  ASSERT_EQ(Command(0x02, {0x60, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const u32 reads = m_disc->subq_reads;
  Run(Milliseconds(20));
  const Response first = Command(0x11);
  ASSERT_EQ(first.bytes.size(), 8u);
  EXPECT_EQ(first.bytes[0], 0x01);
  Run(Milliseconds(20));
  EXPECT_NE(Command(0x11).bytes, first.bytes);
  EXPECT_EQ(m_disc->subq_reads, reads);

  // An invalid image SubQ must fall back to the last real position, even after multiple synthetic responses.
  m_disc->SetPhysicalDevice(false);
  m_disc->invalid_subq = true;
  Run(Milliseconds(20));
  EXPECT_EQ(Command(0x11).bytes, before.bytes);
  EXPECT_EQ(m_disc->subq_reads, reads + 1);
}

// A physical drive can return a bad sector. Retrying the seek must read it again, not reuse the failed sector.
TEST_F(CDROMControllerTest, SeekRetryRereadsPhysicalDisc)
{
  // The same-sector reuse only happens with the threaded reader.
  ASSERT_TRUE(CDROMAsyncReader::ProcessStartup(nullptr));
  const ScopedGuard stop_reader = [this]() { StopReader(); };
  m_disc->SetPhysicalDevice(true);
  g_settings.cdrom_physical_readahead_sectors = 8;
  CDROM::UpdateReadaheadSectors();
  ASSERT_EQ(CDROMAsyncReader::GetReadaheadCount(), 8u);

  m_disc->fail_lba = CDImage::Position{0, 3, 0}.ToLBA();
  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> failed = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(failed.has_value());
  EXPECT_EQ(failed->cause, INT_ERROR);

  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> retried = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(retried.has_value());
  EXPECT_EQ(retried->cause, INT_COMPLETE);
}

// A position query on a physical disc reads the drive, but mustn't wait for the readahead buffer to fill first.
TEST_F(CDROMControllerTest, GetlocPDoesNotWaitForPhysicalReadahead)
{
  ASSERT_TRUE(CDROMAsyncReader::ProcessStartup(nullptr));
  const ScopedGuard stop_reader = [this]() { StopReader(); };
  m_disc->SetPhysicalDevice(true);
  g_settings.cdrom_physical_readahead_sectors = 32;
  CDROM::UpdateReadaheadSectors();
  ASSERT_EQ(CDROMAsyncReader::GetReadaheadCount(), 32u);

  // Filling the buffer takes 160 ms, but the seek only waits for the first sector.
  m_disc->read_delay_ms = 5;
  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);

  // Let the position move on from the seek target, so GetlocP has to read the disc.
  Run(Milliseconds(20));
  ASSERT_EQ(Command(0x11).cause, INT_ACK);
  EXPECT_LT(CDROMAsyncReader::GetBufferedSectorCount(), 32u);

  // Readahead carries on afterwards.
  Timer timer;
  while (CDROMAsyncReader::GetBufferedSectorCount() < 32u && timer.GetTimeSeconds() < 5.0)
    Timer::NanoSleep(UINT64_C(1000000));
  EXPECT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 32u);
}

// If the sector being read fails while a position query waits for it, readahead must stay stopped.
TEST_F(CDROMControllerTest, GetlocPDoesNotResumeReadaheadAfterFailedRead)
{
  ASSERT_TRUE(CDROMAsyncReader::ProcessStartup(nullptr));
  const ScopedGuard stop_reader = [this]() { StopReader(); };
  m_disc->SetPhysicalDevice(true);
  g_settings.cdrom_physical_readahead_sectors = 32;
  CDROM::UpdateReadaheadSectors();
  ASSERT_EQ(CDROMAsyncReader::GetReadaheadCount(), 32u);

  // The seek waits for the first sector, then GetlocP waits for the second, which fails.
  m_disc->read_delay_ms = 5;
  m_disc->fail_lba = CDImage::Position{0, 3, 1}.ToLBA();
  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  Run(Milliseconds(20));
  ASSERT_EQ(Command(0x11).cause, INT_ACK);

  // Give a wrongly resumed worker time to read more.
  Timer::NanoSleep(UINT64_C(100000000));
  EXPECT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 2u);
}

// A position query that arrives with a seek queued waits for the seek, but not for the buffer to fill after it.
TEST_F(CDROMControllerTest, UncachedReadDoesNotWaitForReadaheadAfterQueuedSeek)
{
  ASSERT_TRUE(CDROMAsyncReader::ProcessStartup(nullptr));
  const ScopedGuard stop_reader = [this]() { StopReader(); };
  m_disc->SetPhysicalDevice(true);
  g_settings.cdrom_physical_readahead_sectors = 32;
  CDROM::UpdateReadaheadSectors();
  ASSERT_EQ(CDROMAsyncReader::GetReadaheadCount(), 32u);

  m_disc->read_delay_ms = 5;
  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);

  // Queue a seek while the worker is still reading ahead, then read the disc before it starts.
  const CDImage::LBA seek_lba = CDImage::Position{0, 10, 0}.ToLBA();
  CDROMAsyncReader::QueueReadSector(seek_lba);
  CDImage::SubChannelQ subq = {};
  ASSERT_TRUE(CDROMAsyncReader::ReadSectorUncached(CDImage::Position{0, 5, 0}.ToLBA(), &subq, nullptr));
  EXPECT_LT(CDROMAsyncReader::GetBufferedSectorCount(), 32u);

  // Readahead carries on from the seek target afterwards.
  CDROMAsyncReader::WaitForIdle();
  EXPECT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 32u);
  EXPECT_EQ(CDROMAsyncReader::GetLastReadSector(), seek_lba);
}

// An earlier failed read mustn't stop readahead after a seek queued since, or nothing would ever be read there.
TEST_F(CDROMControllerTest, UncachedReadResumesReadaheadAfterSeekPastFailedRead)
{
  ASSERT_TRUE(CDROMAsyncReader::ProcessStartup(nullptr));
  const ScopedGuard stop_reader = [this]() { StopReader(); };
  m_disc->SetPhysicalDevice(true);
  g_settings.cdrom_physical_readahead_sectors = 8;
  CDROM::UpdateReadaheadSectors();
  ASSERT_EQ(CDROMAsyncReader::GetReadaheadCount(), 8u);

  // Readahead stops at the failed second sector.
  m_disc->fail_lba = CDImage::Position{0, 3, 1}.ToLBA();
  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  CDROMAsyncReader::WaitForIdle();
  ASSERT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 2u);

  // Read the disc before the worker starts the new seek.
  const CDImage::LBA seek_lba = CDImage::Position{0, 10, 0}.ToLBA();
  CDROMAsyncReader::QueueReadSector(seek_lba);
  CDImage::SubChannelQ subq = {};
  ASSERT_TRUE(CDROMAsyncReader::ReadSectorUncached(CDImage::Position{0, 5, 0}.ToLBA(), &subq, nullptr));

  CDROMAsyncReader::WaitForIdle();
  EXPECT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 8u);
  EXPECT_EQ(CDROMAsyncReader::GetLastReadSector(), seek_lba);
}

// Waiting for the reader to be idle must include readahead that was restarted but hasn't begun yet.
TEST_F(CDROMControllerTest, WaitForIdleWaitsForRestartedReadahead)
{
  ASSERT_TRUE(CDROMAsyncReader::ProcessStartup(nullptr));
  const ScopedGuard stop_reader = [this]() { StopReader(); };
  m_disc->SetPhysicalDevice(true);
  g_settings.cdrom_physical_readahead_sectors = 32;
  CDROM::UpdateReadaheadSectors();
  ASSERT_EQ(CDROMAsyncReader::GetReadaheadCount(), 32u);

  m_disc->read_delay_ms = 1;
  ASSERT_EQ(Command(0x02, {0x00, 0x03, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  CDROMAsyncReader::WaitForIdle();
  ASSERT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 32u);

  // A buffer hit frees a slot and restarts readahead, which must finish before the reader counts as idle.
  CDROMAsyncReader::QueueReadSector(CDROMAsyncReader::GetLastReadSector() + 1);
  CDROMAsyncReader::WaitForIdle();
  EXPECT_EQ(CDROMAsyncReader::GetBufferedSectorCount(), 32u);
}

// Hardware: a GetStat during a long seek means the seek's INT2 is never sent, but the seek still finishes.
TEST_F(CDROMControllerTest, CommandDuringSeekSuppressesComplete)
{
  ASSERT_EQ(Command(0x02, {0x60, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  Run(Milliseconds(20));

  const Response stat = Command(0x01);
  EXPECT_EQ(stat.cause, INT_ACK);
  EXPECT_EQ(stat.bytes.at(0), STAT_SEEKING | STAT_MOTOR_ON);

  EXPECT_FALSE(WaitForInterrupt(Seconds(3.0)).has_value());
  EXPECT_EQ(Command(0x01).bytes.at(0), STAT_MOTOR_ON);
}

TEST_F(CDROMControllerTest, PauseCompletes)
{
  ReadSectors({0x10, 0x00, 0x00}, 4);
  ASSERT_EQ(Command(0x09).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
}

// Hardware: Pause still acknowledges with the read bit, and a GetStat straight after it drops Pause's INT2.
TEST_F(CDROMControllerTest, CommandAfterPauseSuppressesComplete)
{
  ReadSectors({0x10, 0x00, 0x00}, 4);
  const Response ack = Command(0x09);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), STAT_READING | STAT_MOTOR_ON);

  EXPECT_EQ(Command(0x01).cause, INT_ACK);
  EXPECT_FALSE(WaitForInterrupt(Seconds(3.0)).has_value());
  EXPECT_EQ(Command(0x01).bytes.at(0), STAT_MOTOR_ON);
}

// Hardware: a GetStat 8 frames after Stop drops Stop's INT2, the motor still stops.
TEST_F(CDROMControllerTest, CommandDuringStopSuppressesComplete)
{
  ReadSectors({0x30, 0x22, 0x57}, 16);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  Run(Milliseconds(130));
  EXPECT_EQ(Command(0x01).cause, INT_ACK);
  EXPECT_FALSE(WaitForInterrupt(Seconds(3.0)).has_value());
  EXPECT_EQ(Command(0x01).bytes.at(0), 0x00);
}

// Hardware: a command with the wrong number of parameters still gets an error, verified on vC0 only.
TEST_F(CDROMControllerTest, RejectedCommandDuringStop)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  Run(Milliseconds(130));
  const Response error = Command(0x02);
  EXPECT_EQ(error.cause, INT_ERROR);
  EXPECT_EQ(error.bytes.at(1), 0x20);
}

// Hardware: a completion that is already waiting for the host survives a new command, and comes out first.
TEST_F(CDROMControllerTest, QueuedCompleteSurvivesCommand)
{
  WriteCommand(0x08);
  Run(Seconds(1.5));

  const std::optional<Response> ack = WaitForInterrupt(Milliseconds(1));
  ASSERT_TRUE(ack.has_value());
  EXPECT_EQ(ack->cause, INT_ACK);

  WriteCommand(0x01);
  const std::optional<Response> complete = WaitForInterrupt(Milliseconds(50));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), 0x00);

  const std::optional<Response> stat = WaitForInterrupt(Milliseconds(50));
  ASSERT_TRUE(stat.has_value());
  EXPECT_EQ(stat->cause, INT_ACK);
}

// GetID's INT2 is waiting to be delivered after its INT3 was cleared, and the next command is waiting for the INT2.
TEST_F(CDROMControllerTest, LoadStateWithDelayedInterrupt)
{
  for (const bool memory_state : {false, true})
  {
    SCOPED_TRACE(memory_state);
    const std::vector<u8> idle_state = SaveState(memory_state);
    WriteCommand(0x1A);
    Run(Seconds(0.5));
    ASSERT_EQ(ReadCause() & 0x07, INT_ACK);
    CDROM::WriteRegister(3, 0x07);
    WriteCommand(0x01);
    ASSERT_EQ(ReadCause() & 0x07, 0);
    const std::vector<u8> delayed_state = SaveState(memory_state);

    LoadState(idle_state, memory_state);
    EXPECT_FALSE(WaitForInterrupt(Milliseconds(50)).has_value());

    LoadState(delayed_state, memory_state);
    for (const u8 cause : {INT_COMPLETE, INT_ACK})
    {
      const std::optional<Response> response = WaitForInterrupt(Milliseconds(50));
      ASSERT_TRUE(response.has_value());
      EXPECT_EQ(response->cause, cause);
    }
  }
}

// Reading out a sector after missing the next one queues another INT1, even when a command is about to execute.
TEST_F(CDROMControllerTest, LoadStateWithMissedSectorAndCommand)
{
  ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x06).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(2.0)).has_value());

  // Leave the next INT1 unacknowledged until the sector after it has been read.
  Run(Milliseconds(30));
  ASSERT_EQ(ReadCause() & 0x07, INT_DATA_READY);
  CDROM::WriteRegister(3, 0x07);
  WriteCommand(0x01);
  CDROM::WriteRegister(3, 0x80);
  for (u32 i = 0; i < 2048; i++)
    CDROM::ReadRegister(2);

  const std::vector<u8> states[] = {SaveState(false), SaveState(true)};
  const auto check_interrupts = [this]() {
    for (const u8 cause : {INT_DATA_READY, INT_ACK})
    {
      const std::optional<Response> response = WaitForInterrupt(Milliseconds(10));
      ASSERT_TRUE(response.has_value());
      EXPECT_EQ(response->cause, cause);
    }
  };
  check_interrupts();

  for (const bool memory_state : {false, true})
  {
    SCOPED_TRACE(memory_state);
    LoadState(states[memory_state], memory_state);
    check_interrupts();
  }
}

// Clearing BFRD rewinds the sector buffer, so data which was already read is needed again after loading.
TEST_F(CDROMControllerTest, LoadStateWithPartiallyReadSector)
{
  const auto read_header = []() {
    CDROM::WriteRegister(0, 0);
    CDROM::WriteRegister(3, 0x00);
    CDROM::WriteRegister(3, 0x80);
    std::array<u8, 4> header;
    for (u8& value : header)
      value = CDROM::ReadRegister(2);
    return header;
  };

  ASSERT_EQ(Command(0x0E, {0x20}).cause, INT_ACK);
  ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x06).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(2.0)).has_value());
  const std::array<u8, 4> header = read_header();

  for (const bool memory_state : {false, true})
  {
    SCOPED_TRACE(memory_state);
    const std::vector<u8> state = SaveState(memory_state);

    // Replace the contents of all sector buffers.
    for (u32 i = 0; i < 16; i++)
      ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());
    ASSERT_NE(read_header(), header);

    LoadState(state, memory_state);
    EXPECT_EQ(read_header(), header);
  }

  CPUTestHarness::TestMemoryState("CDROM", &CDROM::DoState, &CDROM::DoMemoryState, &CDROM::Reset);
}

// Hardware: the motor still reports as on while braking, GetTN returns the cached TOC, and the motor still stops.
TEST_F(CDROMControllerTest, StopReportsMotorOnWhileBraking)
{
  ReadSectors({0x30, 0x22, 0x57}, 16);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  Run(Milliseconds(125));

  const Response tn = Command(0x13);
  EXPECT_EQ(tn.cause, INT_ACK);
  EXPECT_EQ(tn.bytes, (std::vector<u8>{STAT_MOTOR_ON, 0x01, 0x01}));

  EXPECT_FALSE(WaitForInterrupt(Seconds(3.0)).has_value());
  EXPECT_EQ(Command(0x01).bytes.at(0), 0x00);
}

TEST_F(CDROMControllerTest, StopWhenStoppedCompletesQuickly)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());

  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Milliseconds(5));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), 0x00);
}

// A second Stop while braking makes the completion eligible again, without restarting the braking.
TEST_F(CDROMControllerTest, StopWhileBrakingCompletes)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  Run(Milliseconds(100));
  ASSERT_EQ(Command(0x01).cause, INT_ACK);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), 0x00);
  EXPECT_LT(ToMilliseconds(complete->time), 400.0);
}

// Pause doesn't interrupt the braking.
TEST_F(CDROMControllerTest, PauseWhileBrakingStillStops)
{
  ReadSectors({0x10, 0x00, 0x00}, 4);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  Run(Milliseconds(50));
  ASSERT_EQ(Command(0x09).cause, INT_ACK);
  const std::optional<Response> pause = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(pause.has_value());
  EXPECT_EQ(pause->cause, INT_COMPLETE);

  Run(Seconds(1.0));
  EXPECT_EQ(Command(0x01).bytes.at(0), 0x00);
}

// A seek while braking waits for the motor to stop, then spins it up again.
TEST_F(CDROMControllerTest, SeekWhileBrakingSpinsUp)
{
  ReadSectors({0x10, 0x00, 0x00}, 4);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  Run(Milliseconds(50));
  ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(5.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(complete->time), 1000.0);
}

// Hardware: Init with the motor stopped acknowledges as stopped, and completes ~1.82-1.85 s later with the motor on.
TEST_F(CDROMControllerTest, InitFromStopped)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());

  const Response ack = Command(0x0A);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), 0x00);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(complete->time), 1800.0);
  EXPECT_LT(ToMilliseconds(complete->time), 1900.0);
}

// MotorOn doesn't report the motor as on until it has spun up, which is also when it completes.
TEST_F(CDROMControllerTest, MotorOnFromStopped)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());

  const Response ack = Command(0x07);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), 0x00);

  // Getstat drops the completion, but a second MotorOn completes with the original spin-up.
  const GlobalTicks motor_on_time = m_command_time;
  Run(Milliseconds(50));
  EXPECT_EQ(Command(0x01).bytes.at(0), 0x00);
  EXPECT_EQ(Command(0x07).cause, INT_ACK);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(Now() - motor_on_time), 950.0);
  EXPECT_LT(ToMilliseconds(Now() - motor_on_time), 1050.0);
  EXPECT_FALSE(WaitForInterrupt(Seconds(2.0)).has_value());
  EXPECT_EQ(Command(0x07).cause, INT_ERROR);
}

// The completion still comes from the spin-up after loading a state.
TEST_F(CDROMControllerTest, LoadStateDuringMotorOn)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());
  ASSERT_EQ(Command(0x07).cause, INT_ACK);
  Run(Milliseconds(50));

  for (const bool memory_state : {false, true})
  {
    SCOPED_TRACE(memory_state);
    LoadState(SaveState(memory_state), memory_state);
    EXPECT_FALSE(WaitForInterrupt(Milliseconds(400)).has_value());
  }

  const std::optional<Response> complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(complete->time), 950.0);
  EXPECT_LT(ToMilliseconds(complete->time), 1050.0);
  EXPECT_FALSE(WaitForInterrupt(Seconds(2.0)).has_value());
}

// Init again during the spin-up from stopped completes when the spin-up does, not straight away.
TEST_F(CDROMControllerTest, InitWhileSpinningUp)
{
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());
  ASSERT_EQ(Command(0x0A).cause, INT_ACK);
  const GlobalTicks init_time = m_command_time;
  Run(Milliseconds(50));
  ASSERT_EQ(Command(0x01).cause, INT_ACK);

  const Response ack = Command(0x0A);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), 0x00);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(Now() - init_time), 1800.0);
  EXPECT_LT(ToMilliseconds(Now() - init_time), 1900.0);
  EXPECT_FALSE(WaitForInterrupt(Seconds(3.0)).has_value());
}

// A speed change set while stopped leaves the motor stopped, so Init still has to spin it up.
TEST_F(CDROMControllerTest, InitFromStoppedDuringSpeedChange)
{
  ASSERT_EQ(Command(0x0E, {0x80}).cause, INT_ACK);
  Run(Seconds(1.0));
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());
  ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);

  const Response ack = Command(0x0A);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), 0x00);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(complete->time), 1800.0);
  EXPECT_LT(ToMilliseconds(complete->time), 1900.0);
}

// Hardware: the game's sequence, GetTN and Init 8 frames after Stop. Init acknowledges with the motor on, waits for
// braking to finish, and there is only one INT2, Init's.
TEST_F(CDROMControllerTest, InitWhileBraking)
{
  ReadSectors({0x30, 0x22, 0x57}, 16);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  const GlobalTicks stop_time = m_command_time;
  Run(Milliseconds(125));

  EXPECT_EQ(Command(0x13).bytes.at(0), STAT_MOTOR_ON);
  const Response ack = Command(0x0A);
  EXPECT_EQ(ack.cause, INT_ACK);
  EXPECT_EQ(ack.bytes.at(0), STAT_MOTOR_ON);

  const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_GT(ToMilliseconds(complete->time), 1900.0);
  EXPECT_GT(ToMilliseconds(Now() - stop_time), 2000.0);

  EXPECT_FALSE(WaitForInterrupt(Seconds(3.0)).has_value());
  EXPECT_EQ(Command(0x01).bytes.at(0), STAT_MOTOR_ON);
}

// Init with the motor running is unchanged and fast.
TEST_F(CDROMControllerTest, InitWithMotorOn)
{
  ASSERT_EQ(Command(0x0A).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);
  EXPECT_EQ(complete->bytes.at(0), STAT_MOTOR_ON);
  EXPECT_LT(ToMilliseconds(complete->time), 200.0);
}

// Hardware: Stop after reading at 30:24 at single speed completes in 258-298ms, median 279ms. Published averages from
// an unknown position are 409ms (single) and 763ms (double).
TEST_F(CDROMControllerTest, StopTimeDependsOnPosition)
{
  ReadSectors({0x30, 0x24, 0x50}, 16);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  std::optional<Response> complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_NEAR(ToMilliseconds(complete->time), 279.0, 5.0);

  ReadSectors({0x00, 0x02, 0x00}, 16);
  ASSERT_EQ(Command(0x08).cause, INT_ACK);
  complete = WaitForInterrupt(Seconds(1.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_NEAR(ToMilliseconds(complete->time), 409.0, 5.0);
}

TEST_F(CDROMControllerTest, ReadTOCOnlyOnVC1AndLater)
{
  ASSERT_EQ(Command(0x1E).cause, INT_ACK);
  const std::optional<Response> complete = WaitForInterrupt(Seconds(2.0));
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->cause, INT_COMPLETE);

  // Hardware: vC0 rejects it as an invalid command.
  g_settings.cdrom_mechacon_version = CDROMMechaconVersion::VC0B;
  const Response error = Command(0x1E);
  EXPECT_EQ(error.cause, INT_ERROR);
  EXPECT_EQ(error.bytes, (std::vector<u8>{0x03, 0x40}));
}

// Hardware: setting double speed while stopped costs nothing over the spin-up and seek.
TEST_F(CDROMControllerTest, DoubleSpeedWhileStoppedIsFree)
{
  const auto seek_from_stopped = [this](u8 mode) {
    ASSERT_EQ(Command(0x08).cause, INT_ACK);
    ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());
    ASSERT_EQ(Command(0x0E, {mode}).cause, INT_ACK);
    ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
  };

  // Reference, already at double speed.
  ASSERT_EQ(Command(0x0E, {0x80}).cause, INT_ACK);
  Run(Seconds(1.0));
  ASSERT_NO_FATAL_FAILURE(seek_from_stopped(0x80));
  const std::optional<Response> reference = WaitForInterrupt(Seconds(5.0));
  ASSERT_TRUE(reference.has_value());

  ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);
  Run(Seconds(1.0));
  ASSERT_NO_FATAL_FAILURE(seek_from_stopped(0x80));
  const std::optional<Response> changed = WaitForInterrupt(Seconds(5.0));
  ASSERT_TRUE(changed.has_value());
  EXPECT_NEAR(ToMilliseconds(changed->time), ToMilliseconds(reference->time), 50.0);
}

// Hardware: setting single speed while stopped at double speed adds ~1.1 s over the spin-up and seek. The speed change
// is added on top, not overlapped.
TEST_F(CDROMControllerTest, SingleSpeedWhileStoppedAddsChange)
{
  const auto seek_from_stopped = [this]() {
    ASSERT_EQ(Command(0x08).cause, INT_ACK);
    ASSERT_TRUE(WaitForInterrupt(Seconds(1.0)).has_value());
    ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
  };

  // Reference, already at single speed.
  ASSERT_NO_FATAL_FAILURE(seek_from_stopped());
  const std::optional<Response> reference = WaitForInterrupt(Seconds(5.0));
  ASSERT_TRUE(reference.has_value());

  ASSERT_EQ(Command(0x0E, {0x80}).cause, INT_ACK);
  Run(Seconds(1.0));
  ASSERT_NO_FATAL_FAILURE(seek_from_stopped());
  const std::optional<Response> changed = WaitForInterrupt(Seconds(5.0));
  ASSERT_TRUE(changed.has_value());
  EXPECT_GT(ToMilliseconds(changed->time) - ToMilliseconds(reference->time), 700.0);
}

// At 5000%, two speed changes during a read saturate the next sector's delay. With the time since the last sector,
// that's beyond a TickCount, and disabling read speedup mustn't take it as a short sector and bring the next one
// forward.
TEST_F(CDROMControllerTest, DisableReadSpeedupKeepsSaturatedSpeedChange)
{
  static constexpr u32 PERCENT = Settings::MAX_CPU_OVERCLOCK_PERCENT;
  g_settings.cpu_overclock_enable = true;
  g_settings.SetCPUOverclockPercent(PERCENT);
  g_settings.UpdateOverclockActive();
  CDROM::CPUClockChanged(1, 1, false);

  ASSERT_EQ(Command(0x0E, {0x80}).cause, INT_ACK);
  Run(Seconds(2.0) * PERCENT / 100);
  ASSERT_EQ(Command(0x02, {0x00, 0x02, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x06).cause, INT_ACK);
  const std::optional<Response> sector = WaitForInterrupt(Seconds(3.0) * PERCENT / 100);
  ASSERT_TRUE(sector.has_value());
  ASSERT_EQ(sector->cause, INT_DATA_READY);

  ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x0E, {0x80}).cause, INT_ACK);
  Run(1000);

  const TimingEvent* drive_event = *TimingEvents::GetHeadEventPtr();
  while (drive_event && std::strcmp(drive_event->GetName(), "CDROM Drive Event") != 0)
    drive_event = drive_event->next;
  ASSERT_NE(drive_event, nullptr);
  ASSERT_GT(static_cast<s64>(drive_event->GetTicksSinceLastExecution()) + drive_event->GetTicksUntilNextExecution(),
            static_cast<s64>(std::numeric_limits<TickCount>::max()));

  const TickCount until_next_sector = drive_event->GetTicksUntilNextExecution();
  CDROM::DisableReadSpeedup();
  EXPECT_EQ(drive_event->GetTicksUntilNextExecution(), until_next_sector);
}

// Changing the clock speed during a seek doesn't change how long it takes in real time.
TEST_F(CDROMControllerTest, ClockChangeDuringSeekKeepsItsDuration)
{
  const auto seek_from_start = [this](GlobalTicks change_after, bool check_position) {
    ASSERT_EQ(Command(0x02, {0x00, 0x02, 0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
    ASSERT_TRUE(WaitForInterrupt(Seconds(3.0)).has_value());

    ASSERT_EQ(Command(0x02, {0x60, 0x00, 0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
    const GlobalTicks seek_time = m_command_time;
    GlobalTicks change_time = 0;
    if (change_after != 0)
    {
      Run(change_after - (Now() - seek_time));
      const u8 minute_before = check_position ? Command(0x11).bytes.at(5) : 0; // GetlocP absolute minute, BCD
      change_time = Now();
      g_settings.cpu_overclock_enable = true;
      g_settings.SetCPUOverclockPercent(400);
      g_settings.UpdateOverclockActive();
      CDROM::CPUClockChanged(1, 1, false);

      // The head shouldn't jump back to the start of the seek. Commands during a seek suppress its INT2, so stop here.
      if (check_position)
      {
        const u8 minute_after = Command(0x11).bytes.at(5);
        EXPECT_GE(minute_before, 0x20);
        EXPECT_TRUE(minute_after == minute_before || minute_after == minute_before + 1)
          << std::hex << +minute_before << " " << +minute_after;
        return;
      }
    }

    const std::optional<Response> complete = WaitForInterrupt(Seconds(10.0));
    ASSERT_TRUE(complete.has_value());
    EXPECT_EQ(complete->cause, INT_COMPLETE);
    m_last_duration =
      (change_after != 0) ? ((change_time - seek_time) + (Now() - change_time) / 4) : (Now() - seek_time);
  };

  seek_from_start(0, false);
  const GlobalTicks reference = m_last_duration;
  ASSERT_GT(ToMilliseconds(reference), 200.0);
  seek_from_start(reference / 2, false);

  // Seek times vary by a few ms with the disc's rotation when they start, the same as without a clock change.
  EXPECT_NEAR(ToMilliseconds(m_last_duration), ToMilliseconds(reference), 15.0);

  g_settings.cpu_overclock_enable = false;
  g_settings.UpdateOverclockActive();
  CDROM::CPUClockChanged(4, 1, true);
  seek_from_start(reference / 2, true);
}

// Hardware: a short seek written straight after an idle speed change finishes with the change, at ~550ms for single to
// double, ~650-1160ms (typically 820-850ms) for double to single.
TEST_F(CDROMControllerTest, SeekOverlapsSpeedChange)
{
  const auto seek_after_speed_change = [this](u8 mode, u8 frame) {
    ASSERT_EQ(Command(0x0E, {mode}).cause, INT_ACK);
    const GlobalTicks setmode_time = m_command_time;
    ASSERT_EQ(Command(0x02, {0x10, 0x00, frame}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
    const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
    ASSERT_TRUE(complete.has_value());
    EXPECT_EQ(complete->cause, INT_COMPLETE);
    m_last_duration = Now() - setmode_time;
  };

  ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(3.0)).has_value());

  seek_after_speed_change(0x80, 0x10);
  EXPECT_NEAR(ToMilliseconds(m_last_duration), 550.0, 15.0);
  seek_after_speed_change(0x00, 0x20);
  EXPECT_NEAR(ToMilliseconds(m_last_duration), 830.0, 15.0);
}

// Hardware: a speed change during a long seek overlaps with it instead of adding the full change time, and the
// Setmode replaces the seek's INT2. The seek's end is found by polling GetStat, as the hardware test did.
TEST_F(CDROMControllerTest, SpeedChangeOverlapsSeek)
{
  const auto seek_with_setmode = [this](u8 mode, u8 frame) {
    ASSERT_EQ(Command(0x02, {0x00, 0x02, 0x00}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
    ASSERT_TRUE(WaitForInterrupt(Seconds(3.0)).has_value());

    ASSERT_EQ(Command(0x02, {0x60, 0x00, frame}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
    const GlobalTicks seek_time = m_command_time;
    Run(Milliseconds(20));
    EXPECT_EQ(Command(0x0E, {mode}).bytes.at(0), STAT_SEEKING | STAT_MOTOR_ON);

    while (Command(0x01).bytes.at(0) & STAT_SEEKING)
      Run(Milliseconds(10));
    m_last_duration = Now() - seek_time;
  };

  seek_with_setmode(0x00, 0x00);
  const double plain_ms = ToMilliseconds(m_last_duration);
  seek_with_setmode(0x80, 0x10);
  EXPECT_NEAR(ToMilliseconds(m_last_duration), plain_ms + 160.0, 30.0);
}

// Hardware: switching the speed back during a change doesn't cancel it. A seek straight after completes 0.93-1.26s
// after the first Setmode.
TEST_F(CDROMControllerTest, SpeedChangeBackDoesNotCancel)
{
  const auto toggle_then_seek = [this](u8 first_mode, u8 second_mode, double delay_ms, u8 frame) {
    ASSERT_EQ(Command(0x0E, {first_mode}).cause, INT_ACK);
    const GlobalTicks setmode_time = m_command_time;
    Run(Milliseconds(delay_ms));
    ASSERT_EQ(Command(0x0E, {second_mode}).cause, INT_ACK);
    ASSERT_EQ(Command(0x02, {0x10, 0x00, frame}).cause, INT_ACK);
    ASSERT_EQ(Command(0x15).cause, INT_ACK);
    const std::optional<Response> complete = WaitForInterrupt(Seconds(3.0));
    ASSERT_TRUE(complete.has_value());
    EXPECT_EQ(complete->cause, INT_COMPLETE);
    m_last_duration = Now() - setmode_time;
    Run(Seconds(1.0));
  };

  ASSERT_EQ(Command(0x02, {0x10, 0x00, 0x00}).cause, INT_ACK);
  ASSERT_EQ(Command(0x15).cause, INT_ACK);
  ASSERT_TRUE(WaitForInterrupt(Seconds(3.0)).has_value());

  u8 frame = 0x10;
  for (const double delay_ms : {50.0, 150.0, 300.0})
  {
    SCOPED_TRACE(testing::Message() << "delay=" << delay_ms);
    toggle_then_seek(0x80, 0x00, delay_ms, frame);
    EXPECT_GE(ToMilliseconds(m_last_duration), 930.0);
    EXPECT_LE(ToMilliseconds(m_last_duration), 1260.0);
    frame += 0x10;

    // Start at double speed for the other direction.
    ASSERT_EQ(Command(0x0E, {0x80}).cause, INT_ACK);
    Run(Seconds(1.5));
    toggle_then_seek(0x00, 0x80, delay_ms, frame);
    EXPECT_GE(ToMilliseconds(m_last_duration), 930.0);
    EXPECT_LE(ToMilliseconds(m_last_duration), 1260.0);
    frame += 0x10;
    ASSERT_EQ(Command(0x0E, {0x00}).cause, INT_ACK);
    Run(Seconds(1.5));
  }
}
