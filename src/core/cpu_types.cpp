// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_types.h"

#include "common/assert.h"
#include "common/bitset.h"

#include <array>

static const std::array<const char*, 36> s_reg_names = {
  {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "s0", "s1",
   "s2",   "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra", "hi", "lo", "pc", "npc"}};

const char* CPU::GetRegName(Reg reg)
{
  DebugAssert(reg < Reg::count);
  return s_reg_names[static_cast<u8>(reg)];
}

bool CPU::IsNopInstruction(const Instruction instruction)
{
  // TODO: Handle other types of nop.
  return (instruction.bits == 0);
}

bool CPU::IsBranchInstruction(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::j:
    case InstructionOp::jal:
    case InstructionOp::b:
    case InstructionOp::beq:
    case InstructionOp::bgtz:
    case InstructionOp::blez:
    case InstructionOp::bne:
      return true;

    case InstructionOp::funct:
    {
      switch (instruction.r.funct)
      {
        case InstructionFunct::jr:
        case InstructionFunct::jalr:
          return true;

        default:
          return false;
      }
    }

    case InstructionOp::cop0:
    case InstructionOp::cop1:
    case InstructionOp::cop2:
    case InstructionOp::cop3:
      return IsCoprocessorBranchInstruction(instruction);

    default:
      return false;
  }
}

bool CPU::IsCoprocessorBranchInstruction(const Instruction instruction)
{
  return ((instruction.bits >> 28) == 0b0100 && instruction.cop.IsCommonInstruction() &&
          instruction.cop.CommonOp() == CopCommonInstruction::bcnc);
}

bool CPU::IsUnconditionalBranchInstruction(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::j:
    case InstructionOp::jal:
    case InstructionOp::b:
      return true;

    case InstructionOp::beq:
    {
      if (instruction.i.rs == Reg::zero && instruction.i.rt == Reg::zero)
        return true;
      else
        return false;
    }
    break;

    case InstructionOp::funct:
    {
      switch (instruction.r.funct)
      {
        case InstructionFunct::jr:
        case InstructionFunct::jalr:
          return true;

        default:
          return false;
      }
    }

    default:
      return false;
  }
}

bool CPU::IsDirectBranchInstruction(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::j:
    case InstructionOp::jal:
    case InstructionOp::b:
    case InstructionOp::beq:
    case InstructionOp::bgtz:
    case InstructionOp::blez:
    case InstructionOp::bne:
      return true;

    default:
      return false;
  }
}

VirtualMemoryAddress CPU::GetDirectBranchTarget(const Instruction instruction, VirtualMemoryAddress instruction_pc)
{
  const VirtualMemoryAddress pc = instruction_pc + 4;

  switch (instruction.op)
  {
    case InstructionOp::j:
    case InstructionOp::jal:
      return (pc & UINT32_C(0xF0000000)) | (instruction.j.target << 2);

    case InstructionOp::b:
    case InstructionOp::beq:
    case InstructionOp::bgtz:
    case InstructionOp::blez:
    case InstructionOp::bne:
      return (pc + (instruction.i.imm_sext32() << 2));

    default:
      return pc;
  }
}

bool CPU::IsCallInstruction(const Instruction instruction)
{
  return (instruction.op == InstructionOp::funct && instruction.r.funct == InstructionFunct::jalr) ||
         (instruction.op == InstructionOp::jal);
}

bool CPU::IsReturnInstruction(const Instruction instruction)
{
  if (instruction.op != InstructionOp::funct)
    return false;

  // j(al)r ra
  if (instruction.r.funct == InstructionFunct::jr || instruction.r.funct == InstructionFunct::jalr)
    return (instruction.r.rs == Reg::ra);

  return false;
}

bool CPU::IsMemoryLoadInstruction(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::lb:
    case InstructionOp::lh:
    case InstructionOp::lw:
    case InstructionOp::lbu:
    case InstructionOp::lhu:
    case InstructionOp::lwl:
    case InstructionOp::lwr:
      return true;

    case InstructionOp::lwc2:
      return true;

    default:
      return false;
  }
}

bool CPU::IsMemoryStoreInstruction(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::sb:
    case InstructionOp::sh:
    case InstructionOp::sw:
    case InstructionOp::swl:
    case InstructionOp::swr:
      return true;

    case InstructionOp::swc2:
      return true;

    default:
      return false;
  }
}

std::optional<VirtualMemoryAddress> CPU::GetLoadStoreEffectiveAddress(const Instruction instruction,
                                                                      const Registers* regs)
{
  switch (instruction.op)
  {
    case InstructionOp::lb:
    case InstructionOp::lh:
    case InstructionOp::lw:
    case InstructionOp::lbu:
    case InstructionOp::lhu:
    case InstructionOp::lwc2:
    case InstructionOp::sb:
    case InstructionOp::sh:
    case InstructionOp::sw:
    case InstructionOp::swc2:
      return (regs->r[static_cast<u32>(instruction.i.rs.GetValue())] + instruction.i.imm_sext32());

    case InstructionOp::lwl:
    case InstructionOp::lwr:
    case InstructionOp::swl:
    case InstructionOp::swr:
      return (regs->r[static_cast<u32>(instruction.i.rs.GetValue())] + instruction.i.imm_sext32()) & ~UINT32_C(3);

    default:
      return std::nullopt;
  }
}

