// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "memory_card.h"
#include "game_list.h"
#include "host.h"
#include "system_private.h"

#include "util/imgui_manager.h"
#include "util/state_wrapper.h"
#include "util/translation.h"

#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/string_util.h"

#include "IconsEmoji.h"
#include "IconsPromptFont.h"
#include "fmt/format.h"

#include <atomic>

LOG_CHANNEL(MemoryCard);

static constexpr std::array<const char*, NUM_CONTROLLER_AND_CARD_PORTS> s_event_names = {{
  "Memory Card 1 Host Flush",
  "Memory Card 2 Host Flush",
  "Memory Card 3 Host Flush",
  "Memory Card 4 Host Flush",
  "Memory Card 5 Host Flush",
  "Memory Card 6 Host Flush",
  "Memory Card 7 Host Flush",
  "Memory Card 8 Host Flush",
}};

// Set while an async save is in progress for the card in this slot.
static std::array<std::atomic_bool, NUM_CONTROLLER_AND_CARD_PORTS> s_save_pending;

MemoryCard::MemoryCard(u32 index)
  : m_save_event(
      s_event_names[index], GetSaveDelayInTicks(), GetSaveDelayInTicks(),
      [](void* param, TickCount ticks) { static_cast<MemoryCard*>(param)->SaveIfChanged(true); }, this),
    m_index(index)
{
  m_FLAG.no_write_yet = true;
}

MemoryCard::~MemoryCard()
{
  SaveIfChanged(false);

  // the file has to be written before the card goes away, it may be reopened straight after
  s_save_pending[m_index].wait(true, std::memory_order_acquire);
}

void MemoryCard::SetIndex(u32 index)
{
  if (m_index == index)
    return;

  // Wait for pending saves, they use the index.
  Flush();
  m_index = index;
}

TickCount MemoryCard::GetSaveDelayInTicks()
{
  // Five seconds of CPU ticks no longer fits in a TickCount above ~1268%, so saturate. A shorter delay at extreme
  // overclocks only means the card may be flushed to disk before the game has finished writing, then again after.
  return System::ScaleAndClampTicksToOverclock(System::MASTER_CLOCK * SAVE_DELAY_IN_SECONDS);
}

std::string MemoryCard::GetOSDMessageKey(u32 index)
{
  return fmt::format("MemoryCard{}", index);
}

void MemoryCard::Reset()
{
  ResetTransferState();
  SaveIfChanged(true);
  m_FLAG.no_write_yet = true;
}

void MemoryCard::Flush()
{
  SaveIfChanged(true);
  s_save_pending[m_index].wait(true, std::memory_order_acquire);
}

bool MemoryCard::DoState(StateWrapper& sw, bool ignore_state_on_data_mismatch, bool* data_mismatch)
{
  if (sw.IsReading())
  {
    if (ignore_state_on_data_mismatch)
    {
      if ((sw.GetDataSize() - sw.GetPosition()) < STATE_SIZE)
        return false;

      if (std::memcmp(sw.GetData() + sw.GetPosition() + STATE_DATA_OFFSET, m_data.data(), m_data.size()) != 0)
      {
        WARNING_LOG("Memory card {} data mismatch. Using current data via instant-replugging.", m_index + 1u);
        System::SetTaint(System::Taint::MemoryCardMismatch);
        sw.SkipBytes(STATE_SIZE);
        Reset();
        if (data_mismatch)
          *data_mismatch = true;
        return !sw.HasError();
      }

      // Don't save here, the card may be partway through a sector write. Drop the pending save too, its time is
      // from this session. The card is saved on the next write or at shutdown instead.
      DEV_LOG("Card {} data matches, copying state", m_index + 1u);
      m_save_event.Deactivate();
    }
    else
    {
      SaveIfChanged(true);
    }
  }

  // Unsaved changes to matching card data must not be dropped. Always false after SaveIfChanged() above.
  const bool live_changed = m_changed;

  sw.Do(&m_state, State::GetID4);
  sw.Do(&m_FLAG.bits);
  sw.Do(&m_address);
  sw.Do(&m_sector_offset);
  sw.Do(&m_checksum);
  sw.Do(&m_last_byte);
  sw.Do(&m_data);
  sw.Do(&m_changed);

  if (sw.IsReading())
  {
    m_sector_offset &= OFFSET_MASK;
    m_changed |= live_changed;
  }

  return !sw.HasError();
}

bool MemoryCard::LoadRewindState(StateWrapper& sw)
{
  if ((sw.GetDataSize() - sw.GetPosition()) < STATE_SIZE)
    return false;

  // The file may have been written since the state was saved, so m_changed from the state can't be used.
  const bool changed =
    (m_changed || std::memcmp(sw.GetData() + sw.GetPosition() + STATE_DATA_OFFSET, m_data.data(), m_data.size()) != 0);

  // Don't save the data that is being replaced, the game may not have finished writing it.
  m_changed = false;
  if (!DoState(sw))
    return false;

  m_changed = changed;
  return true;
}

