// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "assert.h"
#include "types.h"

#include <bit>
#include <cstddef>

/// Replacement for std::bitset, with the same function names and behaviour, except that:
///   - Everything is constexpr.
///   - Indices are only checked in debug/devel builds, including in test().
///   - find_first() returns the index of the lowest set bit.
template<size_t N>
class BitSet
{
  static_assert(N > 0, "BitSet must have at least one bit");

  // Native word size, 64-bit shifts are slow on 32-bit platforms.
  using Word = size_t;

  static constexpr size_t WORD_BITS = sizeof(Word) * 8;
  static constexpr size_t NUM_WORDS = (N + (WORD_BITS - 1)) / WORD_BITS;
  static constexpr Word ALL_BITS = ~static_cast<Word>(0);
  static constexpr Word LAST_WORD_MASK = ALL_BITS >> ((NUM_WORDS * WORD_BITS) - N);

public:
  /// Proxy for a single bit, returned by the non-const operator[].
  class reference
  {
    friend BitSet;

  public:
    constexpr reference(const reference&) = default;

    ALWAYS_INLINE constexpr operator bool() const { return m_bits.test(m_pos); }

    // Without this, ~ would promote the bool to an int, and always be true.
    ALWAYS_INLINE constexpr bool operator~() const { return !m_bits.test(m_pos); }

    ALWAYS_INLINE constexpr reference& operator=(bool value)
    {
      m_bits.set(m_pos, value);
      return *this;
    }

    // Copies the bit, not the reference.
    ALWAYS_INLINE constexpr reference& operator=(const reference& rhs)
    {
      m_bits.set(m_pos, static_cast<bool>(rhs));
      return *this;
    }

  private:
    ALWAYS_INLINE constexpr reference(BitSet& bits, size_t pos) : m_bits(bits), m_pos(pos) {}

    BitSet& m_bits;
    size_t m_pos;
  };

  ALWAYS_INLINE static constexpr size_t size() { return N; }

  ALWAYS_INLINE constexpr bool test(size_t pos) const
  {
    DebugAssert(pos < N);
    return ((m_words[pos / WORD_BITS] & GetMask(pos)) != 0);
  }

  ALWAYS_INLINE constexpr bool operator[](size_t pos) const { return test(pos); }
  ALWAYS_INLINE constexpr reference operator[](size_t pos) { return reference(*this, pos); }

  /// Returns true if at least one bit is set.
  constexpr bool any() const
  {
    for (const Word word : m_words)
    {
      if (word != 0)
        return true;
    }

    return false;
  }

  /// Returns true if no bits are set.
  constexpr bool none() const { return !any(); }

  /// Returns the number of set bits.
  constexpr size_t count() const
  {
    size_t ret = 0;
    for (const Word word : m_words)
      ret += static_cast<size_t>(std::popcount(word));

    return ret;
  }

  /// Returns the index of the lowest set bit, or size() if no bits are set.
  constexpr size_t find_first() const
  {
    for (size_t i = 0; i < NUM_WORDS; i++)
    {
      if (m_words[i] != 0)
        return (i * WORD_BITS) + static_cast<size_t>(std::countr_zero(m_words[i]));
    }

    return N;
  }

  constexpr BitSet& set()
  {
    for (Word& word : m_words)
      word = ALL_BITS;

    // Unused bits have to stay clear, otherwise any() and count() will include them.
    m_words[NUM_WORDS - 1] = LAST_WORD_MASK;
    return *this;
  }

  ALWAYS_INLINE constexpr BitSet& set(size_t pos, bool value = true)
  {
    DebugAssert(pos < N);
    if (value)
      m_words[pos / WORD_BITS] |= GetMask(pos);
    else
      m_words[pos / WORD_BITS] &= ~GetMask(pos);

    return *this;
  }

  constexpr BitSet& reset()
  {
    for (Word& word : m_words)
      word = 0;

    return *this;
  }

  ALWAYS_INLINE constexpr BitSet& reset(size_t pos) { return set(pos, false); }

  constexpr BitSet& flip()
  {
    for (Word& word : m_words)
      word = ~word;

    m_words[NUM_WORDS - 1] &= LAST_WORD_MASK;
    return *this;
  }

  ALWAYS_INLINE constexpr BitSet& flip(size_t pos)
  {
    DebugAssert(pos < N);
    m_words[pos / WORD_BITS] ^= GetMask(pos);
    return *this;
  }

private:
  ALWAYS_INLINE static constexpr Word GetMask(size_t pos) { return static_cast<Word>(1) << (pos % WORD_BITS); }

  // Not std::array, because its operator[] can be bounds checked in release builds too.
  Word m_words[NUM_WORDS] = {};
};