bool CPU::InstructionHasLoadDelay(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::lb:
    case InstructionOp::lh:
    case InstructionOp::lw:
    case InstructionOp::lbu:
    case InstructionOp::lhu:
    case InstructionOp::lwl:
    case InstructionOp::lwr:
      return true;

    case InstructionOp::cop0:
    case InstructionOp::cop2:
    {
      if (instruction.cop.IsCommonInstruction())
      {
        const CopCommonInstruction common_op = instruction.cop.CommonOp();
        return (common_op == CopCommonInstruction::cfcn || common_op == CopCommonInstruction::mfcn);
      }

      return false;
    }

    default:
      return false;
  }
}

bool CPU::IsExitBlockInstruction(const Instruction instruction)
{
  switch (instruction.op)
  {
    case InstructionOp::funct:
    {
      switch (instruction.r.funct)
      {
        case InstructionFunct::syscall:
        case InstructionFunct::break_:
          return true;

        default:
          return false;
      }
    }

    case InstructionOp::cop0:
    {
      if (!instruction.cop.IsCommonInstruction() || instruction.cop.CommonOp() != CopCommonInstruction::mtcn)
        return false;

      // Changing the breakpoint can send the following instructions to the interpreter, so they need their own block.
      switch (static_cast<Cop0Reg>(instruction.r.rd.GetValue()))
      {
        case Cop0Reg::BPC:
        case Cop0Reg::BPCM:
        case Cop0Reg::DCIC:
          return true;

        default:
          return false;
      }
    }

    default:
      return false;
  }
}

bool CPU::IsValidInstruction(const Instruction instruction)
{
  static constexpr BitSet<64> valid_op_map = []() constexpr {
    constexpr InstructionOp values[] = {
      InstructionOp::b,
      InstructionOp::j,
      InstructionOp::jal,
      InstructionOp::beq,
      InstructionOp::bne,
      InstructionOp::blez,
      InstructionOp::bgtz,
      InstructionOp::addi,
      InstructionOp::addiu,
      InstructionOp::slti,
      InstructionOp::sltiu,
      InstructionOp::andi,
      InstructionOp::ori,
      InstructionOp::xori,
      InstructionOp::lui,

      // Invalid COP0-3 ops don't raise #RI?
      InstructionOp::cop0,
      InstructionOp::cop1,
      InstructionOp::cop2,
      InstructionOp::cop3,

      InstructionOp::lb,
      InstructionOp::lh,
      InstructionOp::lwl,
      InstructionOp::lw,
      InstructionOp::lbu,
      InstructionOp::lhu,
      InstructionOp::lwr,
      InstructionOp::sb,
      InstructionOp::sh,
      InstructionOp::swl,
      InstructionOp::sw,
      InstructionOp::swr,
      InstructionOp::lwc0,
      InstructionOp::lwc1,
      InstructionOp::lwc2,
      InstructionOp::lwc3,
      InstructionOp::swc0,
      InstructionOp::swc1,
      InstructionOp::swc2,
      InstructionOp::swc3,
    };

    BitSet<64> ret;
    for (const InstructionOp value : values)
      ret.set(static_cast<size_t>(value));

    return ret;
  }();

  static constexpr BitSet<64> valid_func_map = []() constexpr {
    constexpr InstructionFunct values[] = {
      InstructionFunct::sll,     InstructionFunct::srl,    InstructionFunct::sra,  InstructionFunct::sllv,
      InstructionFunct::srlv,    InstructionFunct::srav,   InstructionFunct::jr,   InstructionFunct::jalr,
      InstructionFunct::syscall, InstructionFunct::break_, InstructionFunct::mfhi, InstructionFunct::mthi,
      InstructionFunct::mflo,    InstructionFunct::mtlo,   InstructionFunct::mult, InstructionFunct::multu,
      InstructionFunct::div,     InstructionFunct::divu,   InstructionFunct::add,  InstructionFunct::addu,
      InstructionFunct::sub,     InstructionFunct::subu,   InstructionFunct::and_, InstructionFunct::or_,
      InstructionFunct::xor_,    InstructionFunct::nor,    InstructionFunct::slt,  InstructionFunct::sltu,
    };

    BitSet<64> ret;
    for (const InstructionFunct value : values)
      ret.set(static_cast<size_t>(value));

    return ret;
  }();

  if (instruction.op == InstructionOp::funct)
    return valid_func_map.test(static_cast<size_t>(instruction.r.funct.GetValue()));
  else
    return valid_op_map.test(static_cast<size_t>(instruction.op.GetValue()));
}