void MemoryCard::ResetTransferState()
{
  m_state = State::Idle;
  m_address = 0;
  m_sector_offset = 0;
  m_checksum = 0;
  m_last_byte = 0;
}

bool MemoryCard::Transfer(const u8 data_in, u8* data_out)
{
  bool ack = false;
#if defined(_DEBUG) || defined(_DEVEL)
  const State old_state = m_state;
#endif

  switch (m_state)
  {

#define FIXED_REPLY_STATE(state, reply, ack_value, next_state)                                                         \
  case state:                                                                                                          \
  {                                                                                                                    \
    *data_out = reply;                                                                                                 \
    ack = ack_value;                                                                                                   \
    m_state = next_state;                                                                                              \
  }                                                                                                                    \
  break;

#define ADDRESS_STATE_MSB(state, next_state)                                                                           \
  case state:                                                                                                          \
  {                                                                                                                    \
    *data_out = 0x00;                                                                                                  \
    ack = true;                                                                                                        \
    m_address = (m_address & u16(0x00FF)) | (ZeroExtend16(data_in) << 8);                                              \
    m_state = next_state;                                                                                              \
  }                                                                                                                    \
  break;

#define ADDRESS_STATE_LSB(state, next_state)                                                                           \
  case state:                                                                                                          \
  {                                                                                                                    \
    *data_out = m_last_byte;                                                                                           \
    ack = true;                                                                                                        \
    m_address = (m_address & u16(0xFF00)) | ZeroExtend16(data_in);                                                     \
    m_sector_offset = 0;                                                                                               \
    m_state = next_state;                                                                                              \
  }                                                                                                                    \
  break;

    // read state

    FIXED_REPLY_STATE(State::ReadCardID1, 0x5A, true, State::ReadCardID2);
    FIXED_REPLY_STATE(State::ReadCardID2, 0x5D, true, State::ReadAddressMSB);
    ADDRESS_STATE_MSB(State::ReadAddressMSB, State::ReadAddressLSB);
    ADDRESS_STATE_LSB(State::ReadAddressLSB, State::ReadACK1);
    // NOTE: original cards take an extra ~31000 cycles to ACK this byte, which isn't emulated.
    FIXED_REPLY_STATE(State::ReadACK1, 0x5C, true, State::ReadACK2);
    FIXED_REPLY_STATE(State::ReadACK2, 0x5D, true, State::ReadConfirmAddressMSB);

    // Official cards confirm invalid sectors as FFFFh, and end the transfer there.
    FIXED_REPLY_STATE(State::ReadConfirmAddressMSB, (m_address > ADDRESS_MASK) ? 0xFF : Truncate8(m_address >> 8), true,
                      State::ReadConfirmAddressLSB);

    case State::ReadConfirmAddressLSB:
    {
      const bool valid = (m_address <= ADDRESS_MASK);
      *data_out = valid ? Truncate8(m_address) : 0xFF;
      ack = valid;
      m_state = valid ? State::ReadData : State::Idle;
    }
    break;

    case State::ReadData:
    {
      const u8 bits = (m_address <= ADDRESS_MASK) ?
                        m_data[ZeroExtend32(m_address) * MemoryCardImage::FRAME_SIZE + m_sector_offset] :
                        0xFF;
      if (m_sector_offset == 0)
      {
        DEV_LOG("Reading memory card sector {}", m_address);
        m_checksum = Truncate8(m_address >> 8) ^ Truncate8(m_address) ^ bits;
        System::OnMemoryCardAccessed();
      }
      else
      {
        m_checksum ^= bits;
      }

      *data_out = bits;
      ack = true;

      m_sector_offset++;
      if (m_sector_offset == MemoryCardImage::FRAME_SIZE)
      {
        m_state = State::ReadChecksum;
        m_sector_offset = 0;
      }
    }
    break;

      FIXED_REPLY_STATE(State::ReadChecksum, m_checksum, true, State::ReadEnd);
      FIXED_REPLY_STATE(State::ReadEnd, 0x47, false, State::Idle);

      // write state

      FIXED_REPLY_STATE(State::WriteCardID1, 0x5A, true, State::WriteCardID2);
      FIXED_REPLY_STATE(State::WriteCardID2, 0x5D, true, State::WriteAddressMSB);
      ADDRESS_STATE_MSB(State::WriteAddressMSB, State::WriteAddressLSB);
      ADDRESS_STATE_LSB(State::WriteAddressLSB, State::WriteData);

    case State::WriteData:
    {
      if (m_sector_offset == 0)
      {
        INFO_LOG("Writing memory card sector {}", m_address);
        m_checksum = Truncate8(m_address >> 8) ^ Truncate8(m_address) ^ data_in;
        m_FLAG.no_write_yet = false;
        System::OnMemoryCardAccessed();
      }
      else
      {
        m_checksum ^= data_in;
      }

      if (m_address <= ADDRESS_MASK)
      {
        const u32 offset = ZeroExtend32(m_address) * MemoryCardImage::FRAME_SIZE + m_sector_offset;
        m_changed |= (m_data[offset] != data_in);
        m_data[offset] = data_in;
      }

      *data_out = m_last_byte;
      ack = true;

      m_sector_offset++;
      if (m_sector_offset == MemoryCardImage::FRAME_SIZE)
      {
        m_state = State::WriteChecksum;
        m_sector_offset = 0;
        QueueFileSave();
      }
    }
    break;

    case State::WriteChecksum:
    {
      // The checksum is replaced by the end byte: 47h=Good, 4Eh=BadChecksum, FFh=BadSector.
      // psx-spx doesn't say whether a bad checksum still writes the data, or whether a bad sector
      // clears the FLAG bit. Here, both do.
      m_checksum = (m_address > ADDRESS_MASK) ? 0xFF : ((data_in == m_checksum) ? 0x47 : 0x4E);
      *data_out = m_last_byte;
      ack = true;
      m_state = State::WriteACK1;
    }
    break;

      FIXED_REPLY_STATE(State::WriteACK1, 0x5C, true, State::WriteACK2);
      FIXED_REPLY_STATE(State::WriteACK2, 0x5D, true, State::WriteEnd);
      FIXED_REPLY_STATE(State::WriteEnd, m_checksum, false, State::Idle);

      // TODO: This really needs a proper buffer system...
      FIXED_REPLY_STATE(State::GetIDCardID1, 0x5A, true, State::GetIDCardID2);
      FIXED_REPLY_STATE(State::GetIDCardID2, 0x5D, true, State::GetIDACK1);
      FIXED_REPLY_STATE(State::GetIDACK1, 0x5C, true, State::GetIDACK2);
      FIXED_REPLY_STATE(State::GetIDACK2, 0x5D, true, State::GetID1);
      FIXED_REPLY_STATE(State::GetID1, 0x04, true, State::GetID2);
      FIXED_REPLY_STATE(State::GetID2, 0x00, true, State::GetID3);
      FIXED_REPLY_STATE(State::GetID3, 0x00, true, State::GetID4);
      FIXED_REPLY_STATE(State::GetID4, 0x80, false, State::Idle);

      // new command
    case State::Idle:
    {
      // select device
      if (data_in == 0x81)
      {
        *data_out = 0xFF;
        ack = true;
        m_state = State::Command;
      }
    }
    break;

    case State::Command:
    {
      switch (data_in)
      {
        case 0x52: // read data
        {
          *data_out = m_FLAG.bits;
          ack = true;
          m_state = State::ReadCardID1;
        }
        break;

        case 0x57: // write data
        {
          *data_out = m_FLAG.bits;
          ack = true;
          m_state = State::WriteCardID1;
        }
        break;

        case 0x53: // get id
        {
          *data_out = m_FLAG.bits;
          ack = true;
          m_state = State::GetIDCardID1;
        }
        break;

        default:
          [[unlikely]]
          {
            ERROR_LOG("Invalid command 0x{:02X}", data_in);
            *data_out = m_FLAG.bits;
            ack = false;
            m_state = State::Idle;
          }
      }
    }
    break;

    default:
      UnreachableCode();
      break;
  }

  DEBUG_LOG("Transfer, old_state={}, new_state={}, data_in=0x{:02X}, data_out=0x{:02X}, ack={}",
            static_cast<u32>(old_state), static_cast<u32>(m_state), data_in, *data_out, ack ? "true" : "false");
  m_last_byte = data_in;
  return ack;
}

