// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "core/cpu_core.h"
#include "core/cpu_pgxp.h"
#include "core/gte.h"
#include "core/settings.h"

#include "common/xorshift_prng.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <iterator>
#include <tuple>
#include <utility>

namespace {

using namespace CPU::PGXP;

enum : u32
{
  R_ZERO = 0,
  R_V0 = 2,
  R_V1 = 3,
  R_A0 = 4,
  R_A1 = 5,
  R_T2 = 10,
};

static constexpr double TOLERANCE = 0.001;

class PGXPTest : public ::testing::Test
{
protected:
  void SetUp() override { CPU::PGXP::Reset(); }

  static CPU::Instruction R(u32 rs, u32 rt, u32 rd, u32 sh = 0)
  {
    CPU::Instruction inst{};
    inst.r.rs = static_cast<CPU::Reg>(rs);
    inst.r.rt = static_cast<CPU::Reg>(rt);
    inst.r.rd = static_cast<CPU::Reg>(rd);
    inst.r.shamt = sh;
    return inst;
  }

  static CPU::Instruction I(u32 rs, u32 rt, u32 imm)
  {
    CPU::Instruction inst{};
    inst.i.rs = static_cast<CPU::Reg>(rs);
    inst.i.rt = static_cast<CPU::Reg>(rt);
    inst.i.imm = imm;
    return inst;
  }

  static void Set(u32 reg, u32 value, float x, float y, u32 flags = VALID_ALL, float z = 160.0f)
  {
    CPU::g_state.pgxp_gpr[reg] = {x, y, z, value, flags};
  }

  static const CPU::PGXPValue& Get(u32 reg) { return CPU::g_state.pgxp_gpr[reg]; }

  // The 32-bit value the precise halves represent, reading the low half as unsigned.
  static double Scalar(const CPU::PGXPValue& v) { return ((v.x < 0.0f) ? (v.x + 65536.0) : v.x) + 65536.0 * v.y; }

  // Halves are often next to the carry and sign boundaries.
  static u32 RandomValue(XorShift128PlusPlus& rng)
  {
    static constexpr u16 halves[] = {0x0000, 0x0001, 0x7FFF, 0x8000, 0x8001, 0xFFFF};
    const u32 value = static_cast<u32>(rng.Next());
    const u32 low = rng.NextRange(2) ? halves[rng.NextRange(std::size(halves))] : (value & 0xFFFF);
    const u32 high = rng.NextRange(2) ? halves[rng.NextRange(std::size(halves))] : (value >> 16);
    return (high << 16) | low;
  }
};

} // namespace

//////////////////////////////////////////////////////////////////////////
// Right shifts: upper half after shifting
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, SRAUpperHalfHasNoRemainderFromShiftedBits)
{
  // Rage Racer: the shifted-out integer bits of -4416 were left as a fraction in the upper half (-1.078125).
  Set(R_V0, 0xEEC00FFF, 4095.0f, -4416.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V0, 12), 0xEEC00FFF);
  EXPECT_EQ(Get(R_V0).value, 0xFFFEEC00u);
  EXPECT_EQ(Get(R_V0).y, -2.0f);
  EXPECT_NEAR(Scalar(Get(R_V0)), static_cast<double>(0xFFFEEC00u) - 4294967296.0, 1.0);
}

TEST_F(PGXPTest, SRLUpperHalfHasNoRemainderFromShiftedBits)
{
  Set(R_V0, 0x12345678, 22136.0f, 4660.0f);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 4), 0x12345678);
  EXPECT_EQ(Get(R_V1).y, 291.0f);
}

TEST_F(PGXPTest, SRAVUpperHalfHasNoRemainderFromShiftedBits)
{
  Set(R_V0, 0xEEC00FFF, 4095.0f, -4416.0f);
  Set(R_A0, 12, 12.0f, 0.0f, VALID_XY);
  CPU::PGXP::CPU_SRAV(R(R_A0, R_V0, R_V1), 12, 0xEEC00FFF);
  EXPECT_EQ(Get(R_V1).y, -2.0f);
}

TEST_F(PGXPTest, RageRacerSkyArithmeticChain)
{
  // ADD with the destination as a source keeps depth, which takes SRA down the precise path.
  Set(R_A0, 0xEEC00000, 0.0f, -4416.0f, VALID_XY, 0.0f);
  Set(R_V0, 0, 0.0f, 0.0f, VALID_ALL, 41459.0f);
  CPU::PGXP::CPU_ADD(R(R_A0, R_V0, R_V0), 0xEEC00000, 0);
  EXPECT_TRUE(Get(R_V0).flags & VALID_Z);
  EXPECT_EQ(Get(R_V0).z, 41459.0f);

  CPU::PGXP::CPU_ADDI(I(R_V0, R_V0, 4095), 0xEEC00000);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V0, 12), 0xEEC00FFF);
  EXPECT_EQ(Get(R_V0).y, -2.0f);

  Set(R_A1, 0xA000, -24576.0f, 0.0f, VALID_X, 0.0f);
  CPU::PGXP::CPU_ADD(R(R_V0, R_A1, R_V0), 0xFFFEEC00, 0xA000);
  Set(R_T2, 0x20000, 0.0f, 2.0f, 0, 0.0f);
  CPU::PGXP::CPU_ADD(R(R_V0, R_T2, R_A1), 0xFFFF8C00, 0x20000);
  CPU::PGXP::CPU_SRA(R(0, R_A1, R_V0, 8), 0x18C00);

  // X was 632 instead of 396 when the remainder was carried into it.
  EXPECT_EQ(Get(R_V0).value, 396u);
  EXPECT_EQ(Get(R_V0).x, 396.0f);
  EXPECT_TRUE(Get(R_V0).flags & VALID_Z);
  EXPECT_EQ(Get(R_V0).z, 41459.0f);
}

TEST_F(PGXPTest, ShiftKeepsPackedUpperFraction)
{
  // Native Y is even, so none of its bits reach X, and its fraction must stay in Y.
  for (const bool arithmetic : {false, true})
  {
    Set(R_V0, 0x02000064, 100.25f, 512.5f);
    if (arithmetic)
      CPU::PGXP::CPU_SRA(R(0, R_V0, R_V0, 1), 0x02000064);
    else
      CPU::PGXP::CPU_SRL(R(0, R_V0, R_V0, 1), 0x02000064);
    EXPECT_EQ(Get(R_V0).value, 0x01000032u);
    EXPECT_NEAR(Get(R_V0).x, 50.125, TOLERANCE);
    EXPECT_NEAR(Get(R_V0).y, 256.25, TOLERANCE);

    CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 16), 0x01000032);
    EXPECT_NEAR(Get(R_V1).x, 256.25, TOLERANCE);
  }
}

TEST_F(PGXPTest, ShiftKeepsPackedUpperFractionWhenBitsReachX)
{
  // Native Y is odd, so it isn't only sign bits after the shift, and keeps its offset from native. Only its native bit
  // moves into X, otherwise Y's fraction lands in X scaled by 32768 (Driver 2 averages packed vertices this way).
  for (const bool arithmetic : {false, true})
  {
    for (const u32 dest : {R_V0, R_V1})
    {
      Set(R_V0, 0x02010064, 100.25f, 513.5f);
      if (arithmetic)
        CPU::PGXP::CPU_SRA(R(0, R_V0, dest, 1), 0x02010064);
      else
        CPU::PGXP::CPU_SRL(R(0, R_V0, dest, 1), 0x02010064);
      EXPECT_EQ(Get(dest).value, 0x01008032u);
      EXPECT_NEAR(Get(dest).x, 50.125 - 32768.0, TOLERANCE);
      EXPECT_NEAR(Get(dest).y, 256.25, TOLERANCE);

      CPU::PGXP::CPU_SRA(R(0, dest, R_A0, 16), 0x01008032);
      EXPECT_NEAR(Get(R_A0).x, 256.25, TOLERANCE);
    }
  }
}

TEST_F(PGXPTest, ShiftKeepsFractionalLowHalf)
{
  Set(R_V0, 100, 100.25f, 0.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 1), 100);
  EXPECT_NEAR(Get(R_V1).x, 50.125, TOLERANCE);
}

TEST_F(PGXPTest, ShiftKeepsWrappedLowHalfSign)
{
  // Spyro: precise 32905.1 is stored wrapped as -32630.9, while native 0x7F9E is positive.
  Set(R_V0, 0x7F9E, -32630.9f, 0.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 5), 0x7F9E);
  EXPECT_NEAR(Get(R_V1).x, 32905.1 / 32.0, TOLERANCE);
}

TEST_F(PGXPTest, ShiftDropsFractionOfBitsShiftedOut)
{
  // 007 Racing packs vertices as y:10 x:10 z:12, here 173.25, 142.125 and 20. The fraction of y sits in the bits of x,
  // so it must not stay behind when y is shifted out.
  Set(R_V0, 0x2B48E014, -7660.0f, 11096.0f);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 10), 0x2B48E014);
  EXPECT_EQ(Get(R_V1).value, 0x23805000u);
  EXPECT_NEAR(Get(R_V1).y, 9096.0, TOLERANCE);
  CPU::PGXP::CPU_SRA(R(0, R_V1, R_A0, 22), 0x23805000);
  EXPECT_NEAR(Get(R_A0).x, 142.125, TOLERANCE);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_A1, 22), 0x2B48E014);
  EXPECT_NEAR(Get(R_A1).x, 11096.0 / 64.0, TOLERANCE); // the top bits of x become a fraction

  // Without bits shifted out, the fraction of y is kept.
  Set(R_V0, 0x015A011C, 284.25f, 346.5f);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 5), 0x015A011C);
  EXPECT_NEAR(Get(R_V1).y, 346.5 * 32.0, TOLERANCE);
}

TEST_F(PGXPTest, ShiftKeepsVertexFractionWhenFlagsAreShiftedOut)
{
  // Tony Hawk's Pro Skater keeps flags in the top two bits of both coordinates, and removes them with sll 2 for NCLIP.
  // Here x = 424.75, y = 79.5, and bit 31 is set.
  Set(R_V0, 0x804F01A8, 424.75f, -32688.5f);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 2), 0x804F01A8);
  EXPECT_EQ(Get(R_V1).value, 0x013C06A0u);
  EXPECT_NEAR(Get(R_V1).x, 424.75 * 4.0, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 79.5 * 4.0, TOLERANCE);

  // Not a vertex without depth.
  Set(R_V0, 0x804F01A8, 424.75f, -32688.5f, VALID_XY);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 2), 0x804F01A8);
  EXPECT_NEAR(Get(R_V1).y, 79.0 * 4.0, TOLERANCE);
}

TEST_F(PGXPTest, BitfieldExtractDoesNotTakeFractionFromFieldBelow)
{
  // Syphon Filter 3 packs vertices as z:10 y:11 x:11, here x = -50 and y = -19, and extracts y with sll 10; sra 21.
  // The top bits of x are below y, and gave it a fraction of 31/32.
  Set(R_V0, 0x13FF6FCE, 28622.0f, 5119.0f);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 10), 0x13FF6FCE);
  EXPECT_EQ(Get(R_V1).value, 0xFDBF3800u);
  CPU::PGXP::CPU_SRA(R(0, R_V1, R_A0, 21), 0xFDBF3800);
  EXPECT_EQ(Get(R_A0).value, 0xFFFFFFEDu);
  EXPECT_NEAR(Get(R_A0).x, -19.0, TOLERANCE);
  EXPECT_NEAR(Get(R_A0).y, -1.0, TOLERANCE);
  EXPECT_FALSE(Get(R_A0).flags & BITFIELD);

  // Without bits shifted out by a left shift, the bits shifted out are a fraction.
  Set(R_V1, 0xFDBF3800, 14336.0f, -577.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V1, R_A0, 21), 0xFDBF3800);
  EXPECT_NEAR(Get(R_A0).x, -577.0 / 32.0, TOLERANCE);
}

