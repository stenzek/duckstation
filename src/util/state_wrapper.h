// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "common/fifo_queue.h"
#include "common/types.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

class SmallStringBase;

class StateWrapper
{
public:
  enum class Mode
  {
    Read,
    Write
  };

  StateWrapper(std::span<u8> data, Mode mode, u32 version);
  StateWrapper(std::span<const u8> data, Mode mode, u32 version);
  StateWrapper(const StateWrapper&) = delete;
  ~StateWrapper();

  ALWAYS_INLINE bool HasError() const { return m_error; }
  ALWAYS_INLINE bool IsReading() const { return (m_mode == Mode::Read); }
  ALWAYS_INLINE bool IsWriting() const { return (m_mode == Mode::Write); }
  ALWAYS_INLINE u32 GetVersion() const { return m_version; }
  ALWAYS_INLINE const u8* GetData() const { return m_data; }
  ALWAYS_INLINE size_t GetDataSize() const { return m_size; }
  ALWAYS_INLINE size_t GetPosition() const { return m_pos; }
  ALWAYS_INLINE void SetPosition(size_t pos) { m_pos = pos; }

  /// Overload for integral or floating-point types. Writes bytes as-is.
  template<typename T, std::enable_if_t<std::is_integral_v<T> || std::is_floating_point_v<T>, int> = 0>
  void Do(T* value_ptr)
  {
    if (m_mode == Mode::Read)
    {
      if (!ReadData(value_ptr, sizeof(T))) [[unlikely]]
        *value_ptr = static_cast<T>(0);
    }
    else
    {
      WriteData(value_ptr, sizeof(T));
    }
  }

  /// Overload for enum types. Uses the underlying type.
  template<typename T, std::enable_if_t<std::is_enum_v<T>, int> = 0>
  void Do(T* value_ptr)
  {
    using TType = std::underlying_type_t<T>;
    if (m_mode == Mode::Read)
    {
      TType temp;
      if (!ReadData(&temp, sizeof(temp))) [[unlikely]]
        temp = static_cast<TType>(0);

      *value_ptr = static_cast<T>(temp);
    }
    else
    {
      const TType temp = static_cast<TType>(*value_ptr);
      WriteData(&temp, sizeof(temp));
    }
  }

  /// Overload for enum types. Uses the underlying type, and sanitizes the value to the enum range.
  template<typename T,
           std::enable_if_t<std::is_enum_v<T> && std::is_unsigned_v<typename std::underlying_type_t<T>>, int> = 0>
  void Do(T* value_ptr, T max_value)
  {
    using TType = std::underlying_type_t<T>;
    if (m_mode == Mode::Read)
    {
      TType temp;
      if (!ReadData(&temp, sizeof(temp))) [[unlikely]]
        temp = static_cast<TType>(0);

      *value_ptr = (temp <= static_cast<TType>(max_value)) ? static_cast<T>(temp) : max_value;
    }
    else
    {
      const TType temp = static_cast<TType>(*value_ptr);
      WriteData(&temp, sizeof(temp));
    }
  }

  /// Overload for integral types. Clamps the value to the given range when reading.
  template<typename T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
  void DoClamped(T* value_ptr, T min_value, T max_value)
  {
    Do(value_ptr);
    if (m_mode == Mode::Read)
      *value_ptr = std::clamp(*value_ptr, min_value, max_value);
  }

  /// Overload for POD types, such as structs.
  template<typename T, std::enable_if_t<std::is_standard_layout_v<T> && std::is_trivial_v<T>, int> = 0>
  void DoPOD(T* value_ptr)
  {
    if (m_mode == Mode::Read)
    {
      if (!ReadData(value_ptr, sizeof(T))) [[unlikely]]
        std::memset(value_ptr, 0, sizeof(*value_ptr));
    }
    else
    {
      WriteData(value_ptr, sizeof(T));
    }
  }

