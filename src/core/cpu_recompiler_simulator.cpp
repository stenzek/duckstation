// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "cpu_recompiler_simulator.h"
#include "cpu_core_private.h"
#include "cpu_recompiler.h"

#include "common/assert.h"
#include "common/log.h"

#include <array>
#include <csetjmp>
#include <cstring>
#include <limits>

#ifdef RECOMPILER_ARCH_ARM64
#include "vixl/aarch64/simulator-aarch64.h"
#endif

LOG_CHANNEL(Recompiler);

namespace CPU::RecompilerSimulator {

// Written to caller-saved registers after calls, so that code relying on them being preserved fails.
static constexpr u64 CLOBBERED_REGISTER_VALUE = UINT64_C(0xDEADBEEFDEAD0000);

// Implemented for each architecture.
static void Reset(const void* entry);
static const void* GetPC();
static void ExecuteInstruction();
static void ExecuteHostCall();

static u64 CallHostFunction(const void* func, u64 arg1, u64 arg2, u64 arg3, u64 arg4);

namespace {
struct Locals
{
  sigjmp_buf restart_env;

  // Read from the signal handler.
  const void* volatile executing_pc;
};
} // namespace

static Locals s_locals;

} // namespace CPU::RecompilerSimulator

void CPU::RecompilerSimulator::Execute(const void* entry, const void* code_start, const void* code_end)
{
  Reset(entry);

  // RestartInstruction() returns to here. The PC is only updated once an instruction completes.
  sigsetjmp(s_locals.restart_env, 1);
  s_locals.executing_pc = nullptr;

  for (;;)
  {
    const void* const pc = GetPC();
    if (pc < code_start || pc >= code_end)
    {
      ExecuteHostCall();
      continue;
    }

    s_locals.executing_pc = pc;
    ExecuteInstruction();
    s_locals.executing_pc = nullptr;
  }
}

void* CPU::RecompilerSimulator::GetExecutingPC()
{
  return const_cast<void*>(s_locals.executing_pc);
}

void CPU::RecompilerSimulator::RestartInstruction()
{
  siglongjmp(s_locals.restart_env, 1);
}

u64 CPU::RecompilerSimulator::CallHostFunction(const void* func, u64 arg1, u64 arg2, u64 arg3, u64 arg4)
{
  // Nothing called by the recompiler takes more than four arguments, and passing too many is harmless.
  const u64 ret = reinterpret_cast<u64 (*)(u64, u64, u64, u64)>(const_cast<void*>(func))(arg1, arg2, arg3, arg4);

  // The upper bits of smaller return values are undefined on x64, but the generated code can depend on them.
  if (func == reinterpret_cast<const void*>(&RecompilerThunks::ReadMemoryByte) ||
      func == reinterpret_cast<const void*>(&RecompilerThunks::ReadMemoryHalfWord) ||
      func == reinterpret_cast<const void*>(&RecompilerThunks::ReadMemoryWord))
  {
    return ret;
  }

  if (func == reinterpret_cast<const void*>(&RecompilerThunks::InterpretInstruction) ||
      func == reinterpret_cast<const void*>(&RecompilerThunks::InterpretInstructionPGXP))
  {
    return ZeroExtend64(Truncate8(ret));
  }

  // RISC-V sign extends 32-bit values, including unsigned. ARM64 ignores the upper bits.
  return SignExtend64(Truncate32(ret));
}

#ifdef RECOMPILER_ARCH_ARM64

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MARK: - ARM64
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

namespace CPU::RecompilerSimulator {
static vixl::aarch64::Simulator& GetSimulator();
} // namespace CPU::RecompilerSimulator

vixl::aarch64::Simulator& CPU::RecompilerSimulator::GetSimulator()
{
  static vixl::aarch64::Decoder decoder;
  static vixl::aarch64::Simulator simulator(&decoder);
  return simulator;
}

void CPU::RecompilerSimulator::Reset(const void* entry)
{
  GetSimulator().ResetState();
  GetSimulator().WritePc(static_cast<const vixl::aarch64::Instruction*>(entry));
}

const void* CPU::RecompilerSimulator::GetPC()
{
  return GetSimulator().ReadPc();
}