TEST_F(PGXPTest, SRAAbove16RoundsTrackedValuesWithoutDepth)
{
  // GTA divides heights by 64 to get a block. The fraction made the height increase each time it was calculated.
  Set(R_V0, 0x00FE0000, 0.0f, 254.0f, VALID_XY);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 22), 0x00FE0000);
  EXPECT_EQ(Get(R_V1).value, 3u);
  EXPECT_EQ(Get(R_V1).x, 3.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);
  EXPECT_EQ(Get(R_V1).flags & VALID_ALL, VALID_XY);

  // Sign of a negative value, for signed division by a constant.
  Set(R_V0, 0xFFFFFF12, -238.0f, -1.0f, VALID_XY);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 31), 0xFFFFFF12);
  EXPECT_EQ(Get(R_V1).x, -1.0f);
  EXPECT_EQ(Get(R_V1).y, -1.0f);

  // Untracked values don't become valid.
  Set(R_V0, 0x00FE0000, 0.0f, 254.0f, 0);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 22), 0x00FE0000);
  EXPECT_EQ(Get(R_V1).flags & VALID_ALL, 0u);

  // The fraction is kept with depth, and when only extracting the upper half.
  Set(R_V0, 0x00FE0000, 0.0f, 254.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 22), 0x00FE0000);
  EXPECT_NEAR(Get(R_V1).x, 254.0 / 64.0, TOLERANCE);
  Set(R_V0, 0x00FE0000, 0.0f, 254.5f, VALID_XY);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 16), 0x00FE0000);
  EXPECT_NEAR(Get(R_V1).x, 254.5, TOLERANCE);
}

//////////////////////////////////////////////////////////////////////////
// Right shifts: sign of an upper half that is only sign bits
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, ShiftSignFillFollowsNegativePreciseValue)
{
  // Rage Racer: native 45, precise -57.9. A zero upper half made the halves represent 65478.
  Set(R_V1, 0x000B42FC, -31276.53515625f, -15.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V1, R_V1, 14), 0x000B42FC);
  EXPECT_EQ(Get(R_V1).value, 45u);
  EXPECT_NEAR(Get(R_V1).x, -57.9089661, TOLERANCE);
  EXPECT_EQ(Get(R_V1).y, -1.0f);
  EXPECT_NEAR(Scalar(Get(R_V1)), Get(R_V1).x, TOLERANCE);

  // The multiplication then doesn't gain 65536 times the multiplier.
  Set(R_A0, 2795, 2795.0f, 0.0f, VALID_XY, 0.0f);
  CPU::PGXP::CPU_MULT(R(R_V1, R_A0, 0), 45, 2795);
  const CPU::PGXPValue& lo = CPU::g_state.pgxp_gpr[static_cast<u8>(CPU::Reg::lo)];
  EXPECT_NEAR(Scalar(lo), static_cast<double>(Get(R_V1).x) * 2795.0, 0.1);
}

TEST_F(PGXPTest, ShiftSignFillFollowsPositivePreciseValue)
{
  Set(R_V0, 0xFFF40000, 31276.5f, 15.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 14), 0xFFF40000);
  EXPECT_EQ(Get(R_V1).y, 0.0f);
  EXPECT_GT(Scalar(Get(R_V1)), 0.0);
}

TEST_F(PGXPTest, ShiftSignFillSplitsQuantizedValue)
{
  // The shifted value is a tiny negative that truncates to 0 in the low half, so the upper half must be 0 too.
  Set(R_V0, 0x00010000, 0.0f, -2.0e-10f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 1), 0x00010000);
  EXPECT_EQ(Get(R_V1).value, 0x8000u);
  EXPECT_NEAR(Scalar(Get(R_V1)), 0.0, TOLERANCE);
}

TEST_F(PGXPTest, ShiftUpperHalfMatchesNativeForIntegerValues)
{
  static constexpr u32 inputs[] = {0x00000000, 0x00000001, 0xFFFFFFFF, 0xFFFF0000, 0x00010000, 0x12345678,
                                   0x80000000, 0x7FFFFFFF, 0x80008000, 0x00008000, 0xFFFF8000, 0x0000FFFF,
                                   0x80007FFF, 0xFFFEEC00, 0xFFF9D1F8, 0x68DB8BAD};
  for (const u32 input : inputs)
  {
    for (u32 sh = 1; sh < 32; sh++)
    {
      for (const bool arithmetic : {false, true})
      {
        for (const u32 dest : {R_V0, R_V1})
        {
          Set(R_V0, input, static_cast<float>(static_cast<s16>(input)),
              static_cast<float>(static_cast<s16>(input >> 16)));
          if (arithmetic)
            CPU::PGXP::CPU_SRA(R(0, R_V0, dest, sh), input);
          else
            CPU::PGXP::CPU_SRL(R(0, R_V0, dest, sh), input);

          const u32 expected = arithmetic ? static_cast<u32>(static_cast<s32>(input) >> sh) : (input >> sh);
          EXPECT_EQ(Get(dest).value, expected);
          EXPECT_EQ(Get(dest).y, static_cast<float>(static_cast<s16>(expected >> 16)))
            << (arithmetic ? "SRA " : "SRL ") << std::hex << input << " by " << std::dec << sh;
        }
      }
    }
  }
}

TEST_F(PGXPTest, ShiftKeepsFractionWhenLowHalfHasOnlySignBitsLeft)
{
  // Results of 0 or 15 modulo 16 shift the low half on its own down to 0 or -1, but the upper half still has bits.
  static constexpr u32 SHIFT = 12;
  for (const float result : {62.5f, 63.5f, 64.5f, 1023.25f, -16.5f, -48.75f, -64.5f})
  {
    const s32 value = static_cast<s32>(result * static_cast<float>(1 << SHIFT));
    const u32 bits = static_cast<u32>(value);
    const float x = static_cast<float>(static_cast<s16>(bits));
    const float y = static_cast<float>(value >> 16);

    Set(R_V0, bits, x, y);
    CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, SHIFT), bits);
    EXPECT_EQ(Get(R_V1).x, result);
    EXPECT_EQ(Get(R_V1).y, (value < 0) ? -1.0f : 0.0f);

    // Logical shifts also keep the fraction of values without depth.
    if (value >= 0)
    {
      Set(R_V0, bits, x, y, VALID_XY, 0.0f);
      CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, SHIFT), bits);
      EXPECT_EQ(Get(R_V1).x, result);
      EXPECT_EQ(Get(R_V1).y, 0.0f);
    }
  }
}

TEST_F(PGXPTest, ShiftUpperHalfFollowsPreciseSign)
{
  // Natively -3887, but precisely zero. The upper half can't stay at -1, or the result is -65536.
  Set(R_V0, 0xFFFFF0D1, 0.0f, 0.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 11), 0xFFFFF0D1);
  EXPECT_EQ(Get(R_V1).value, 0xFFFFFFFEu);
  EXPECT_EQ(Get(R_V1).x, 0.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  // And the other way around.
  Set(R_V0, 3, -5.0f, -1.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 1), 3);
  EXPECT_EQ(Get(R_V1).x, -2.5f);
  EXPECT_EQ(Get(R_V1).y, -1.0f);

  // Same sign as native, the upper half of 0xFFFD is zero.
  Set(R_V0, 0x0001FFFB, -5.0f, 1.0f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 1), 0x0001FFFB);
  EXPECT_EQ(Get(R_V1).x, -2.5f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);
}

TEST_F(PGXPTest, ShiftBorrowsFromNativeLowHalfWithNativeUpperHalf)
{
  // Natively -592896, precisely -589824, so only the native low half is negative. The result was 16 too low.
  Set(R_V0, 0xFFF6F400, 0.0f, -9.0f);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 12), 0xFFF6F400);
  EXPECT_EQ(Get(R_V1).value, 0x000FFF6Fu);
  EXPECT_NEAR(Get(R_V1).x, -144.0, 1.0);

  // Halving packed coordinates, where X is on the other side of zero than the native one. X was off by 32768.
  for (const bool arithmetic : {false, true})
  {
    const auto shift = arithmetic ? &CPU::PGXP::CPU_SRA : &CPU::PGXP::CPU_SRL;

    Set(R_V0, 0x0064FFFF, 0.25f, 100.0f);
    shift(R(0, R_V0, R_V1, 1), 0x0064FFFF);
    EXPECT_EQ(Get(R_V1).value, 0x00327FFFu);
    EXPECT_NEAR(Get(R_V1).x, 32767.0, 1.0);
    EXPECT_EQ(Get(R_V1).y, 50.0f);

    Set(R_V0, 0x00650000, -0.25f, 101.0f);
    shift(R(0, R_V0, R_V1, 1), 0x00650000);
    EXPECT_EQ(Get(R_V1).value, 0x00328000u);
    EXPECT_NEAR(Get(R_V1).x, -32768.0, 1.0);
    EXPECT_EQ(Get(R_V1).y, 50.0f);
  }
}

//////////////////////////////////////////////////////////////////////////
// Shifts: invalid components
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, SLLIgnoresInvalidLowHalf)
{
  // The carry comes from native 0x8000, not the stale 777.25.
  Set(R_V0, 0x00648000, 777.25f, 100.25f, VALID_Y | VALID_Z);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 1), 0x00648000);
  EXPECT_NEAR(Get(R_V1).y, 201.5, TOLERANCE);

  Set(R_V0, 0x00640007, 777.25f, 100.25f, VALID_Y | VALID_Z);
  CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, 16), 0x00640007);
  EXPECT_EQ(Get(R_V1).y, 7.0f);
}

TEST_F(PGXPTest, SRLIgnoresInvalidUpperHalf)
{
  Set(R_V0, 0x12340064, 100.25f, 777.25f, VALID_X | VALID_Z);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 4), 0x12340064);
  EXPECT_NEAR(Get(R_V1).x, 16390.265625, TOLERANCE);

  Set(R_V0, 0x00640007, 7.25f, 777.25f, VALID_X | VALID_Z);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 16), 0x00640007);
  EXPECT_EQ(Get(R_V1).x, 100.0f);
  EXPECT_FALSE(Get(R_V1).flags & VALID_X);
}

//////////////////////////////////////////////////////////////////////////
// Right shifts of 16 or more
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, WholeHalfShiftMovesValidity)
{
  Set(R_V0, 0x00640007, 777.25f, 100.25f, VALID_Y | VALID_Z);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 16), 0x00640007);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);
  EXPECT_TRUE(Get(R_V1).flags & VALID_X);
}

TEST_F(PGXPTest, WholeHalfShiftKeepsFractionOfZeroOrMinusOne)
{
  Set(R_V0, 0x00000064, 100.5f, 0.25f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 16), 0x00000064);
  EXPECT_NEAR(Get(R_V1).x, 0.25, TOLERANCE);

  Set(R_V0, 0xFFFFFF9C, -99.5f, -0.75f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 16), 0xFFFFFF9C);
  EXPECT_NEAR(Get(R_V1).x, -0.75, TOLERANCE);

  // The sign of the low half doesn't matter to the extracted upper half.
  Set(R_V0, 0x0000FF9C, -99.5f, 0.25f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 16), 0x0000FF9C);
  EXPECT_NEAR(Get(R_V1).x, 0.25, TOLERANCE);

  // Logical shift uses the representation closest to native 0, not 65535.75.
  Set(R_V0, 0x00000000, 0.0f, -0.25f);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 16), 0x00000000);
  EXPECT_NEAR(Get(R_V1).x, -0.25, TOLERANCE);
}

