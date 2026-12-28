// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "controller.h"
#include "memory_card_image.h"
#include "timing_event.h"

#include "common/bitfield.h"

#include <array>
#include <memory>
#include <string>
#include <string_view>

class MemoryCard final
{
public:
  MemoryCard(u32 index);
  ~MemoryCard();

  static constexpr u32 STATE_SIZE = 1 + 1 + 2 + 1 + 1 + 1 + MemoryCardImage::DATA_SIZE + 1;

  static std::unique_ptr<MemoryCard> Create(u32 index);
  static std::unique_ptr<MemoryCard> Open(u32 index, std::string path);

  const MemoryCardImage::DataArray& GetData() const { return m_data; }
  MemoryCardImage::DataArray& GetData() { return m_data; }
  const std::string& GetPath() const { return m_path; }

  void Reset();
  void Flush();
  void SetIndex(u32 index);
  bool DoState(StateWrapper& sw, bool ignore_state_on_data_mismatch = false, bool* data_mismatch = nullptr);

  /// Loads the state including the card data. QueueFileSave() should be called once the events have been loaded.
  bool LoadRewindState(StateWrapper& sw);

  /// Saves the card to its file after a delay, if it has unsaved changes.
  void QueueFileSave();

  void ResetTransferState();
  bool Transfer(const u8 data_in, u8* data_out);
  ALWAYS_INLINE bool IsTransferring() const { return m_state != State::Idle; }

  bool IsOrWasRecentlyWriting() const;

  void Format();

private:
  static constexpr u16 ADDRESS_MASK = 0x3FF;
  static constexpr u8 OFFSET_MASK = 0x7F;

  // Card data follows the header fields, and is followed by m_changed.
  static constexpr u32 STATE_DATA_OFFSET = STATE_SIZE - MemoryCardImage::DATA_SIZE - 1;

  // save in three seconds, that should be long enough for everything to finish writing
  static constexpr u32 SAVE_DELAY_IN_SECONDS = 5;

  union FLAG
  {
    u8 bits;

    BitField<u8, bool, 3, 1> no_write_yet;
    BitField<u8, bool, 2, 1> write_error;
  };

  enum class State : u8
  {
    Idle,
    Command,

    ReadCardID1,
    ReadCardID2,
    ReadAddressMSB,
    ReadAddressLSB,
    ReadACK1,
    ReadACK2,
    ReadConfirmAddressMSB,
    ReadConfirmAddressLSB,
    ReadData,
    ReadChecksum,
    ReadEnd,

    WriteCardID1,
    WriteCardID2,
    WriteAddressMSB,
    WriteAddressLSB,
    WriteData,
    WriteChecksum,
    WriteACK1,
    WriteACK2,
    WriteEnd,

    GetIDCardID1,
    GetIDCardID2,
    GetIDACK1,
    GetIDACK2,
    GetID1,
    GetID2,
    GetID3,
    GetID4,
  };

  static TickCount GetSaveDelayInTicks();

  static std::string GetOSDMessageKey(u32 index);

  bool SaveIfChanged(bool display_osd_message);

  State m_state = State::Idle;
  FLAG m_FLAG = {};
  u16 m_address = 0;
  u8 m_sector_offset = 0;
  u8 m_checksum = 0;
  u8 m_last_byte = 0;
  bool m_changed = false;

  TimingEvent m_save_event;
  std::string m_path;
  u32 m_index;

  MemoryCardImage::DataArray m_data{};
};