void CPU::RecompilerSimulator::ExecuteInstruction()
{
  GetSimulator().ExecuteInstruction();
}

void CPU::RecompilerSimulator::ExecuteHostCall()
{
  vixl::aarch64::Simulator& sim = GetSimulator();
  const vixl::aarch64::Instruction* const return_address =
    reinterpret_cast<const vixl::aarch64::Instruction*>(sim.ReadXRegister(30));
  const u64 ret = CallHostFunction(sim.ReadPc(), sim.ReadXRegister(0), sim.ReadXRegister(1), sim.ReadXRegister(2),
                                   sim.ReadXRegister(3));

  for (u32 i = 1; i < 18; i++)
    sim.WriteXRegister(i, CLOBBERED_REGISTER_VALUE | i);

  sim.WriteXRegister(0, ret);
  sim.WritePc(return_address);
}

#endif // RECOMPILER_ARCH_ARM64

#ifdef RECOMPILER_ARCH_RISCV64

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// MARK: - RISC-V
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Only implements the RV64IM instructions which the recompiler uses, anything else panics.

namespace CPU::RecompilerSimulator {

static constexpr u32 RV_RA = 1;
static constexpr u32 RV_SP = 2;
static constexpr u32 RV_A0 = 10;
static constexpr std::array<u8, 14> RV_CLOBBERED_REGISTERS = {
  {5, 6, 7, 11, 12, 13, 14, 15, 16, 17, 28, 29, 30, 31}}; // t0-t6, a1-a7

namespace {

struct RVInstruction
{
  u32 bits;

  ALWAYS_INLINE u32 opcode() const { return bits & 0x7F; }
  ALWAYS_INLINE u32 rd() const { return (bits >> 7) & 0x1F; }
  ALWAYS_INLINE u32 funct3() const { return (bits >> 12) & 0x07; }
  ALWAYS_INLINE u32 rs1() const { return (bits >> 15) & 0x1F; }
  ALWAYS_INLINE u32 rs2() const { return (bits >> 20) & 0x1F; }
  ALWAYS_INLINE u32 funct7() const { return bits >> 25; }

  // Immediates are all sign extended from the top bit of the instruction.
  ALWAYS_INLINE s64 imm_i() const { return static_cast<s32>(bits) >> 20; }
  ALWAYS_INLINE s64 imm_s() const { return ((static_cast<s32>(bits) >> 25) * 32) | static_cast<s32>(rd()); }
  ALWAYS_INLINE s64 imm_u() const { return static_cast<s32>(bits & 0xFFFFF000u); }
  ALWAYS_INLINE s64 imm_b() const
  {
    return static_cast<s32>((static_cast<u32>(static_cast<s32>(bits) >> 19) & 0xFFFFF000u) | ((bits << 4) & 0x800) |
                            ((bits >> 20) & 0x7E0) | ((bits >> 7) & 0x1E));
  }
  ALWAYS_INLINE s64 imm_j() const
  {
    return static_cast<s32>((static_cast<u32>(static_cast<s32>(bits) >> 11) & 0xFFF00000u) | (bits & 0xFF000) |
                            ((bits >> 9) & 0x800) | ((bits >> 20) & 0x7FE));
  }
};

struct RVState
{
  std::array<u64, 32> regs;
  u64 pc;
  alignas(16) std::array<u8, 65536> stack;
};

} // namespace

static RVState s_rv_state;

[[noreturn]] static void RVUnknownInstruction(RVInstruction inst);

static u64 RVLoad(RVInstruction inst, u64 address);
static void RVStore(RVInstruction inst, u64 address, u64 value);
static bool RVTestBranch(RVInstruction inst, u64 lhs, u64 rhs);
static u64 RVExecuteOp(RVInstruction inst, u32 funct7, u64 lhs, u64 rhs);
static u64 RVExecuteOp32(RVInstruction inst, u32 funct7, u32 lhs, u32 rhs);

} // namespace CPU::RecompilerSimulator

void CPU::RecompilerSimulator::RVUnknownInstruction(RVInstruction inst)
{
  ERROR_LOG("Unknown RISC-V instruction {:08X} at {:X}", inst.bits, s_rv_state.pc);
  Panic("Unknown RISC-V instruction");
}