TEST_F(PGXPTest, WholeHalfShiftExtractsFractionalUpperHalf)
{
  Set(R_V0, 0x00010000, 0.0f, 1.25f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 16), 0x00010000);
  EXPECT_NEAR(Get(R_V1).x, 1.25, TOLERANCE);
}

TEST_F(PGXPTest, WholeHalfShiftWithNegativeLowHalf)
{
  // Was 49, the sign-filled low half was added to the shifted upper half.
  Set(R_V0, 0x0064FF9C, -100.0f, 100.0f);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 17), 0x0064FF9C);
  EXPECT_EQ(Get(R_V1).value, 50u);
  EXPECT_EQ(Get(R_V1).x, 50.0f);

  Set(R_V0, 0x0064FF9C, -100.0f, 100.5f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 17), 0x0064FF9C);
  EXPECT_NEAR(Get(R_V1).x, 50.25, TOLERANCE);
}

TEST_F(PGXPTest, WholeHalfShiftOfExtremes)
{
  Set(R_V0, 0xFFFFFFFF, -1.0f, -1.0f);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 16), 0xFFFFFFFF);
  EXPECT_EQ(Get(R_V1).x, -1.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  Set(R_V0, 0x80000000, 0.0f, -32768.0f);
  CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, 31), 0x80000000);
  EXPECT_EQ(Get(R_V1).x, 1.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, 31), 0x80000000);
  EXPECT_EQ(Get(R_V1).x, -1.0f);
  EXPECT_EQ(Get(R_V1).y, -1.0f);
}

TEST_F(PGXPTest, WholeHalfShiftSplitsQuantizedValue)
{
  // -0.25 >> 15 truncates to 0 in the low half, so the upper half must be 0 too, not -1 (i.e. -65536).
  for (const bool arithmetic : {false, true})
  {
    for (const u32 dest : {R_V0, R_V1})
    {
      Set(R_V0, 0x00000064, 100.0f, -0.25f);
      if (arithmetic)
        CPU::PGXP::CPU_SRA(R(0, R_V0, dest, 31), 0x00000064);
      else
        CPU::PGXP::CPU_SRL(R(0, R_V0, dest, 31), 0x00000064);
      EXPECT_EQ(Get(dest).value, 0u);
      EXPECT_NEAR(Scalar(Get(dest)), 0.0, TOLERANCE);
    }
  }
}