  template<typename T>
  void DoArray(T* values, size_t count)
  {
    // bool is excluded because Do() normalizes it when reading.
    if constexpr ((std::is_arithmetic_v<T> && !std::is_same_v<T, bool>) || std::is_enum_v<T>)
    {
      DoBytes(values, sizeof(T) * count);
    }
    else
    {
      for (size_t i = 0; i < count; i++)
        Do(&values[i]);
    }
  }

  template<typename T>
  void DoPODArray(T* values, size_t count)
  {
    for (size_t i = 0; i < count; i++)
      DoPOD(&values[i]);
  }

  void DoBytes(void* data, size_t length);
  void DoBytesEx(void* data, size_t length, u32 version_introduced, const void* default_value);

  void Do(bool* value_ptr);
  void Do(std::string* value_ptr, size_t max_length);
  void Do(std::string_view* value_ptr);
  void Do(SmallStringBase* value_ptr, size_t max_length);

  template<typename T, size_t N>
  void Do(std::array<T, N>* data)
  {
    DoArray(data->data(), data->size());
  }

  template<typename T>
  void Do(std::vector<T>* data, size_t max_size)
  {
    u32 length = static_cast<u32>(data->size());
    Do(&length);
    if (m_mode == Mode::Read)
    {
      if ((m_error = (m_error || length > max_size || (((m_size - m_pos) / sizeof(T)) < length)))) [[unlikely]]
        return;

      data->resize(length);
    }

    DoArray(data->data(), data->size());
  }

  template<typename T, u32 CAPACITY>
  void Do(FIFOQueue<T, CAPACITY>* data)
  {
    u32 size = data->GetSize();
    Do(&size);

    if (m_mode == Mode::Read)
    {
      data->Clear();
      if (size == 0)
        return;

      const u32 bytes = size * sizeof(T);
      if ((m_error = (m_error || size > CAPACITY || ((m_size - m_pos) < bytes)))) [[unlikely]]
        return;

      data->PushRange(reinterpret_cast<const T*>(&m_data[m_pos]), size);
      m_pos += bytes;
    }
    else
    {
      if (size == 0)
        return;
      if ((m_error = (m_error || ((m_size - m_pos) < (size * sizeof(T)))))) [[unlikely]]
        return;

      if constexpr (std::is_standard_layout_v<T> && std::is_trivial_v<T>)
      {
        const u32 contig_size = data->GetContiguousSize();
        if (contig_size > 0)
        {
          const u32 contig_bytes = contig_size * sizeof(T);
          std::memcpy(&m_data[m_pos], data->GetReadPointer(), contig_bytes);
          m_pos += contig_bytes;
        }
        for (u32 i = contig_size; i < size; i++)
        {
          std::memcpy(&m_data[m_pos], &data->Peek(i), sizeof(T));
          m_pos += sizeof(T);
        }
      }
      else
      {
        for (u32 i = 0; i < size; i++)
          Do(const_cast<T*>(&data->Peek(i)));
      }
    }
  }

  bool DoMarker(const char* marker);
  bool DoMarkerEx(const char* marker, u32 version_introduced);

  template<typename T>
  void DoEx(T* data, u32 version_introduced, T default_value)
  {
    if (m_mode == Mode::Read && m_version < version_introduced) [[unlikely]]
    {
      *data = std::move(default_value);
      return;
    }

    Do(data);
  }

  template<typename T>
  T DoValue(T&& value)
  {
    Do(&value);
    return value;
  }

  void SkipBytes(size_t count)
  {
    if (m_mode != Mode::Read)
    {
      m_error = true;
      return;
    }

    m_error = (m_error || (m_size - m_pos) < count);
    if (!m_error) [[likely]]
      m_pos += count;
  }

  // spans don't copy immediately
  std::span<u8> GetDeferredBytes(size_t size);

private:
  bool ReadData(void* buf, size_t size);
  bool WriteData(const void* buf, size_t size);

  u8* m_data;
  size_t m_size;
  size_t m_pos = 0;
  Mode m_mode;
  u32 m_version;
  bool m_error = false;
};
