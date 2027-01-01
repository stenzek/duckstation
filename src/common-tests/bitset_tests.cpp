// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "common/bitset.h"
#include "common/xorshift_prng.h"

#include <gtest/gtest.h>

#include <bitset>
#include <type_traits>

static_assert(std::is_trivially_copyable_v<BitSet<37>>);
static_assert(sizeof(BitSet<1>) == sizeof(size_t));
static_assert(sizeof(BitSet<64>) == sizeof(u64));
static_assert(sizeof(BitSet<65>) == sizeof(u64) + sizeof(size_t));

// Everything should be usable at compile time.
static_assert([] {
  BitSet<70> bits;
  if (bits.any() || bits.find_first() != bits.size())
    return false;

  bits[69] = true;
  bits[3] = bits[69];
  bits.set(40).reset(3).flip(50);
  if (bits.test(3) || !bits.test(40) || bits.count() != 3 || bits.find_first() != 40)
    return false;

  return bits.set().count() == 70 && bits.flip().none() && bits.set().reset().none();
}());

template<size_t N>
static bool IsEqual(const BitSet<N>& bits, const std::bitset<N>& expected)
{
  size_t expected_first = N;
  for (size_t i = 0; i < N; i++)
  {
    if (bits.test(i) != expected.test(i) || bits[i] != expected[i])
      return false;

    if (expected_first == N && expected[i])
      expected_first = i;
  }

  return (bits.find_first() == expected_first && bits.size() == expected.size() && bits.count() == expected.count() &&
          bits.any() == expected.any() && bits.none() == expected.none());
}

template<size_t N>
static void TestAgainstStdBitset()
{
  SCOPED_TRACE(N);

  XorShift128PlusPlus rng(N);
  BitSet<N> bits;
  std::bitset<N> expected;
  ASSERT_TRUE(IsEqual(bits, expected));

  for (u32 i = 0; i < 1000; i++)
  {
    const size_t pos = static_cast<size_t>(rng.NextRange(N));
    const size_t other_pos = static_cast<size_t>(rng.NextRange(N));
    const bool value = (rng.NextRange(2) != 0);
    const u32 op = static_cast<u32>(rng.NextRange(11));
    const auto apply = [&](auto& b) {
      // clang-format off
      switch (op)
      {
        case 0: b.set(); break;
        case 1: b.reset(); break;
        case 2: b.flip(); break;
        case 3: b = {}; break;
        case 4: b.set(pos); break;
        case 5: b.reset(pos); break;
        case 6: b.flip(pos); break;
        case 7: b.set(pos, value); break;
        case 8: b[pos] = value; break;
        case 9: b[pos] = b[other_pos]; break;
        case 10: b[pos] = ~b[other_pos]; break;
      }
      // clang-format on
    };

    apply(bits);
    apply(expected);
    ASSERT_TRUE(IsEqual(bits, expected)) << "iteration " << i << " op " << op << " pos " << pos;
  }
}

TEST(BitSet, MatchesStdBitset)
{
  TestAgainstStdBitset<1>();
  TestAgainstStdBitset<32>();
  TestAgainstStdBitset<33>();
  TestAgainstStdBitset<37>();
  TestAgainstStdBitset<64>();
  TestAgainstStdBitset<65>();
  TestAgainstStdBitset<1024>();
}