//////////////////////////////////////////////////////////////////////////
// $zero
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, ZeroIsPrecise)
{
  // Constants built from $zero are precise, but have no depth.
  CPU::PGXP::CPU_ORI(I(R_ZERO, R_V0, 0x1234), 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_ALL, VALID_XY);
  CPU::PGXP::CPU_XORI(I(R_ZERO, R_V0, 0x1234), 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_ALL, VALID_XY);
  CPU::PGXP::CPU_ADDI(I(R_ZERO, R_V0, 0), 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_ALL, VALID_XY);
  CPU::PGXP::CPU_OR_(R(R_ZERO, R_ZERO, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_ALL, VALID_XY);
}

TEST_F(PGXPTest, ZeroDoesNotMakeNegationPrecise)
{
  // negu/not of an untracked value isn't precise, so bitwise ops still prefer the precise source.
  Set(R_A0, 0xFFFFFF9Cu, -99.75f, -0.75f);

  Set(R_V1, 100, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_SUB(R(R_ZERO, R_V1, R_V0), 0, 100);
  CPU::PGXP::CPU_AND_(R(R_V0, R_A0, R_A1), 0xFFFFFF9Cu, 0xFFFFFF9Cu);
  EXPECT_NEAR(Get(R_A1).x, -99.75, TOLERANCE);
  EXPECT_NEAR(Get(R_A1).y, -0.75, TOLERANCE);

  Set(R_V1, 0x63, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_NOR(R(R_V1, R_ZERO, R_V0), 0x63, 0);
  CPU::PGXP::CPU_AND_(R(R_V0, R_A0, R_A1), 0xFFFFFF9Cu, 0xFFFFFF9Cu);
  EXPECT_NEAR(Get(R_A1).x, -99.75, TOLERANCE);
  EXPECT_NEAR(Get(R_A1).y, -0.75, TOLERANCE);
}

TEST_F(PGXPTest, CopiedZeroDoesNotMakeNegationPrecise)
{
  Set(R_A0, 0xFFFFFF9Cu, -99.75f, -0.75f);
  CPU::PGXP::CPU_ORI(I(R_ZERO, R_T2, 0), 0);

  Set(R_V1, 100, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_SUB(R(R_T2, R_V1, R_V0), 0, 100);
  CPU::PGXP::CPU_AND_(R(R_V0, R_A0, R_A1), 0xFFFFFF9Cu, 0xFFFFFF9Cu);
  EXPECT_NEAR(Get(R_A1).x, -99.75, TOLERANCE);
  EXPECT_NEAR(Get(R_A1).y, -0.75, TOLERANCE);

  Set(R_V1, 0x63, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_NOR(R(R_V1, R_T2, R_V0), 0x63, 0);
  CPU::PGXP::CPU_AND_(R(R_V0, R_A0, R_A1), 0xFFFFFF9Cu, 0xFFFFFF9Cu);
  EXPECT_NEAR(Get(R_A1).x, -99.75, TOLERANCE);
  EXPECT_NEAR(Get(R_A1).y, -0.75, TOLERANCE);
}

TEST_F(PGXPTest, BitwiseZeroResultIsValid)
{
  // Exactly zero, so stores of it keep the other half precise.
  CPU::PGXP::CPU_XOR_(R(R_ZERO, R_ZERO, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, VALID_XY);

  Set(R_V1, 100, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_AND_(R(R_ZERO, R_V1, R_V0), 0, 100);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, VALID_XY);

  // A zero from untracked values isn't known to be exact, so the vertex cache can still look it up.
  Set(R_V1, 0, 0.0f, 0.0f, 0);
  Set(R_A0, 0xFFFFFFFFu, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_AND_(R(R_V1, R_A0, R_V0), 0, 0xFFFFFFFFu);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, 0u);

  // NOR with zero is a not, so it's only zero because of the untracked value.
  CPU::Instruction nor = R(R_A0, R_ZERO, R_V0);
  nor.r.funct = CPU::InstructionFunct::nor;
  CPU::PGXP::CPU_NOR(nor, 0xFFFFFFFFu, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, 0u);
}

TEST_F(PGXPTest, ZeroOperandKeepsNativelyZeroPreciseValue)
{
  // The other operand is natively zero too, but has fractions.
  Set(R_V1, 0, 0.25f, 0.5f);
  CPU::PGXP::CPU_ADD(R(R_ZERO, R_V1, R_V0), 0, 0);
  EXPECT_NEAR(Get(R_V0).x, 0.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V0).y, 0.5, TOLERANCE);

  Set(R_V0, 0, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_OR_(R(R_ZERO, R_V1, R_V0), 0, 0);
  EXPECT_NEAR(Get(R_V0).x, 0.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V0).y, 0.5, TOLERANCE);

  Set(R_V0, 0, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_XOR_(R(R_ZERO, R_V1, R_V0), 0, 0);
  EXPECT_NEAR(Get(R_V0).x, 0.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V0).y, 0.5, TOLERANCE);
}

TEST_F(PGXPTest, ZeroOperandKeepsTrackedVertexAtZero)
{
  // Exactly zero, but it has depth, so it isn't a constant.
  Set(R_V1, 0, 0.0f, 0.0f, VALID_ALL, 200.0f);
  CPU::PGXP::CPU_OR_(R(R_V1, R_ZERO, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_Z, VALID_Z);
  EXPECT_EQ(Get(R_V0).z, 200.0f);

  Set(R_V0, 0, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_XOR_(R(R_V1, R_ZERO, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_Z, VALID_Z);
  EXPECT_EQ(Get(R_V0).z, 200.0f);

  Set(R_A1, 100, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_SUB(R(R_V1, R_A1, R_V0), 0, 100);
  EXPECT_EQ(Get(R_V0).flags & VALID_ALL, VALID_ALL);
}

TEST_F(PGXPTest, ZeroDivisorDoesNotMakeResultPrecise)
{
  Set(R_V1, 100, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_DIV(R(R_V1, R_ZERO, 0), 100, 0);
  EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(CPU::Reg::lo)].flags & VALID_XY, 0u);
  EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(CPU::Reg::hi)].flags & VALID_XY, 0u);

  CPU::PGXP::CPU_DIVU(R(R_V1, R_ZERO, 0), 100, 0);
  EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(CPU::Reg::lo)].flags & VALID_XY, 0u);
  EXPECT_EQ(CPU::g_state.pgxp_gpr[static_cast<u32>(CPU::Reg::hi)].flags & VALID_XY, 0u);
}

TEST_F(PGXPTest, MultiplyKeepsFractionInLowHalf)
{
  static constexpr u32 LO = static_cast<u32>(CPU::Reg::lo);
  static constexpr const auto set_scalar = [](u32 reg, s32 native, float precise) {
    const float y = std::floor(precise / 65536.0f);
    const float x = precise - y * 65536.0f;
    Set(reg, static_cast<u32>(native), (x >= 32768.0f) ? (x - 65536.0f) : x, y);
  };

  for (const auto& [native, precise, factor, is_unsigned] :
       {std::tuple(100, 100.5f, -3, false), std::tuple(-6, -5.75f, -84, false), std::tuple(-7, -6.25f, 72, false),
        std::tuple(100, 100.5f, 70000, false), std::tuple(100, 100.5f, 70000, true), std::tuple(100, 100.5f, 3, true)})
  {
    for (const bool swapped : {false, true})
    {
      set_scalar(swapped ? R_V1 : R_V0, native, precise);
      set_scalar(swapped ? R_V0 : R_V1, factor, static_cast<float>(factor));
      const u32 rs = static_cast<u32>(swapped ? factor : native);
      const u32 rt = static_cast<u32>(swapped ? native : factor);
      if (is_unsigned)
        CPU::PGXP::CPU_MULTU(R(R_V0, R_V1, 0), rs, rt);
      else
        CPU::PGXP::CPU_MULT(R(R_V0, R_V1, 0), rs, rt);

      EXPECT_EQ(Get(LO).value, static_cast<u32>(native * factor));
      EXPECT_EQ(Get(LO).y, std::floor(Get(LO).y));
      EXPECT_NEAR(Scalar(Get(LO)), static_cast<double>(precise) * factor, 0.01);
    }
  }

  // Tony Hawk's Pro Skater scales the direction of water jets with a multiply and shift, which gave offsets of hundreds
  // of pixels.
  set_scalar(R_V0, -12, -11.5f);
  set_scalar(R_V1, 42, 42.0f);
  CPU::PGXP::CPU_MULT(R(R_V0, R_V1, 0), static_cast<u32>(-12), 42);
  CPU::PGXP::CPU_MOVE(R_A0, LO, static_cast<u32>(-504));
  CPU::PGXP::CPU_SRA(R(0, R_A0, R_A0, 6), static_cast<u32>(-504));
  EXPECT_NEAR(Get(R_A0).x, -11.5 * 42.0 / 64.0, TOLERANCE);
  EXPECT_EQ(Get(R_A0).y, -1.0f);

  // The fraction of a packed Y coordinate stays in the upper half.
  Set(R_V0, 0x00320064, 100.25f, 50.5f);
  Set(R_V1, 3, 3.0f, 0.0f, VALID_XY, 0.0f);
  CPU::PGXP::CPU_MULT(R(R_V0, R_V1, 0), 0x00320064, 3);
  EXPECT_NEAR(Get(LO).x, 300.75, TOLERANCE);
  EXPECT_NEAR(Get(LO).y, 151.5, TOLERANCE);
}

TEST_F(PGXPTest, DivideOfTinyNegativeValueDoesNotWrap)
{
  static constexpr u32 LO = static_cast<u32>(CPU::Reg::lo);
  static constexpr u32 HI = static_cast<u32>(CPU::Reg::hi);

  // The quotient and remainder round to zero, so the upper half has to be zero too.
  Set(R_V0, 0, -0.008f, -1.0f);
  Set(R_V1, 1114, 1114.0f, 0.0f);
  CPU::PGXP::CPU_DIV(R(R_V0, R_V1, 0), 0, 1114);
  EXPECT_NEAR(Scalar(Get(LO)), 0.0, TOLERANCE);
  EXPECT_NEAR(Scalar(Get(HI)), -0.008, TOLERANCE);
  Set(R_V0, 0, -0.000001f, -1.0f);
  CPU::PGXP::CPU_DIV(R(R_V0, R_V1, 0), 0, 1114);
  EXPECT_NEAR(Scalar(Get(HI)), 0.0, TOLERANCE);

  // Values just below zero, with either upper half, aren't huge unsigned values.
  for (const float y : {-1.0f, 0.0f})
  {
    Set(R_V0, 0, -0.3f, y);
    Set(R_V1, 100, 100.0f, 0.0f);
    CPU::PGXP::CPU_DIVU(R(R_V0, R_V1, 0), 0, 100);
    EXPECT_EQ(Scalar(Get(LO)), 0.0);
    EXPECT_EQ(Scalar(Get(HI)), 0.0);
  }
}

TEST_F(PGXPTest, ZeroNegationOfNativeZeroIsOnlyPreciseForExactZero)
{
  // Negating a natively zero value, the fractions aren't negated, so only an exact zero gives a precise result.
  Set(R_V1, 0, 0.0f, 0.0f, 0);
  CPU::PGXP::CPU_SUB(R(R_ZERO, R_V1, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, 0u);

  Set(R_V1, 0, 0.0f, 0.25f);
  CPU::PGXP::CPU_SUB(R(R_ZERO, R_V1, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, 0u);

  CPU::PGXP::CPU_SUB(R(R_ZERO, R_ZERO, R_V0), 0, 0);
  EXPECT_EQ(Get(R_V0).flags & VALID_XY, VALID_XY);
}

TEST_F(PGXPTest, ZeroStoreKeepsOtherHalfPrecise)
{
  // A vertex with a native zero Y, written as halves, or cleared and then written.
  static constexpr u32 SCRATCHPAD_ADDR = 0x1F800000;
  CPU::PGXP::Initialize();
  Set(R_V0, 100, 100.25f, 0.0f);

  float x, y, w;
  CPU::PGXP::CPU_SH(I(R_A0, R_V0, 0), SCRATCHPAD_ADDR, 100);
  CPU::PGXP::CPU_SH(I(R_A0, R_ZERO, 0), SCRATCHPAD_ADDR + 2, 0);
  CPU::PGXP::GetPreciseVertex(SCRATCHPAD_ADDR, 100, 100, 0, 0, 0, &x, &y, &w);
  EXPECT_EQ(x, 100.25f);
  EXPECT_EQ(y, 0.0f);

  CPU::PGXP::CPU_SW(I(R_A0, R_ZERO, 0), SCRATCHPAD_ADDR + 4, 0);
  CPU::PGXP::CPU_SH(I(R_A0, R_V0, 0), SCRATCHPAD_ADDR + 4, 100);
  CPU::PGXP::GetPreciseVertex(SCRATCHPAD_ADDR + 4, 100, 100, 0, 0, 0, &x, &y, &w);
  EXPECT_EQ(x, 100.25f);
  EXPECT_EQ(y, 0.0f);

  CPU::PGXP::Shutdown();
}

TEST_F(PGXPTest, ByteStoreOnlyInvalidatesWrittenHalf)
{
  // Gran Turismo 2 stores UV bytes in the upper half of a word holding a camera coordinate.
  static constexpr u32 SCRATCHPAD_ADDR = 0x1F800000;
  CPU::PGXP::Initialize();
  Set(R_V0, 0xFFCE0064, 100.25f, -50.5f);
  CPU::PGXP::CPU_SW(I(R_A0, R_V0, 0), SCRATCHPAD_ADDR, 0xFFCE0064);

  CPU::PGXP::CPU_SB(I(R_A0, R_V0, 0), SCRATCHPAD_ADDR + 3, 0x12);
  CPU::PGXP::CPU_LH(I(R_A0, R_V1, 0), SCRATCHPAD_ADDR, 0x0064);
  EXPECT_EQ(Get(R_V1).flags & VALID_XYZ, VALID_XYZ);
  EXPECT_EQ(Get(R_V1).x, 100.25f);
  EXPECT_EQ(Get(R_V1).z, 160.0f);
  CPU::PGXP::CPU_LH(I(R_A0, R_V1, 0), SCRATCHPAD_ADDR + 2, 0x12CE);
  EXPECT_EQ(Get(R_V1).flags & VALID_X, 0u);

  // Once both halves are overwritten, nothing supplies the depth.
  CPU::PGXP::CPU_SB(I(R_A0, R_V0, 0), SCRATCHPAD_ADDR, 0x34);
  CPU::PGXP::CPU_LH(I(R_A0, R_V1, 0), SCRATCHPAD_ADDR, 0x0034);
  EXPECT_EQ(Get(R_V1).flags & (VALID_X | VALID_Z), 0u);

  CPU::PGXP::Shutdown();
}

//////////////////////////////////////////////////////////////////////////
// Bitwise
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, OrXorWithZeroIsMove)
{
  Set(R_V0, 0x00640000, 0.25f, 100.5f);
  CPU::PGXP::CPU_OR_(R(R_V0, R_ZERO, R_V1), 0x00640000, 0);
  EXPECT_NEAR(Get(R_V1).x, 0.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 100.5, TOLERANCE);

  Set(R_V1, 0, 0.0f, 0.0f);
  CPU::PGXP::CPU_XOR_(R(R_ZERO, R_V0, R_V1), 0, 0x00640000);
  EXPECT_NEAR(Get(R_V1).x, 0.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 100.5, TOLERANCE);
}

TEST_F(PGXPTest, BitwiseZeroResultIsExact)
{
  Set(R_V0, 0x00640000, 0.25f, 100.5f);
  CPU::PGXP::CPU_XOR_(R(R_V0, R_V0, R_V1), 0x00640000, 0x00640000);
  EXPECT_EQ(Get(R_V1).x, 0.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  // Natively zero, so XOR with itself isn't treated as XOR with zero.
  Set(R_V0, 0, 0.25f, 0.5f);
  CPU::PGXP::CPU_XOR_(R(R_V0, R_V0, R_V1), 0, 0);
  EXPECT_EQ(Get(R_V1).x, 0.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  Set(R_V0, 0x00640000, 0.25f, 100.5f);
  Set(R_A0, 0, 0.0f, 0.0f, VALID_XY);
  CPU::PGXP::CPU_AND_(R(R_V0, R_A0, R_V1), 0x00640000, 0);
  EXPECT_EQ(Get(R_V1).x, 0.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  // XOR with itself also has no fraction when the value only has bits which the GPU ignores.
  Set(R_V0, 0x40004000, 16384.25f, 16384.5f);
  CPU::PGXP::CPU_XOR_(R(R_V0, R_V0, R_V1), 0x40004000, 0x40004000);
  EXPECT_EQ(Get(R_V1).value, 0u);
  EXPECT_EQ(Get(R_V1).x, 0.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);
}

TEST_F(PGXPTest, BitwisePrefersPreciseSource)
{
  Set(R_V0, 0x00640064, 0.0f, 0.0f, 0);
  Set(R_A0, 0x00640064, 100.25f, 100.5f);
  CPU::PGXP::CPU_OR_(R(R_V0, R_A0, R_V1), 0x00640064, 0x00640064);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 100.5, TOLERANCE);
}

TEST_F(PGXPTest, ClearingShiftedBitOfPackedHalvesKeepsExactHalves)
{
  // Tekken 3 averages packed vertices with sra 1 and and 0xFFFF7FFF. When Y is odd, its remainder is the bit cleared.
  for (const u32 x : {100u, 101u, 1023u})
  {
    for (const u32 y : {220u, 221u, 0xFF21u})
    {
      for (const bool swapped : {false, true})
      {
        for (const u32 dest : {R_V0, R_V1})
        {
          const u32 value = (y << 16) | x;
          const u32 shifted = static_cast<u32>(static_cast<s32>(value) >> 1);
          Set(R_V0, value, static_cast<float>(x) + 0.25f, static_cast<float>(static_cast<s16>(y)) + 0.5f);
          CPU::PGXP::CPU_SRA(R(0, R_V0, R_V0, 1), value);
          Set(R_A0, 0xFFFF7FFF, 32767.0f, -1.0f, VALID_XY, 0.0f);
          auto inst = swapped ? R(R_A0, R_V0, dest) : R(R_V0, R_A0, dest);
          inst.r.funct = CPU::InstructionFunct::and_;
          CPU::PGXP::CPU_AND_(inst, swapped ? 0xFFFF7FFF : shifted, swapped ? shifted : 0xFFFF7FFF);
          EXPECT_EQ(Get(dest).value, shifted & 0xFFFF7FFF);
          EXPECT_NEAR(Get(dest).x, (static_cast<float>(x) + 0.25f) * 0.5f, TOLERANCE);
          EXPECT_NEAR(Get(dest).y, (static_cast<float>(static_cast<s16>(y)) + 0.5f) * 0.5f, TOLERANCE);
          EXPECT_EQ(Get(dest).flags & VALID_ALL, VALID_ALL);
          EXPECT_EQ(Get(dest).z, 160.0f);
        }
      }
    }
  }

  auto inst = R(R_V0, R_A0, R_V1);
  inst.r.funct = CPU::InstructionFunct::and_;
  Set(R_A0, 0xFFFF7FFF, 32767.0f, -1.0f, VALID_XY, 0.0f);

  // Precise X can be over a pixel from native.
  Set(R_V0, 0x01030103, 260.00073f, 259.1054f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V0, 1), 0x01030103);
  CPU::PGXP::CPU_AND_(inst, 0x00818081, 0xFFFF7FFF);
  EXPECT_NEAR(Get(R_V1).x, 260.00073 * 0.5, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 259.1054 * 0.5, TOLERANCE);

  // When Y is only sign bits after the shift, its fraction is in X, so neither can be split out.
  Set(R_V0, 0x00010064, 100.25f, 1.5f);
  CPU::PGXP::CPU_SRA(R(0, R_V0, R_V0, 1), 0x00010064);
  CPU::PGXP::CPU_AND_(inst, 0x00008032, 0xFFFF7FFF);
  EXPECT_EQ(Get(R_V1).x, 50.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  // Extracting a low bitfield doesn't clear bits that a shift moved in.
  Set(R_V0, 0xFFF8FFE2, -28.99591f, -7.7224426f);
  CPU::PGXP::CPU_AND_(inst, 0xFFF8FFE2, 0xFFFF0001);
  EXPECT_NEAR(Get(R_V1).y, -7.7224426, TOLERANCE);

  // Values that aren't from a 3D vertex keep the native upper half.
  Set(R_V0, 0x0071802B, -32725.0f, 113.0f, VALID_XY, 0.0f);
  CPU::PGXP::CPU_AND_(inst, 0x0071802B, 0xFFFF7FFF);
  EXPECT_EQ(Get(R_V1).y, 113.0f);
}

TEST_F(PGXPTest, ClearingFlagsOfUnshiftedVertexDoesNotMoveY)
{
  // Tony Hawk's Pro Skater clears both flags of X one after another. The last mask is the same as Tekken 3's above, but
  // the cleared bit isn't the remainder of Y.
  for (const s32 x : {-100, -1, 100})
  {
    const u32 value = 0x00DC0000u | static_cast<u16>(x);
    Set(R_V0, value, static_cast<float>(x) + 0.25f, 220.75f);
    for (const u32 mask : {0xBFFFBFFFu, 0xFFFF7FFFu})
    {
      const u32 before = Get(R_V0).value;
      Set(R_A0, mask, static_cast<float>(static_cast<s16>(mask)), static_cast<float>(static_cast<s16>(mask >> 16)),
          VALID_XY, 0.0f);
      auto inst = R(R_V0, R_A0, R_V0);
      inst.r.funct = CPU::InstructionFunct::and_;
      CPU::PGXP::CPU_AND_(inst, before, mask);
    }
    EXPECT_EQ(Get(R_V0).value, value & 0xBFFF3FFFu);
    EXPECT_EQ(Get(R_V0).y, 220.75f);
  }
}

TEST_F(PGXPTest, ClearingLowestBitsBeforeHalvingKeepsFractions)
{
  // Bugs Bunny & Taz averages packed vertices with and 0xFFFEFFFE, then sra 1.
  for (const bool swapped : {false, true})
  {
    Set(swapped ? R_A0 : R_V0, 0x00DD0065, 101.25f, 221.5f);
    Set(swapped ? R_V0 : R_A0, 0xFFFEFFFE, -2.0f, -2.0f, VALID_XY, 0.0f);
    auto inst = R(R_V0, R_A0, R_V1);
    inst.r.funct = CPU::InstructionFunct::and_;
    CPU::PGXP::CPU_AND_(inst, swapped ? 0xFFFEFFFE : 0x00DD0065, swapped ? 0x00DD0065 : 0xFFFEFFFE);
    EXPECT_EQ(Get(R_V1).value, 0x00DC0064u);
    EXPECT_EQ(Get(R_V1).x, 101.25f);
    EXPECT_EQ(Get(R_V1).y, 221.5f);

    CPU::PGXP::CPU_SRA(R(0, R_V1, R_V1, 1), 0x00DC0064);
    EXPECT_EQ(Get(R_V1).x, 50.625f);
    EXPECT_EQ(Get(R_V1).y, 110.75f);
  }

  // Y is only sign bits after the shift, which would put its fraction in X.
  Set(R_V0, 0x00010065, 101.25f, 1.5f);
  Set(R_A0, 0xFFFEFFFE, -2.0f, -2.0f, VALID_XY, 0.0f);
  auto inst = R(R_V0, R_A0, R_V1);
  inst.r.funct = CPU::InstructionFunct::and_;
  CPU::PGXP::CPU_AND_(inst, 0x00010065, 0xFFFEFFFE);
  EXPECT_EQ(Get(R_V1).y, 0.0f);
}

TEST_F(PGXPTest, ChangingFlagsInPackedCoordinatesKeepsFractions)
{
  // Tony Hawk's Pro Skater sets and clears clip flags in the bits of a packed vertex which the GPU ignores.
  static constexpr const std::pair<CPU::InstructionFunct, u32> steps[] = {
    {CPU::InstructionFunct::and_, 0xBFFFBFFFu}, {CPU::InstructionFunct::or_, 0x40004000u},
    {CPU::InstructionFunct::and_, 0x7FFF7FFFu}, {CPU::InstructionFunct::or_, 0x80000000u},
    {CPU::InstructionFunct::xor_, 0x80008000u},
  };

  for (const bool swapped : {false, true})
  {
    for (const auto& [native_x, native_y, x, y] :
         {std::tuple(256, 66, 256.7644f, 66.5088f), std::tuple(-20, 212, -19.25f, 212.75f),
          std::tuple(300, -37, 301.5f, -36.63f)})
    {
      u32 value = (static_cast<u32>(native_y) << 16) | static_cast<u16>(native_x);
      Set(R_V0, value, x, y);
      for (const auto& [funct, flags] : steps)
      {
        Set(R_A0, flags, static_cast<float>(static_cast<s16>(flags)), static_cast<float>(static_cast<s32>(flags) >> 16),
            VALID_XY, 0.0f);

        CPU::Instruction inst = swapped ? R(R_A0, R_V0, R_V0) : R(R_V0, R_A0, R_V0);
        inst.r.funct = funct;
        const u32 rs = swapped ? flags : value;
        const u32 rt = swapped ? value : flags;
        if (funct == CPU::InstructionFunct::and_)
        {
          CPU::PGXP::CPU_AND_(inst, rs, rt);
          value &= flags;
        }
        else if (funct == CPU::InstructionFunct::or_)
        {
          CPU::PGXP::CPU_OR_(inst, rs, rt);
          value |= flags;
        }
        else
        {
          CPU::PGXP::CPU_XOR_(inst, rs, rt);
          value ^= flags;
        }

        ASSERT_EQ(Get(R_V0).value, value);
        EXPECT_NEAR(Get(R_V0).x - static_cast<s16>(value), x - native_x, 0.01);
        EXPECT_NEAR(Get(R_V0).y - static_cast<s16>(value >> 16), y - native_y, 0.01);
        EXPECT_EQ(Get(R_V0).flags & VALID_ALL, VALID_ALL);
        EXPECT_EQ(Get(R_V0).z, 160.0f);
      }
    }
  }

  // The coordinate can look like a mask too, then the value from a 3D vertex is the coordinate.
  for (const bool swapped : {false, true})
  {
    Set(swapped ? R_A0 : R_V0, 0xBFFFBFFF, -16384.75f, -16384.5f);
    Set(swapped ? R_V0 : R_A0, 0x7FFF7FFF, 32767.0f, 32767.0f, VALID_XY, 0.0f);
    CPU::PGXP::CPU_AND_(R(R_V0, R_A0, R_V1), swapped ? 0x7FFF7FFF : 0xBFFFBFFF, swapped ? 0xBFFFBFFF : 0x7FFF7FFF);
    EXPECT_EQ(Get(R_V1).value, 0x3FFF3FFFu);
    EXPECT_EQ(Get(R_V1).x, 16383.25f);
    EXPECT_EQ(Get(R_V1).y, 16383.5f);
  }

  // Changing bits of the coordinate, or a value that isn't from a 3D vertex, uses the native value.
  Set(R_V0, 0x00420100, 256.75f, 66.5f);
  Set(R_A0, 0x84000000, 0.0f, -31744.0f, VALID_XY, 0.0f);
  CPU::PGXP::CPU_OR_(R(R_V0, R_A0, R_V1), 0x00420100, 0x84000000);
  EXPECT_EQ(Get(R_V1).y, -31678.0f);
  Set(R_V0, 0x00420100, 256.75f, 66.5f, VALID_XY, 0.0f);
  Set(R_A0, 0x80000000, 0.0f, -32768.0f, VALID_XY, 0.0f);
  CPU::PGXP::CPU_OR_(R(R_V0, R_A0, R_V1), 0x00420100, 0x80000000);
  EXPECT_EQ(Get(R_V1).y, -32702.0f);
}

TEST_F(PGXPTest, ORIKeepsUnchangedLowHalf)
{
  Set(R_V0, 0x00640064, 100.25f, 100.5f);
  CPU::PGXP::CPU_ORI(I(R_V0, R_V1, 4), 0x00640064);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);

  CPU::PGXP::CPU_ORI(I(R_V0, R_V1, 1), 0x00640064);
  EXPECT_EQ(Get(R_V1).x, 101.0f);

  CPU::PGXP::CPU_ORI(I(R_V0, R_V1, 0), 0x00640064);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 100.5, TOLERANCE);
}

TEST_F(PGXPTest, XORIWithZeroKeepsValue)
{
  Set(R_V0, 0x00640064, 100.25f, 100.5f);
  CPU::PGXP::CPU_XORI(I(R_V0, R_V1, 0), 0x00640064);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);
  EXPECT_NEAR(Get(R_V1).y, 100.5, TOLERANCE);
}

TEST_F(PGXPTest, OrWithNonZeroHalvesUsesUnchangedHalf)
{
  // Upper half comes from the precise source, lower half is changed and low precision.
  Set(R_V0, 0x00640064, 100.25f, 100.5f);
  Set(R_A0, 0x00000001, 1.0f, 0.0f, VALID_XY);
  CPU::PGXP::CPU_OR_(R(R_V0, R_A0, R_V1), 0x00640064, 0x00000001);
  EXPECT_EQ(Get(R_V1).x, 101.0f);
  EXPECT_NEAR(Get(R_V1).y, 100.5, TOLERANCE);
}

TEST_F(PGXPTest, ANDIKeepsUnchangedLowHalf)
{
  Set(R_V0, 0x00640064, 100.25f, 100.5f);
  CPU::PGXP::CPU_ANDI(I(R_V0, R_V1, 0x7FF), 0x00640064);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  CPU::PGXP::CPU_ANDI(I(R_V0, R_V1, 0xFFFF), 0x00640064);
  EXPECT_NEAR(Get(R_V1).x, 100.25, TOLERANCE);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  CPU::PGXP::CPU_ANDI(I(R_V0, R_V1, 0), 0x00640064);
  EXPECT_EQ(Get(R_V1).x, 0.0f);
  EXPECT_EQ(Get(R_V1).y, 0.0f);

  Set(R_V0, 0x0064FF9C, -100.25f, 100.5f);
  CPU::PGXP::CPU_ANDI(I(R_V0, R_V1, 0x7FF), 0x0064FF9C);
  EXPECT_EQ(Get(R_V1).x, static_cast<float>(0x79C));
  EXPECT_TRUE(Get(R_V1).flags & VALID_Z);
}

TEST_F(PGXPTest, OffsetFromSignBitsKeepsVertexDepth)
{
  // Tony Hawk's Pro Skater moves vertices of subdivided edges by a pixel, in the direction from the sign of the edge.
  static constexpr u32 start = 0x005D016B, end = 0x006D01FA, vertex = 0x006501A1;
  for (const bool swapped : {false, true})
  {
    Set(R_V0, start, 363.03784f, 93.124695f, VALID_ALL, 2061.0f);
    Set(R_V1, end, 506.9568f, 109.342575f, VALID_ALL, 2128.0f);
    const u32 delta = swapped ? (start - end) : (end - start);
    CPU::PGXP::CPU_SUB(swapped ? R(R_V0, R_V1, R_A0) : R(R_V1, R_V0, R_A0), swapped ? start : end,
                       swapped ? end : start);

    // The masks don't always change the value, but it still isn't a position.
    CPU::PGXP::CPU_ANDI(I(R_A0, R_A1, 0x2000), delta);
    EXPECT_FALSE(Get(R_A1).flags & VALID_Z);
    const u32 y_sign = (delta & 0x2000) - 4096;
    CPU::PGXP::CPU_ADDI(I(R_A1, R_A1, 0xF000), delta & 0x2000);
    CPU::PGXP::CPU_SLL(R(0, R_A1, R_A1, 4), y_sign);

    const u32 x_bits = static_cast<u32>(static_cast<s32>(delta) >> 28);
    CPU::PGXP::CPU_SRA(R(0, R_A0, R_A0, 28), delta);
    CPU::PGXP::CPU_ANDI(I(R_A0, R_A0, 2), x_bits);
    EXPECT_FALSE(Get(R_A0).flags & VALID_Z);
    CPU::PGXP::CPU_ADDI(I(R_A0, R_A0, 0xFFFF), x_bits & 2);
    const u32 offset = (y_sign << 4) - ((x_bits & 2) - 1);
    CPU::PGXP::CPU_SUB(R(R_A1, R_A0, R_A0), y_sign << 4, (x_bits & 2) - 1);

    Set(R_T2, vertex, 417.04462f, 101.159225f, VALID_ALL, 2085.0f);
    CPU::PGXP::CPU_ADD(R(R_T2, R_A0, R_T2), vertex, offset);
    EXPECT_EQ(Get(R_T2).value, swapped ? 0x006601A0u : 0x006401A2u);
    EXPECT_NEAR(Get(R_T2).x, swapped ? 416.04462 : 418.04462, TOLERANCE);
    EXPECT_NEAR(Get(R_T2).y, swapped ? 102.159225 : 100.159225, TOLERANCE);
    EXPECT_EQ(Get(R_T2).flags & VALID_ALL, VALID_ALL);
    EXPECT_EQ(Get(R_T2).z, 2085.0f);
  }
}

//////////////////////////////////////////////////////////////////////////
// ADDI
//////////////////////////////////////////////////////////////////////////

TEST_F(PGXPTest, ADDIUsesDoublePrecision)
{
  // In float, -0.3 became 65535.7 with only 1/256 precision, giving 15.7031.
  Set(R_V0, 0x00640000, -0.3f, 100.2f);
  CPU::PGXP::CPU_ADDI(I(R_V0, R_V1, 16), 0x00640000);
  EXPECT_NEAR(Get(R_V1).x, 15.7, 0.0001);
}

TEST_F(PGXPTest, ADDAveragesDepthOfMidpoint)
{
  // Syphon Filter 3 subdivides polygons in screen space with a + ((b - a) >> 1).
  Set(R_V0, 0xFFFFFFCE, -49.5f, -1.0f, VALID_ALL, 635.0f);
  Set(R_V1, 0xFFFFFFD9, -38.5f, -1.0f, VALID_ALL, 843.0f);
  CPU::PGXP::CPU_SUB(R(R_V1, R_V0, R_A0), 0xFFFFFFD9, 0xFFFFFFCE);
  CPU::PGXP::CPU_SRA(R(0, R_A0, R_A0, 1), 0x0000000B);
  CPU::PGXP::CPU_ADD(R(R_V0, R_A0, R_A1), 0xFFFFFFCE, 0x00000005);
  EXPECT_EQ(Get(R_A1).value, 0xFFFFFFD3u);
  EXPECT_NEAR(Get(R_A1).x, -44.0, TOLERANCE);
  EXPECT_TRUE(Get(R_A1).flags & VALID_Z);
  EXPECT_NEAR(Get(R_A1).z, 739.0, TOLERANCE);

  // A side without depth doesn't change it.
  Set(R_V1, 0x00000004, 4.0f, 0.0f, VALID_XY, 0.0f);
  CPU::PGXP::CPU_ADD(R(R_V0, R_V1, R_A1), 0xFFFFFFCE, 0x00000004);
  EXPECT_EQ(Get(R_A1).z, 635.0f);
}

TEST_F(PGXPTest, ADDIIgnoresInvalidLowHalf)
{
  Set(R_V0, 0x0064FFF0, 777.25f, 100.25f, VALID_Y | VALID_Z);
  CPU::PGXP::CPU_ADDI(I(R_V0, R_V1, 32), 0x0064FFF0);
  EXPECT_EQ(Get(R_V1).value, 0x00650010u);
  EXPECT_NEAR(Get(R_V1).y, 101.25, TOLERANCE);
}

TEST_F(PGXPTest, ArithmeticOnNativeValuesGivesNativeResult)
{
  const auto set_operand = [](u32 reg, u32 value, bool valid) {
    if (valid)
      Set(reg, value, static_cast<s16>(value), static_cast<s16>(value >> 16), VALID_XY);
    else
      Set(reg, value, 777.25f, -12345.5f, 0);
  };
  const auto check_result = [](u32 expected) {
    const CPU::PGXPValue& result = Get(R_A0);
    EXPECT_EQ(result.value, expected);
    EXPECT_EQ(result.GetValidX(expected), static_cast<float>(static_cast<s16>(expected)));
    EXPECT_EQ(result.GetValidY(expected), static_cast<float>(static_cast<s16>(expected >> 16)));
    EXPECT_FALSE(result.flags & VALID_Z);
  };

  XorShift128PlusPlus rng(1);
  for (u32 i = 0; i < 10000; i++)
  {
    const u32 rs = RandomValue(rng);
    const u32 rt = RandomValue(rng);
    const bool rs_valid = (rng.NextRange(2) != 0);
    const bool rt_valid = (rng.NextRange(2) != 0);
    SCOPED_TRACE(testing::Message() << std::hex << rs << " valid " << rs_valid << ", " << rt << " valid " << rt_valid);
    set_operand(R_V0, rs, rs_valid);
    set_operand(R_V1, rt, rt_valid);

    CPU::PGXP::CPU_ADD(R(R_V0, R_V1, R_A0), rs, rt);
    check_result(rs + rt);

    CPU::PGXP::CPU_SUB(R(R_V0, R_V1, R_A0), rs, rt);
    check_result(rs - rt);

    CPU::PGXP::CPU_ADDI(I(R_V0, R_A0, rt & 0xFFFF), rs);
    check_result(rs + static_cast<u32>(static_cast<s32>(static_cast<s16>(rt))));
  }
}

//////////////////////////////////////////////////////////////////////////
// Shift matrices
//////////////////////////////////////////////////////////////////////////

namespace {

enum class ShiftOp
{
  SLL,
  SRL,
  SRA,
};

static constexpr u32 s_shift_matrix_inputs[] = {0x00000000, 0x00000001, 0xFFFFFFFF, 0xFFFF0000, 0x00010000, 0x12345678,
                                                0x80000000, 0x7FFFFFFF, 0x80008000, 0x00008000, 0xFFFF8000, 0x0000FFFF,
                                                0x80007FFF, 0xFFFEEC00, 0xFFF9D1F8, 0x68DB8BAD};

static void DoShift(ShiftOp op, u32 rt, u32 rd, u32 sh, u32 value)
{
  CPU::Instruction i{};
  i.r.rt = static_cast<CPU::Reg>(rt);
  i.r.rd = static_cast<CPU::Reg>(rd);
  i.r.shamt = sh;
  switch (op)
  {
    case ShiftOp::SLL:
      CPU::PGXP::CPU_SLL(i, value);
      break;
    case ShiftOp::SRL:
      CPU::PGXP::CPU_SRL(i, value);
      break;
    case ShiftOp::SRA:
      CPU::PGXP::CPU_SRA(i, value);
      break;
  }
}

} // namespace

TEST_F(PGXPTest, ShiftValidOutputsIgnoreInvalidComponents)
{
  // Whatever is left in an invalid half must not change a valid output.
  for (const ShiftOp op : {ShiftOp::SLL, ShiftOp::SRL, ShiftOp::SRA})
  {
    for (const u32 input : s_shift_matrix_inputs)
    {
      for (u32 sh = 0; sh < 32; sh++)
      {
        for (const u32 valid : {VALID_X | VALID_Z, VALID_Y | VALID_Z})
        {
          const float x = static_cast<float>(static_cast<s16>(input)) + 0.25f;
          const float y = static_cast<float>(static_cast<s16>(input >> 16)) + 0.25f;

          Set(R_V0, input, (valid & VALID_X) ? x : 777.25f, (valid & VALID_Y) ? y : 777.25f, valid);
          DoShift(op, R_V0, R_V1, sh, input);
          const CPU::PGXPValue first = Get(R_V1);

          Set(R_V0, input, (valid & VALID_X) ? x : -12345.5f, (valid & VALID_Y) ? y : -12345.5f, valid);
          DoShift(op, R_V0, R_V1, sh, input);
          const CPU::PGXPValue& second = Get(R_V1);

          SCOPED_TRACE(testing::Message() << static_cast<int>(op) << " " << std::hex << input << std::dec << " by "
                                          << sh << " valid " << valid);
          EXPECT_EQ(first.flags, second.flags);
          if (second.flags & VALID_X)
            EXPECT_EQ(first.x, second.x);
          if (second.flags & VALID_Y)
            EXPECT_EQ(first.y, second.y);
        }
      }
    }
  }
}

TEST_F(PGXPTest, ShiftResultDoesNotDependOnAliasing)
{
  for (const ShiftOp op : {ShiftOp::SLL, ShiftOp::SRL, ShiftOp::SRA})
  {
    for (const u32 input : s_shift_matrix_inputs)
    {
      for (u32 sh = 0; sh < 32; sh++)
      {
        for (const u32 valid : {u32{VALID_ALL}, VALID_X | VALID_Z, VALID_Y | VALID_Z, u32{VALID_XY}})
        {
          const float x = static_cast<float>(static_cast<s16>(input)) + 0.25f;
          const float y = static_cast<float>(static_cast<s16>(input >> 16)) - 0.75f;

          Set(R_V0, input, x, y, valid);
          DoShift(op, R_V0, R_V1, sh, input);
          const CPU::PGXPValue separate = Get(R_V1);

          Set(R_V0, input, x, y, valid);
          DoShift(op, R_V0, R_V0, sh, input);
          const CPU::PGXPValue& aliased = Get(R_V0);

          SCOPED_TRACE(testing::Message() << static_cast<int>(op) << " " << std::hex << input << std::dec << " by "
                                          << sh << " valid " << valid);
          EXPECT_EQ(std::memcmp(&separate, &aliased, sizeof(separate)), 0);
        }
      }
    }
  }
}

TEST_F(PGXPTest, ShiftOfInvalidValueOnlyTracksFlags)
{
  const auto check_invalid = [](u32 expected, u32 bitfield) {
    EXPECT_EQ(Get(R_V1).value, expected);
    EXPECT_EQ(Get(R_V1).flags & (VALID_ALL | BITFIELD), bitfield);
  };

  XorShift128PlusPlus rng(1);
  for (u32 i = 0; i < 10000; i++)
  {
    const u32 value = RandomValue(rng);
    const u32 sh = static_cast<u32>(rng.NextRange(32));
    const u32 bitfield = rng.NextRange(2) ? BITFIELD : 0;
    SCOPED_TRACE(testing::Message() << std::hex << value << std::dec << " by " << sh << " bitfield " << bitfield);
    Set(R_V0, value, 777.25f, -12345.5f, bitfield);

    // Set when significant bits are shifted out.
    const u32 left = value << sh;
    const bool shifted_out = ((static_cast<s32>(left) >> sh) != static_cast<s32>(value));
    const u32 left_bitfield = (sh >= 16) ? bitfield : (shifted_out ? BITFIELD : 0);
    CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, sh), value);
    check_invalid(left, left_bitfield);
    CPU::PGXP::CPU_SLLV(R(R_A0, R_V0, R_V1), sh, value);
    check_invalid(left, left_bitfield);

    // Cleared when only the upper half is left.
    const u32 right = value >> sh;
    const u32 right_signed = static_cast<u32>(static_cast<s32>(value) >> sh);
    const u32 right_bitfield = (sh >= 16) ? 0 : bitfield;
    CPU::PGXP::CPU_SRL(R(0, R_V0, R_V1, sh), value);
    check_invalid(right, right_bitfield);
    CPU::PGXP::CPU_SRLV(R(R_A0, R_V0, R_V1), sh, value);
    check_invalid(right, right_bitfield);
    CPU::PGXP::CPU_SRAV(R(R_A0, R_V0, R_V1), sh, value);
    check_invalid(right_signed, right_bitfield);

    CPU::PGXP::CPU_SRA(R(0, R_V0, R_V1, sh), value);
    if (sh == 0 || sh >= 16)
    {
      check_invalid(right_signed, right_bitfield);
      continue;
    }

    // Rounded to the native result without depth.
    EXPECT_EQ(Get(R_V1).value, right_signed);
    EXPECT_EQ(Get(R_V1).flags, VALID_XY | VALID_TAINTED_Z);
    EXPECT_EQ(Get(R_V1).x, static_cast<float>(static_cast<s16>(right_signed)));
    EXPECT_EQ(Get(R_V1).y, static_cast<float>(static_cast<s16>(right_signed >> 16)));
  }
}

TEST_F(PGXPTest, LeftShiftOfNativeValueGivesNativeResult)
{
  static constexpr u32 valid_flags[] = {VALID_X, VALID_Y, VALID_XY};

  XorShift128PlusPlus rng(1);
  for (u32 i = 0; i < 10000; i++)
  {
    const u32 value = RandomValue(rng);
    const u32 sh = static_cast<u32>(rng.NextRange(32));
    const u32 valid = valid_flags[rng.NextRange(std::size(valid_flags))];
    const u32 bitfield = rng.NextRange(2) ? BITFIELD : 0;
    SCOPED_TRACE(testing::Message() << std::hex << value << std::dec << " by " << sh << " valid " << valid
                                    << " bitfield " << bitfield);
    Set(R_V0, value, (valid & VALID_X) ? static_cast<s16>(value) : 777.25f,
        (valid & VALID_Y) ? static_cast<s16>(value >> 16) : -12345.5f, valid | bitfield);

    const u32 expected = value << sh;
    const bool shifted_out = ((static_cast<s32>(expected) >> sh) != static_cast<s32>(value));
    u32 expected_flags = valid;
    if (sh < 16)
      expected_flags |= shifted_out ? BITFIELD : 0;
    else // the zero shifted into X is only valid if Y was
      expected_flags |= bitfield | ((valid & VALID_Y) ? VALID_X : 0);

    const auto check_result = [&]() {
      const CPU::PGXPValue& result = Get(R_V1);
      EXPECT_EQ(result.value, expected);
      EXPECT_EQ(result.flags & (VALID_ALL | BITFIELD), expected_flags);
      EXPECT_EQ(result.GetValidX(expected), static_cast<float>(static_cast<s16>(expected)));
      EXPECT_EQ(result.GetValidY(expected), static_cast<float>(static_cast<s16>(expected >> 16)));
    };

    CPU::PGXP::CPU_SLL(R(0, R_V0, R_V1, sh), value);
    check_result();
    CPU::PGXP::CPU_SLLV(R(R_A0, R_V0, R_V1), sh, value);
    check_result();
  }
}

//////////////////////////////////////////////////////////////////////////
// MVMVA: matrix/vector precision and native execution
//////////////////////////////////////////////////////////////////////////

class PGXPMVMVATest : public PGXPTest
{
protected:
  void SetUp() override
  {
    PGXPTest::SetUp();
    CPU::g_state.gte_regs = {};
    m_old_enable = g_settings.gpu_pgxp_enable;
    m_old_cpu = g_settings.gpu_pgxp_cpu;
    g_settings.gpu_pgxp_enable = true;
    g_settings.gpu_pgxp_cpu = true;
  }

  void TearDown() override
  {
    g_settings.gpu_pgxp_enable = m_old_enable;
    g_settings.gpu_pgxp_cpu = m_old_cpu;
  }

  static u32 Command(u32 matrix, u32 vector, u32 translation, bool shift = false, bool lm = false)
  {
    return 0x12u | (matrix << 17) | (vector << 15) | (translation << 13) | (u32(shift) << 19) | (u32(lm) << 10);
  }

  static void Shadow(u32 index, float x, float y, u32 flags = VALID_XY)
  {
    CPU::g_state.pgxp_gte[index] = {x, y, 500.0f, CPU::g_state.gte_regs.r32[index], flags};
  }

  bool m_old_enable;
  bool m_old_cpu;
};

TEST_F(PGXPMVMVATest, ApeEscapeSubdivisionRetainsFractionsThroughCPUDivide)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.dr32[9] = 676;
  regs.dr32[10] = 484;

  // The game packs the X and Y of both projected endpoints with OR, and loads them into the light matrix with CTC2.
  const auto pack = [](u32 llm_index, s16 c0, float p0, s16 c1, float p1) {
    const u32 lo = static_cast<u16>(c0);
    const u32 hi = static_cast<u32>(static_cast<u16>(c1)) << 16;
    Set(R_A0, lo, p0, 0.0f, VALID_ALL, 676.0f);
    Set(R_A1, hi, 0.0f, p1, VALID_ALL, 484.0f);
    CPU_OR_(R(R_A0, R_A1, R_V0), lo, hi);
    if constexpr (CPU::PGXP::BITWISE_AVERAGE_PACKED_DEPTH)
      EXPECT_FLOAT_EQ(Get(R_V0).z, 580.0f);

    const u32 control_reg = llm_index - 32;
    CPU::Instruction ctc{0x48C00000u | (R_V0 << 16) | (control_reg << 11)};
    GTE::WriteRegister(llm_index, lo | hi);
    CPU_MTC2(ctc, lo | hi);
  };
  pack(40, 101, 101.75f, 387, 387.85f);
  pack(43, 231, 231.6f, 290, 290.1f);

  GTE::ExecuteInstruction(Command(1, 3, 3, false, true));
  EXPECT_EQ(regs.MAC1, 255584);
  EXPECT_EQ(regs.MAC3, 296516);
  const auto& mac = CPU::g_state.pgxp_gte[25];
  EXPECT_NEAR(Scalar(mac), 101.75 * 676 + 387.85 * 484, 0.02);
  EXPECT_EQ(mac.flags & VALID_XYZ, VALID_XYZ);

  // Midpoint depth of the camera space edge.
  if constexpr (CPU::PGXP::BITWISE_AVERAGE_PACKED_DEPTH)
    EXPECT_FLOAT_EQ(mac.z, 580.0f);

  // MFC2 followed by ADD, DIV, MFLO preserves precision as used by the game.
  CPU::Instruction mfc{};
  mfc.r.rt = static_cast<CPU::Reg>(R_V0);
  mfc.r.rd = static_cast<CPU::Reg>(25);
  CPU_MFC2(mfc, regs.dr32[25]);
  CPU_ADD(R(R_V0, R_A0, R_V0), regs.dr32[25], 1160);
  CPU_DIV(R(R_V0, R_A1, R_V1), regs.dr32[25] + 1160, 1160);
  const auto& lo = CPU::g_state.pgxp_gpr[static_cast<u32>(CPU::Reg::lo)];
  EXPECT_NEAR(lo.x, (101.75 * 676 + 387.85 * 484) / 1160 + 1, 0.001);
  EXPECT_TRUE(lo.flags & VALID_Z);
  EXPECT_FLOAT_EQ(lo.z, mac.z);
}

TEST_F(PGXPMVMVATest, MatrixComponentsWithoutDepthGiveNoDepth)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.LLM[0][0] = 10;
  regs.LLM[0][1] = 20;
  regs.dr32[9] = 1;
  regs.dr32[10] = 1;
  Shadow(40, 10.5f, 20.5f, VALID_XY);
  GTE::ExecuteInstruction(Command(1, 3, 3));
  EXPECT_EQ(CPU::g_state.pgxp_gte[25].flags & VALID_XYZ, VALID_XY);
}