bool MemoryCard::IsOrWasRecentlyWriting() const
{
  return (m_state == State::WriteData || m_save_event.IsActive());
}

std::unique_ptr<MemoryCard> MemoryCard::Create(u32 index)
{
  std::unique_ptr<MemoryCard> mc = std::make_unique<MemoryCard>(index);
  mc->Format();
  mc->m_changed = false;
  return mc;
}

std::unique_ptr<MemoryCard> MemoryCard::Open(u32 index, std::string path)
{
  std::unique_ptr<MemoryCard> mc = std::make_unique<MemoryCard>(index);
  mc->m_path = std::move(path);

  Error error;
  if (!FileSystem::FileExists(mc->m_path.c_str())) [[unlikely]]
  {
    mc->Format();
    mc->m_changed = false;
  }
  else if (!MemoryCardImage::LoadFromFile(&mc->m_data, mc->m_path.c_str(), &error)) [[unlikely]]
  {
    Host::AddIconOSDMessage(
      OSDMessageType::Error, GetOSDMessageKey(index), ICON_EMOJI_WARNING,
      fmt::format(TRANSLATE_FS("MemoryCard", "Memory Card {} could not be read."), index + 1),
      fmt::format(TRANSLATE_FS("MemoryCard", "File: {0}\nError: {1}\nThe memory card will NOT be saved.\nYou must "
                                             "delete the memory card manually if you want to save."),
                  Path::GetFileName(mc->m_path), error.GetDescription()));
    mc->Format();
    mc->m_path = {};
    mc->m_changed = false;
  }

  return mc;
}