u64 CPU::RecompilerSimulator::RVLoad(RVInstruction inst, u64 address)
{
  const auto read = [address]<typename T>(T value) {
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return static_cast<u64>(static_cast<s64>(value));
  };

  switch (inst.funct3())
  {
    case 0: // lb
      return read(s8{});
    case 1: // lh
      return read(s16{});
    case 2: // lw
      return read(s32{});
    case 3: // ld
      return read(s64{});
    case 4: // lbu
      return read(u8{});
    case 5: // lhu
      return read(u16{});
    case 6: // lwu
      return read(u32{});
    default:
      RVUnknownInstruction(inst);
  }
}

void CPU::RecompilerSimulator::RVStore(RVInstruction inst, u64 address, u64 value)
{
  // sb, sh, sw, sd
  if (inst.funct3() > 3)
    RVUnknownInstruction(inst);

  // Needs to be a single access, since it can fault.
  void* const ptr = reinterpret_cast<void*>(address);
  switch (inst.funct3())
  {
    case 0:
      std::memcpy(ptr, &value, sizeof(u8));
      break;
    case 1:
      std::memcpy(ptr, &value, sizeof(u16));
      break;
    case 2:
      std::memcpy(ptr, &value, sizeof(u32));
      break;
    default:
      std::memcpy(ptr, &value, sizeof(u64));
      break;
  }
}

bool CPU::RecompilerSimulator::RVTestBranch(RVInstruction inst, u64 lhs, u64 rhs)
{
  switch (inst.funct3())
  {
    case 0: // beq
      return (lhs == rhs);
    case 1: // bne
      return (lhs != rhs);
    case 4: // blt
      return (static_cast<s64>(lhs) < static_cast<s64>(rhs));
    case 5: // bge
      return (static_cast<s64>(lhs) >= static_cast<s64>(rhs));
    case 6: // bltu
      return (lhs < rhs);
    case 7: // bgeu
      return (lhs >= rhs);
    default:
      RVUnknownInstruction(inst);
  }
}

u64 CPU::RecompilerSimulator::RVExecuteOp(RVInstruction inst, u32 funct7, u64 lhs, u64 rhs)
{
  switch ((funct7 << 3) | inst.funct3())
  {
    case 0x000: // add
      return lhs + rhs;
    case 0x100: // sub
      return lhs - rhs;
    case 0x001: // sll
      return lhs << (rhs & 63);
    case 0x002: // slt
      return BoolToUInt32(static_cast<s64>(lhs) < static_cast<s64>(rhs));
    case 0x003: // sltu
      return BoolToUInt32(lhs < rhs);
    case 0x004: // xor
      return lhs ^ rhs;
    case 0x005: // srl
      return lhs >> (rhs & 63);
    case 0x105: // sra
      return static_cast<u64>(static_cast<s64>(lhs) >> (rhs & 63));
    case 0x006: // or
      return lhs | rhs;
    case 0x007: // and
      return lhs & rhs;
    case 0x008: // mul
      return lhs * rhs;
    default:
      RVUnknownInstruction(inst);
  }
}

u64 CPU::RecompilerSimulator::RVExecuteOp32(RVInstruction inst, u32 funct7, u32 lhs, u32 rhs)
{
  const s32 slhs = static_cast<s32>(lhs);
  const s32 srhs = static_cast<s32>(rhs);
  const bool overflow = (slhs == std::numeric_limits<s32>::min() && srhs == -1);

  u32 result;
  switch ((funct7 << 3) | inst.funct3())
  {
    case 0x000: // addw
      result = lhs + rhs;
      break;
    case 0x100: // subw
      result = lhs - rhs;
      break;
    case 0x001: // sllw
      result = lhs << (rhs & 31);
      break;
    case 0x005: // srlw
      result = lhs >> (rhs & 31);
      break;
    case 0x105: // sraw
      result = static_cast<u32>(slhs >> (rhs & 31));
      break;
    case 0x008: // mulw
      result = lhs * rhs;
      break;
    case 0x00C: // divw
      result = (rhs == 0) ? 0xFFFFFFFFu : (overflow ? lhs : static_cast<u32>(slhs / srhs));
      break;
    case 0x00D: // divuw
      result = (rhs == 0) ? 0xFFFFFFFFu : (lhs / rhs);
      break;
    case 0x00E: // remw
      result = (rhs == 0) ? lhs : (overflow ? 0 : static_cast<u32>(slhs % srhs));
      break;
    case 0x00F: // remuw
      result = (rhs == 0) ? lhs : (lhs % rhs);
      break;
    default:
      RVUnknownInstruction(inst);
  }

  return SignExtend64(result);
}