TEST_F(PGXPMVMVATest, AllStandardSelectorsKeepNativeRegistersAndFlags)
{
  for (u32 matrix = 0; matrix < 4; matrix++)
  {
    for (u32 vector = 0; vector < 4; vector++)
    {
      for (u32 translation = 0; translation < 4; translation++)
      {
        for (bool shift : {false, true})
        {
          for (bool lm : {false, true})
          {
            for (bool compiled : {false, true})
            {
              SCOPED_TRACE(testing::Message() << matrix << ',' << vector << ',' << translation << ',' << shift << ','
                                              << lm << ',' << compiled);
              auto& regs = CPU::g_state.gte_regs;
              regs = {};
              for (u32 i = 0; i < 63; i++)
              {
                const s16 lo = static_cast<s16>(int(i) * 13 - 300);
                const s16 hi = static_cast<s16>(int(i) * 7 - 200);
                regs.r32[i] = u32(u16(lo)) | (u32(u16(hi)) << 16);
                Shadow(i, lo + 0.25f, hi - 0.5f);
              }
              for (u32 i = 9; i < 12; i++)
              {
                regs.dr32[i] = static_cast<u32>(static_cast<s32>(int(i) - 10));
                Shadow(i, int(i) - 9.75f, int(i) < 10 ? -1.0f : 0.0f);
              }
              const auto initial = regs;
              const u32 command = Command(matrix, vector, translation, shift, lm);
              g_settings.gpu_pgxp_cpu = false;
              GTE::ExecuteInstruction(command);
              const auto expected = regs;
              regs = initial;
              g_settings.gpu_pgxp_cpu = true;
              if (compiled)
              {
                TickCount ticks;
                GTE::GetInstructionImpl(command, &ticks)(GTE::Instruction{command});
              }
              else
              {
                GTE::ExecuteInstruction(command);
              }
              EXPECT_EQ(std::memcmp(&regs, &expected, sizeof(regs)), 0);
            }
          }
        }
      }
    }
  }
}