void MemoryCard::Format()
{
  MemoryCardImage::Format(&m_data);
  m_changed = true;
}

bool MemoryCard::SaveIfChanged(bool display_osd_message)
{
  m_save_event.Deactivate();

  if (!m_changed)
    return true;

  m_changed = false;

  if (m_path.empty())
    return false;

  // If the previous save is still in progress, wait for it, otherwise the writes could land out of order.
  s_save_pending[m_index].wait(true, std::memory_order_acquire);
  s_save_pending[m_index].store(true, std::memory_order_release);

  // Game state has to be read on the core thread.
  Host::QueueAsyncTask([this, data = m_data, display_osd_message, game_path = System::GetGamePath()]() mutable {
    const std::string_view filename = Path::GetFileName(m_path);
    INFO_LOG("Saving memory card to {}...", filename);

    // Compare against the current file, because m_changed only says that a byte was changed at some point:
    //  - If the contents are the same, e.g. data was changed and then changed back, there is nothing to write.
    //  - If only the write test frame differs, write the file, but don't tell the user that the card was saved. The
    //    BIOS and games write to this frame when checking the card, and can write different contents, e.g. the BIOS
    //    writes a copy of the header on boot, then the game writes something else in its load menu, so it flips between
    //    the two every session. It's still written so that no data is lost if a game does store something there.
    // If the file can't be read, it's always written, and the message is shown.
    bool file_differs = true;
    bool show_saved_message = display_osd_message;
    if (MemoryCardImage::DataArray file_data; MemoryCardImage::LoadFromFile(&file_data, m_path.c_str(), nullptr))
    {
      static constexpr u32 TEST_FRAME_OFFSET = MemoryCardImage::WRITE_TEST_FRAME * MemoryCardImage::FRAME_SIZE;
      file_differs = (file_data != data);
      std::memcpy(&file_data[TEST_FRAME_OFFSET], &data[TEST_FRAME_OFFSET], MemoryCardImage::FRAME_SIZE);
      show_saved_message &= (file_data != data);
    }

    Error error;
    if (!file_differs)
    {
      INFO_LOG("Memory card {} is unchanged, not writing.", filename);
    }
    else if (!MemoryCardImage::SaveToFile(data, m_path.c_str(), &error))
    {
      if (display_osd_message)
      {
        Host::AddIconOSDMessage(
          OSDMessageType::Error, GetOSDMessageKey(m_index), ICON_EMOJI_NO_ENTRY_SIGN,
          fmt::format(TRANSLATE_FS("MemoryCard", "Failed to save memory card {}."), m_index + 1),
          fmt::format(TRANSLATE_FS("MemoryCard", "File: {0}:\nError: {1}"), filename, error.GetDescription()));
      }
    }
    else if (show_saved_message)
    {
      // Game icon I/O is deliberately kept on the worker.
      std::string icon_path;
      {
        const auto lock = GameList::GetLock();
        const GameList::Entry* entry = GameList::GetEntryForPath(game_path);
        if (entry)
          icon_path = GameList::GetGameIconPath(entry, GameList::IconSource::Automatic);
      }
      if (icon_path.empty())
        icon_path = ICON_PF_MEMORY_CARD;

      Host::AddIconOSDMessage(OSDMessageType::Quick, GetOSDMessageKey(m_index), std::move(icon_path),
                              fmt::format(TRANSLATE_FS("MemoryCard", "Memory Card Slot {}"), m_index + 1),
                              fmt::format(TRANSLATE_FS("MemoryCard", "Saved card to '{}'."), filename));
    }

    // the card can be destroyed as soon as the flag is cleared, don't touch it afterwards
    std::atomic_bool& pending = s_save_pending[m_index];
    pending.store(false, std::memory_order_release);
    pending.notify_one();
  });

  return true;
}

void MemoryCard::QueueFileSave()
{
  // skip if there's nothing to save, the event is already pending, or we don't have a backing file
  if (!m_changed || m_save_event.IsActive() || m_path.empty())
    return;

  // save in one second, that should be long enough for everything to finish writing
  m_save_event.Schedule(GetSaveDelayInTicks());
}