void CPU::RecompilerSimulator::Reset(const void* entry)
{
  s_rv_state.regs.fill(CLOBBERED_REGISTER_VALUE);
  s_rv_state.regs[0] = 0;
  s_rv_state.regs[RV_SP] = reinterpret_cast<u64>(s_rv_state.stack.data() + s_rv_state.stack.size());
  s_rv_state.pc = reinterpret_cast<u64>(entry);
}

const void* CPU::RecompilerSimulator::GetPC()
{
  return reinterpret_cast<const void*>(s_rv_state.pc);
}

void CPU::RecompilerSimulator::ExecuteInstruction()
{
  RVInstruction inst;
  std::memcpy(&inst, GetPC(), sizeof(inst));

  const u64 pc = s_rv_state.pc;
  const u64 rs1 = s_rv_state.regs[inst.rs1()];
  const u64 rs2 = s_rv_state.regs[inst.rs2()];
  const bool is_shift = (inst.funct3() == 1 || inst.funct3() == 5);
  u64 next_pc = pc + sizeof(inst);
  u32 rd = inst.rd();
  u64 result = 0;

  switch (inst.opcode())
  {
    case 0x03: // load
      result = RVLoad(inst, rs1 + inst.imm_i());
      break;

    case 0x13: // op-imm, shift amounts are 6 bits, so the lowest bit of funct7 is part of it
      result = is_shift ? RVExecuteOp(inst, inst.funct7() & 0x7E, rs1, inst.imm_i() & 63) :
                          RVExecuteOp(inst, 0, rs1, inst.imm_i());
      break;

    case 0x17: // auipc
      result = pc + inst.imm_u();
      break;

    case 0x1B: // op-imm-32
      result = RVExecuteOp32(inst, is_shift ? inst.funct7() : 0, Truncate32(rs1), static_cast<u32>(inst.imm_i()));
      break;

    case 0x23: // store
      RVStore(inst, rs1 + inst.imm_s(), rs2);
      rd = 0;
      break;

    case 0x33: // op
      result = RVExecuteOp(inst, inst.funct7(), rs1, rs2);
      break;

    case 0x37: // lui
      result = inst.imm_u();
      break;

    case 0x3B: // op-32
      result = RVExecuteOp32(inst, inst.funct7(), Truncate32(rs1), Truncate32(rs2));
      break;

    case 0x63: // branch
      if (RVTestBranch(inst, rs1, rs2))
        next_pc = pc + inst.imm_b();
      rd = 0;
      break;

    case 0x67: // jalr
      result = next_pc;
      next_pc = (rs1 + inst.imm_i()) & ~UINT64_C(1);
      break;

    case 0x6F: // jal
      result = next_pc;
      next_pc = pc + inst.imm_j();
      break;

    default:
      RVUnknownInstruction(inst);
  }

  if (rd != 0)
    s_rv_state.regs[rd] = result;
  s_rv_state.pc = next_pc;
}

void CPU::RecompilerSimulator::ExecuteHostCall()
{
  std::array<u64, 32>& regs = s_rv_state.regs;
  const u64 return_address = regs[RV_RA];
  const u64 ret = CallHostFunction(GetPC(), regs[RV_A0], regs[RV_A0 + 1], regs[RV_A0 + 2], regs[RV_A0 + 3]);

  for (const u8 reg : RV_CLOBBERED_REGISTERS)
    regs[reg] = CLOBBERED_REGISTER_VALUE | reg;

  regs[RV_A0] = ret;
  s_rv_state.pc = return_address;
}

#endif // RECOMPILER_ARCH_RISCV64