TEST_F(PGXPMVMVATest, IRInputsAreSnapshottedBeforeOutputsOverwriteThem)
{
  auto& regs = CPU::g_state.gte_regs;
  for (u32 row = 0; row < 3; row++)
    regs.LLM[row][0] = 1;
  regs.dr32[9] = 4;
  Shadow(9, 4.5f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 3, 3));
  for (u32 row = 0; row < 3; row++)
    EXPECT_FLOAT_EQ(CPU::g_state.pgxp_gte[25 + row].x, 4.5f);
}

TEST_F(PGXPMVMVATest, PackedVectorAndPartialMatrixValidity)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.V1[1] = 3;
  regs.LCM[0][1] = 2;
  Shadow(2, 900.0f, 3.5f, VALID_Y);
  Shadow(48, 900.0f, 2.25f, VALID_Y);
  GTE::ExecuteInstruction(Command(2, 1, 3));
  EXPECT_EQ(regs.MAC1, 6);
  EXPECT_FLOAT_EQ(CPU::g_state.pgxp_gte[25].x, 7.875f);
}

TEST_F(PGXPMVMVATest, TranslationShiftAndSignedResult)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.BK[0] = -2;
  Shadow(45, -1.5f, -1.0f);
  GTE::ExecuteInstruction(Command(1, 0, 1, true));
  EXPECT_EQ(regs.MAC1, -2);
  EXPECT_DOUBLE_EQ(Scalar(CPU::g_state.pgxp_gte[25]), -1.5);
}

TEST_F(PGXPMVMVATest, FarColorBugDiscardsTranslationAndFirstProduct)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.FC[0] = 100;
  regs.LLM[0][0] = 10;
  regs.LLM[0][1] = 2;
  regs.LLM[0][2] = 3;
  regs.V0[0] = 5;
  regs.V0[1] = 6;
  regs.V0[2] = 7;
  Shadow(0, 5.5f, 6.25f);
  Shadow(1, 7.5f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 0, 2));
  EXPECT_EQ(regs.MAC1, 33);
  EXPECT_FLOAT_EQ(CPU::g_state.pgxp_gte[25].x, 35.0f);
}

TEST_F(PGXPMVMVATest, SaturatedIRDoesNotClampPreciseMAC)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.LLM[0][0] = 100;
  regs.V0[0] = -400;
  Shadow(0, -400.25f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 0, 3, false, true));
  EXPECT_EQ(regs.MAC1, -40000);
  EXPECT_EQ(regs.IR1, 0);
  EXPECT_DOUBLE_EQ(Scalar(CPU::g_state.pgxp_gte[25]), -40025.0);
  EXPECT_EQ(CPU::g_state.pgxp_gte[9].x, 0.0f);
  EXPECT_EQ(CPU::g_state.pgxp_gte[9].y, 0.0f);
}

TEST_F(PGXPMVMVATest, StaleInputsAndUnsupportedOrOverflowingResultsInvalidateOldPrecision)
{
  auto& regs = CPU::g_state.gte_regs;
  for (u32 kind = 0; kind < 5; kind++)
  {
    regs = {};
    CPU::PGXP::Reset();
    regs.RT[0][0] = 1;
    regs.V0[0] = 1;
    Shadow(0, 1.25f, 0.0f);
    if (kind == 0)
      CPU::g_state.pgxp_gte[0].value = 99;
    else if (kind == 2)
    {
      regs.TR[0] = 0x7FFFFFFF;
      regs.RT[0][0] = 32767;
      regs.V0[0] = 32767;
      Shadow(0, 32767.25f, 0.0f);
    }
    else if (kind == 3)
    {
      regs.TR[0] = 0x100000;
      Shadow(37, 0.0f, 16.0f);
    }
    else if (kind == 4)
    {
      // Native MAC wraps at 32 bits even though the shadow result is just inside the signed range.
      regs.TR[0] = 262160;
      regs.RT[0][0] = 32767;
      regs.V0[0] = 32767;
      Shadow(0, 32765.5f, 0.0f);
    }
    // For the stale-input case, the old shadow's native value already equals the new result.
    regs.dr32[25] = 1;
    regs.dr32[9] = 1;
    Shadow(25, 999.5f, 0.0f, VALID_ALL);
    Shadow(9, 999.5f, 0.0f, VALID_ALL);
    GTE::ExecuteInstruction(Command(kind == 1 ? 3 : 0, 0, kind >= 2 ? 0 : 3));
    EXPECT_EQ(CPU::g_state.pgxp_gte[25].flags, 0u);
    EXPECT_EQ(CPU::g_state.pgxp_gte[9].flags, 0u);
  }
}

TEST_F(PGXPMVMVATest, StandardSelectorsPropagateVectorFractions)
{
  for (u32 matrix = 1; matrix < 3; matrix++)
  {
    for (u32 vector = 0; vector < 4; vector++)
    {
      for (u32 translation = 0; translation < 4; translation++)
      {
        for (bool shift : {false, true})
        {
          CPU::PGXP::Reset();
          auto& regs = CPU::g_state.gte_regs;
          regs = {};
          const u32 matrix_base = 32 + matrix * 8;
          for (u32 row = 0; row < 3; row++)
          {
            for (u32 col = 0; col < 3; col++)
            {
              const u32 offset = row * 3 + col;
              regs.r32[matrix_base + offset / 2] |= (row + col + 1) << ((offset & 1) * 16);
            }
            regs.TR[row] = 2;
            regs.BK[row] = 3;
          }
          if (vector == 3)
          {
            for (u32 i = 0; i < 3; i++)
            {
              regs.dr32[9 + i] = 2 * (i + 1);
              Shadow(9 + i, 2 * (i + 1) + 0.5f, 0.0f);
            }
          }
          else
          {
            regs.dr32[vector * 2] = 2 | (4 << 16);
            regs.dr32[vector * 2 + 1] = 6;
            Shadow(vector * 2, 2.5f, 4.5f);
            Shadow(vector * 2 + 1, 6.5f, 0.0f);
          }
          GTE::ExecuteInstruction(Command(matrix, vector, translation, shift));
          for (u32 row = 0; row < 3; row++)
          {
            double expected = translation < 2 ? (translation + 2) * 4096.0 : 0.0;
            for (u32 col = translation == 2 ? 1 : 0; col < 3; col++)
              expected += (row + col + 1) * (2 * (col + 1) + 0.5);
            if (shift)
              expected /= 4096.0;
            const auto& mac = CPU::g_state.pgxp_gte[25 + row];
            EXPECT_EQ(mac.flags & VALID_XY, VALID_XY);
            EXPECT_NEAR(Scalar(mac), expected, 0.001);
          }
        }
      }
    }
  }
}

TEST_F(PGXPMVMVATest, RotationMatrixResultsStayNative)
{
  // Games depend on the truncated results of libgte's ApplyMatrix(), RotTrans(), etc.
  auto& regs = CPU::g_state.gte_regs;
  regs.RT[0][0] = 2;
  regs.TR[0] = 5;
  regs.V0[0] = 3;
  Shadow(32, 2.5f, 0.0f);
  Shadow(37, 5.5f, 0.0f);
  Shadow(0, 3.25f, 0.0f);
  Shadow(9, 1.5f, 0.0f);
  Shadow(25, 1.5f, 0.0f);
  GTE::ExecuteInstruction(Command(0, 0, 0, true));
  EXPECT_EQ(regs.MAC1, 5);
  EXPECT_EQ(CPU::g_state.pgxp_gte[25].flags, 0u);
  EXPECT_EQ(CPU::g_state.pgxp_gte[9].flags, 0u);
}

TEST_F(PGXPMVMVATest, TranslationUsesNativeValueLikeRTPS)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.LLM[0][0] = 2;
  regs.TR[0] = 5;
  regs.V0[0] = 3;
  Shadow(40, 2.5f, 0.0f);
  Shadow(37, 5.5f, 0.0f);
  Shadow(0, 3.25f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 0, 0, true));
  EXPECT_EQ(regs.MAC1, 5);
  EXPECT_NEAR(Scalar(CPU::g_state.pgxp_gte[25]), 5.0 + 8.125 / 4096.0, 1e-6);
}

TEST_F(PGXPMVMVATest, AccumulatedPrecisionIsKept)
{
  // 10.75 scaled by four is 43 against a native 40, which an identity transform must keep.
  auto& regs = CPU::g_state.gte_regs;
  regs.LLM[0][0] = 4;
  regs.V0[0] = 10;
  Shadow(40, 4.0f, 0.0f);
  Shadow(0, 10.75f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 0, 3));
  EXPECT_EQ(regs.MAC1, 40);
  EXPECT_NEAR(Scalar(CPU::g_state.pgxp_gte[25]), 43.0, 0.001);

  regs.LLM[0][0] = 1;
  Shadow(40, 1.0f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 3, 3));
  EXPECT_EQ(regs.MAC1, 40);
  EXPECT_NEAR(Scalar(CPU::g_state.pgxp_gte[25]), 43.0, 0.001);
}

TEST_F(PGXPMVMVATest, SelectingOneHalfOfPackedWordGivesNoDepth)
{
  // The word's depth is the average of both halves, which doesn't belong to either one alone.
  auto& regs = CPU::g_state.gte_regs;
  regs.LLM[0][0] = 101;
  regs.LLM[0][1] = 387;
  regs.IR1 = 1;
  CPU::g_state.pgxp_gte[40] = {101.75f, 387.85f, 200.0f, regs.r32[40], VALID_ALL};
  GTE::ExecuteInstruction(Command(1, 3, 3));
  EXPECT_EQ(regs.MAC1, 101);
  const auto& mac = CPU::g_state.pgxp_gte[25];
  EXPECT_NEAR(Scalar(mac), 101.75, 0.001);
  EXPECT_FALSE(mac.flags & VALID_Z);

  regs.IR1 = 1;
  regs.IR2 = 1;
  GTE::ExecuteInstruction(Command(1, 3, 3));
  EXPECT_NEAR(Scalar(mac), 101.75 + 387.85, 0.01);
  EXPECT_TRUE(mac.flags & VALID_Z);
  EXPECT_FLOAT_EQ(mac.z, 200.0f);
}

TEST_F(PGXPMVMVATest, PreciseIRIsClampedToSaturationRange)
{
  auto& regs = CPU::g_state.gte_regs;
  regs.LLM[0][0] = 1;
  Shadow(40, 1.0f, 0.0f);
  Shadow(0, -0.5f, 0.0f);
  GTE::ExecuteInstruction(Command(1, 0, 3, false, true));
  EXPECT_EQ(regs.IR1, 0);
  EXPECT_NEAR(Scalar(CPU::g_state.pgxp_gte[25]), -0.5, 0.001);
  EXPECT_EQ(CPU::g_state.pgxp_gte[9].x, 0.0f);
  EXPECT_EQ(CPU::g_state.pgxp_gte[9].y, 0.0f);
}

TEST_F(PGXPMVMVATest, OtherInstructionsInvalidatePreciseMACAndIR)
{
  auto& regs = CPU::g_state.gte_regs;
  for (bool compiled : {false, true})
  {
    for (u32 command : {0x28u, 0x2Du})
    {
      SCOPED_TRACE(testing::Message() << compiled << ',' << command);
      regs = {};
      // SQR of IR=1 produces the same native MAC and IR as before.
      for (u32 i = 0; i < 3; i++)
      {
        regs.dr32[9 + i] = 1;
        regs.dr32[25 + i] = 1;
        Shadow(9 + i, 1.25f, 0.0f);
        Shadow(25 + i, 1.25f, 0.0f);
      }
      if (compiled)
      {
        TickCount ticks;
        GTE::GetInstructionImpl(command, &ticks)(GTE::Instruction{command});
      }
      else
      {
        GTE::ExecuteInstruction(command);
      }

      // AVSZ3 only writes MAC0/OTZ, so it keeps them.
      const u32 expected = (command == 0x2Du) ? VALID_XY : 0u;
      for (u32 i = 0; i < 3; i++)
      {
        EXPECT_EQ(CPU::g_state.pgxp_gte[9 + i].flags, expected);
        EXPECT_EQ(CPU::g_state.pgxp_gte[25 + i].flags, expected);
      }
    }
  }
}

TEST_F(PGXPTest, ORPackingHalvesOfTwoValuesAveragesDepth)
{
  Set(R_A0, 0x00000065, 101.75f, 0.0f, VALID_ALL, 600.0f);
  Set(R_A1, 0x01830000, 0.0f, 387.85f, VALID_ALL, 400.0f);
  CPU_OR_(R(R_A0, R_A1, R_V0), 0x00000065, 0x01830000);
  EXPECT_FLOAT_EQ(Get(R_V0).x, 101.75f);
  EXPECT_FLOAT_EQ(Get(R_V0).y, 387.85f);
  if constexpr (CPU::PGXP::BITWISE_AVERAGE_PACKED_DEPTH)
    EXPECT_FLOAT_EQ(Get(R_V0).z, 500.0f);

  // Both halves from one side keep that side's depth.
  Set(R_A0, 0x01830065, 101.75f, 387.85f, VALID_ALL, 600.0f);
  Set(R_A1, 0x00010001, 1.0f, 1.0f, VALID_ALL, 400.0f);
  CPU_OR_(R(R_A0, R_A1, R_V0), 0x01830065, 0x00010001);
  EXPECT_FLOAT_EQ(Get(R_V0).z, 600.0f);

  // One side without depth keeps the depth of the other.
  Set(R_A0, 0x00000065, 101.75f, 0.0f, VALID_XY, 0.0f);
  Set(R_A1, 0x01830000, 0.0f, 387.85f, VALID_ALL, 400.0f);
  CPU_OR_(R(R_A0, R_A1, R_V0), 0x00000065, 0x01830000);
  EXPECT_FLOAT_EQ(Get(R_V0).z, 400.0f);
}
