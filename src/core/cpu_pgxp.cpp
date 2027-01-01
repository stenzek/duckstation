// SPDX-FileCopyrightText: 2016 iCatButler, 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0
//
// This file has been completely rewritten over the years compared to the original PCSXR-PGXP release.
// No original code remains. The original copyright notice is included above for historical purposes.
//

#include "cpu_pgxp.h"
#include "bus.h"
#include "cpu_core.h"
#include "cpu_core_private.h"
#include "cpu_disasm.h"
#include "gpu_helpers.h"
#include "settings.h"
#include "system.h"

#include "util/gpu_device.h"
#include "util/state_wrapper.h"

#include "common/assert.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/gsvector.h"
#include "common/log.h"

#include <climits>
#include <cmath>

LOG_CHANNEL(CPU);

// #define ENABLE_PGXP_TRACING 1
// #define ENABLE_PGXP_LOOKUP_MARKERS 1 // needs GPU/UseThread to be disabled

// TODO: Don't update flags on Validate(), instead return it.

namespace CPU::PGXP {

enum : u32
{
  VERTEX_CACHE_WIDTH = 2048,
  VERTEX_CACHE_HEIGHT = 2048,
  VERTEX_CACHE_SIZE = VERTEX_CACHE_WIDTH * VERTEX_CACHE_HEIGHT,
  PGXP_SCRATCH_VALUE_COUNT = (CPU::SCRATCHPAD_SIZE / 4u),
  PGXP_MEM_RAM_OFFSET = PGXP_SCRATCH_VALUE_COUNT,
  GPU_COORDINATE_MASK = 0x7FF, // The GPU ignores the upper 5 bits of vertex coordinates.
};

#define LOWORD_U16(val) (static_cast<u16>(val))
#define HIWORD_U16(val) (static_cast<u16>(static_cast<u32>(val) >> 16))
#define LOWORD_S16(val) (static_cast<s16>(static_cast<u16>(val)))
#define HIWORD_S16(val) (static_cast<s16>(static_cast<u16>(static_cast<u32>(val) >> 16)))
#define SET_LOWORD(val, loword) ((static_cast<u32>(val) & 0xFFFF0000u) | static_cast<u32>(static_cast<u16>(loword)))
#define SET_HIWORD(val, hiword) ((static_cast<u32>(val) & 0x0000FFFFu) | (static_cast<u32>(hiword) << 16))

#define PGXP_GTE_REGISTER(field) g_state.pgxp_gte[offsetof(GTE::Regs, field) / sizeof(u32)]

static size_t GetMemoryValueCount();

static double f16Sign(double val);
static double f16Unsign(double val);
static double f16Overflow(double val);

static void CacheVertex(u32 value, const PGXPValue& vertex);
static PGXPValue* GetCachedVertex(u32 value);

static float TruncateVertexPosition(float p);
static bool IsWithinTolerance(float precise_x, float precise_y, int int_x, int int_y);

static PGXPValue& GetRdValue(Instruction instr);
static PGXPValue& GetRtValue(Instruction instr);
static PGXPValue& ValidateAndGetRtValue(Instruction instr, u32 rtVal);
static PGXPValue& ValidateAndGetRsValue(Instruction instr, u32 rsVal);
static void SetRtValue(Instruction instr, const PGXPValue& val);
static void SetRtValue(Instruction instr, const PGXPValue& val, u32 rtVal);
static void PushScreenXYFIFO();

static PGXPValue* GetPtr(u32 addr);
static const PGXPValue& ValidateAndLoadMem(u32 addr, u32 value);
static void ValidateAndLoadMem16(PGXPValue& dest, u32 addr, u32 value, bool sign);

static void CPU_MTC2(u32 reg, const PGXPValue& value, u32 val);
template<InstructionFunct funct>
static void CPU_BITWISE(Instruction instr, u32 rdVal, u32 rsVal, u32 rtVal);
static void CPU_SLL(Instruction instr, u32 rtVal, u32 sh);
static void CPU_SRx(Instruction instr, u32 rtVal, u32 sh, bool sign, bool is_variable);

static void WriteMem(u32 addr, const PGXPValue& value);
static void WriteMem16(u32 addr, const PGXPValue& value);

static void CopyZIfMissing(PGXPValue& dst, const PGXPValue& src);
static bool IsExactZero(const PGXPValue& val, u32 psxval);
static bool IsNativeValue(const PGXPValue& val, u32 psxval);
static void SetNativeValue(PGXPValue& dst, u32 psxval, u32 flags);
static void SelectZ(float& dst_z, u32& dst_flags, const PGXPValue& src1, const PGXPValue& src2);

#ifdef ENABLE_PGXP_TRACING
static void LogVertex(u32 addr, u32 value, int x, int y, const PGXPValue* used_vert);
static void LogInstruction(u32 pc, Instruction instr);
static void LogValue(const char* name, u32 rval, const PGXPValue* val);
static void LogValueStr(SmallStringBase& str, const char* name, u32 rval, const PGXPValue* val);

#define LOG_VERTEX(used_vert)                                                                                          \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log)                                                                                                        \
      break;                                                                                                           \
    LogVertex(addr, value, x - xOffs, y - yOffs, used_vert);                                                           \
  } while (0)
#define LOG_VALUES_NV()                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log_values)                                                                                                 \
      break;                                                                                                           \
    LogInstruction(CPU::g_state.current_instruction_pc, instr);                                                        \
  } while (0)
#define LOG_VALUES_1(name, rval, val)                                                                                  \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log_values)                                                                                                 \
      break;                                                                                                           \
    LogInstruction(CPU::g_state.current_instruction_pc, instr);                                                        \
    LogValue(name, rval, val);                                                                                         \
  } while (0)
#define LOG_VALUES_C1(rnum, rval)                                                                                      \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log_values)                                                                                                 \
      break;                                                                                                           \
    LogInstruction(CPU::g_state.current_instruction_pc, instr);                                                        \
    LogValue(CPU::GetRegName(static_cast<CPU::Reg>(rnum)), rval, &g_state.pgxp_gpr[static_cast<u32>(rnum)]);           \
  } while (0)
#define LOG_VALUES_C2(r1num, r1val, r2num, r2val)                                                                      \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log_values)                                                                                                 \
      break;                                                                                                           \
    LogInstruction(CPU::g_state.current_instruction_pc, instr);                                                        \
    LogValue(CPU::GetRegName(static_cast<CPU::Reg>(r1num)), r1val, &g_state.pgxp_gpr[static_cast<u32>(r1num)]);        \
    LogValue(CPU::GetRegName(static_cast<CPU::Reg>(r2num)), r2val, &g_state.pgxp_gpr[static_cast<u32>(r2num)]);        \
  } while (0)
#define LOG_VALUES_LOAD(addr, val)                                                                                     \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log_values)                                                                                                 \
      break;                                                                                                           \
    LogInstruction(CPU::g_state.current_instruction_pc, instr);                                                        \
    LogValue(TinyString::from_format("MEM[{:08X}]", addr).c_str(), val, GetPtr(addr));                                 \
  } while (0)
#define LOG_VALUES_STORE(rnum, rval, addr)                                                                             \
  do                                                                                                                   \
  {                                                                                                                    \
    if (!s_log_values)                                                                                                 \
      break;                                                                                                           \
    LOG_VALUES_C1(rnum, rval);                                                                                         \
    std::fprintf(s_log, " addr=%08X", addr);                                                                           \
  } while (0)
#else
#define LOG_VERTEX(used_vert) (void)0
#define LOG_VALUES_NV() (void)0
#define LOG_VALUES_1(name, rval, val) (void)0
#define LOG_VALUES_C1(rnum, rval) (void)0
#define LOG_VALUES_C2(r1num, r1val, r2num, r2val) (void)0
#define LOG_VALUES_LOAD(addr, val) (void)0
#define LOG_VALUES_STORE(rnum, rval, addr) (void)0
#endif

static constexpr const PGXPValue INVALID_VALUE = {};

static PGXPValue* s_mem = nullptr;
static PGXPValue* s_vertex_cache = nullptr;

#ifdef ENABLE_PGXP_TRACING
static std::FILE* s_log = nullptr;
static bool s_log_values = false;
#endif
} // namespace CPU::PGXP

size_t CPU::PGXP::GetMemoryValueCount()
{
  return (PGXP_SCRATCH_VALUE_COUNT + (g_bus.ram_size / 4u));
}

void CPU::PGXP::Initialize()
{
  // Just in case due to memory layout...
  static_assert(&PGXP_GTE_REGISTER(SXY0) == &g_state.pgxp_gte[12]);
  static_assert(&PGXP_GTE_REGISTER(SXY1) == &g_state.pgxp_gte[13]);
  static_assert(&PGXP_GTE_REGISTER(SXY2) == &g_state.pgxp_gte[14]);
  static_assert(&PGXP_GTE_REGISTER(SXYP) == &g_state.pgxp_gte[15]);

  std::memset(g_state.pgxp_gpr, 0, sizeof(g_state.pgxp_gpr));
  std::memset(g_state.pgxp_cop0, 0, sizeof(g_state.pgxp_cop0));
  std::memset(g_state.pgxp_gte, 0, sizeof(g_state.pgxp_gte));

  // $zero is exactly zero, writes to it don't call PGXP. It has no depth.
  g_state.pgxp_gpr[0].flags = VALID_XY;

  if (!s_mem)
  {
    s_mem = static_cast<PGXPValue*>(std::calloc(GetMemoryValueCount(), sizeof(PGXPValue)));
    if (!s_mem)
      Panic("Failed to allocate PGXP memory");
  }

  if (g_settings.gpu_pgxp_vertex_cache && !s_vertex_cache)
  {
    s_vertex_cache = static_cast<PGXPValue*>(std::calloc(VERTEX_CACHE_SIZE, sizeof(PGXPValue)));
    if (!s_vertex_cache)
    {
      ERROR_LOG("Failed to allocate memory for vertex cache, disabling.");
      g_settings.gpu_pgxp_vertex_cache = false;
    }
  }

  if (s_vertex_cache)
    std::memset(s_vertex_cache, 0, sizeof(PGXPValue) * VERTEX_CACHE_SIZE);
}

void CPU::PGXP::Reset()
{
  std::memset(g_state.pgxp_gpr, 0, sizeof(g_state.pgxp_gpr));
  std::memset(g_state.pgxp_cop0, 0, sizeof(g_state.pgxp_cop0));
  std::memset(g_state.pgxp_gte, 0, sizeof(g_state.pgxp_gte));

  // $zero is exactly zero, writes to it don't call PGXP. It has no depth.
  g_state.pgxp_gpr[0].flags = VALID_XY;

  if (s_mem)
    std::memset(s_mem, 0, sizeof(PGXPValue) * GetMemoryValueCount());

  if (g_settings.gpu_pgxp_vertex_cache && s_vertex_cache)
    std::memset(s_vertex_cache, 0, sizeof(PGXPValue) * VERTEX_CACHE_SIZE);
}

void CPU::PGXP::Shutdown()
{
  if (s_vertex_cache)
  {
    std::free(s_vertex_cache);
    s_vertex_cache = nullptr;
  }
  if (s_mem)
  {
    std::free(s_mem);
    s_mem = nullptr;
  }

  std::memset(g_state.pgxp_gte, 0, sizeof(g_state.pgxp_gte));
  std::memset(g_state.pgxp_gpr, 0, sizeof(g_state.pgxp_gpr));
  std::memset(g_state.pgxp_cop0, 0, sizeof(g_state.pgxp_cop0));
}

bool CPU::PGXP::ShouldSavePGXPState(bool is_rollback)
{
  // Only save PGXP state for runahead, not rewind.
  // The performance impact is too great, and the glitches are much less noticeable with rewind.
  return (g_settings.gpu_pgxp_enable && is_rollback);
}

size_t CPU::PGXP::GetStateSize(CPURAMSize ram_size)
{
  static constexpr size_t base_size = sizeof(g_state.pgxp_gpr) + sizeof(g_state.pgxp_cop0) + sizeof(g_state.pgxp_gte);
  const size_t ram_bytes = Settings::GetCPURAMSizeBytes(ram_size);
  const size_t mem_size = sizeof(PGXPValue) * (PGXP_SCRATCH_VALUE_COUNT + (ram_bytes / 4));
  const size_t vertex_cache_size = sizeof(PGXPValue) * VERTEX_CACHE_SIZE;
  return base_size + mem_size + (g_settings.gpu_pgxp_vertex_cache ? vertex_cache_size : 0);
}

void CPU::PGXP::DoState(StateWrapper& sw)
{
  sw.DoBytes(g_state.pgxp_gpr, sizeof(g_state.pgxp_gpr) + sizeof(g_state.pgxp_cop0) + sizeof(g_state.pgxp_gte));
  sw.DoBytes(s_mem, sizeof(PGXPValue) * GetMemoryValueCount());

  if (s_vertex_cache)
    sw.DoBytes(s_vertex_cache, sizeof(PGXPValue) * VERTEX_CACHE_SIZE);
}

ALWAYS_INLINE_RELEASE double CPU::PGXP::f16Sign(double val)
{
  const s32 s = static_cast<s32>(static_cast<s64>(val * (USHRT_MAX + 1)));
  return static_cast<double>(s) / static_cast<double>(USHRT_MAX + 1);
}

ALWAYS_INLINE_RELEASE double CPU::PGXP::f16Unsign(double val)
{
  return (val >= 0) ? val : (val + (USHRT_MAX + 1));
}

ALWAYS_INLINE_RELEASE double CPU::PGXP::f16Overflow(double val)
{
  return std::floor(val / static_cast<double>(USHRT_MAX + 1));
}

ALWAYS_INLINE CPU::PGXPValue& CPU::PGXP::GetRdValue(Instruction instr)
{
  return g_state.pgxp_gpr[static_cast<u8>(instr.r.rd.GetValue())];
}

ALWAYS_INLINE CPU::PGXPValue& CPU::PGXP::GetRtValue(Instruction instr)
{
  return g_state.pgxp_gpr[static_cast<u8>(instr.r.rt.GetValue())];
}

ALWAYS_INLINE CPU::PGXPValue& CPU::PGXP::ValidateAndGetRtValue(Instruction instr, u32 rtVal)
{
  PGXPValue& ret = g_state.pgxp_gpr[static_cast<u8>(instr.r.rt.GetValue())];
  ret.Validate(rtVal);
  return ret;
}

ALWAYS_INLINE CPU::PGXPValue& CPU::PGXP::ValidateAndGetRsValue(Instruction instr, u32 rsVal)
{
  PGXPValue& ret = g_state.pgxp_gpr[static_cast<u8>(instr.r.rs.GetValue())];
  ret.Validate(rsVal);
  return ret;
}

ALWAYS_INLINE void CPU::PGXP::SetRtValue(Instruction instr, const PGXPValue& val)
{
  g_state.pgxp_gpr[static_cast<u8>(instr.r.rt.GetValue())] = val;
}

ALWAYS_INLINE void CPU::PGXP::SetRtValue(Instruction instr, const PGXPValue& val, u32 rtVal)
{
  PGXPValue& prtVal = g_state.pgxp_gpr[static_cast<u8>(instr.r.rt.GetValue())];
  prtVal = val;
  prtVal.value = rtVal;
}

ALWAYS_INLINE void CPU::PGXP::PushScreenXYFIFO()
{
  PGXP_GTE_REGISTER(SXY0) = PGXP_GTE_REGISTER(SXY1); // SXY0 = SXY1
  PGXP_GTE_REGISTER(SXY1) = PGXP_GTE_REGISTER(SXY2); // SXY1 = SXY2
  PGXP_GTE_REGISTER(SXY2) = PGXP_GTE_REGISTER(SXYP); // SXY2 = SXYP
}

ALWAYS_INLINE_RELEASE CPU::PGXPValue* CPU::PGXP::GetPtr(u32 addr)
{
#if 0
  if ((addr & CPU::PHYSICAL_MEMORY_ADDRESS_MASK) >= 0x0017A2B4 &&
      (addr & CPU::PHYSICAL_MEMORY_ADDRESS_MASK) <= 0x0017A2B4)
    __debugbreak();
#endif

  if ((addr & SCRATCHPAD_ADDR_MASK) == SCRATCHPAD_ADDR)
    return &s_mem[((addr & SCRATCHPAD_OFFSET_MASK) >> 2)];

  // Don't worry about >512MB here for performance reasons.
  const u32 paddr = (addr & KSEG_MASK);
  if (paddr < g_bus.ram_mapped_size)
    return &s_mem[PGXP_MEM_RAM_OFFSET + ((paddr & g_bus.ram_mask) >> 2)];
  else
    return nullptr;
}

ALWAYS_INLINE_RELEASE const CPU::PGXPValue& CPU::PGXP::ValidateAndLoadMem(u32 addr, u32 value)
{
  PGXPValue* pMem = GetPtr(addr);
  if (!pMem) [[unlikely]]
    return INVALID_VALUE;

  pMem->Validate(value);
  return *pMem;
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::ValidateAndLoadMem16(PGXPValue& dest, u32 addr, u32 value, bool sign)
{
  PGXPValue* pMem = GetPtr(addr);
  if (!pMem) [[unlikely]]
  {
    dest = INVALID_VALUE;
    return;
  }

  // determine if high or low word
  const bool hiword = ((addr & 2) != 0);

  // only validate the component we're interested in
  pMem->flags = hiword ?
                  ((Truncate16(pMem->value >> 16) == Truncate16(value)) ? pMem->flags : (pMem->flags & ~VALID_Y)) :
                  ((Truncate16(pMem->value) == Truncate16(value)) ? pMem->flags : (pMem->flags & ~VALID_X));

  // copy whole value
  dest = *pMem;

  // if high word then shift
  if (hiword)
  {
    dest.x = dest.y;
    dest.flags = (dest.flags & ~VALID_X) | ((dest.flags & VALID_Y) >> 1);
  }

  // only set y as valid if x is also valid.. don't want to make fake values
  if (dest.flags & VALID_X)
  {
    dest.y = (dest.x < 0) ? -1.0f * sign : 0.0f;
    dest.flags |= VALID_Y;
  }
  else
  {
    dest.y = 0.0f;
    dest.flags &= ~VALID_Y;
  }

  dest.value = value;
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::WriteMem(u32 addr, const PGXPValue& value)
{
  PGXPValue* pMem = GetPtr(addr);
  if (!pMem) [[unlikely]]
    return;

  *pMem = value;
  pMem->flags =
    (value.flags & ~(VALID_LOWZ | VALID_HIGHZ)) | ((value.flags & VALID_Z) ? (VALID_LOWZ | VALID_HIGHZ) : 0);
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::WriteMem16(u32 addr, const PGXPValue& value)
{
  PGXPValue* dest = GetPtr(addr);
  if (!dest) [[unlikely]]
    return;

  // determine if high or low word
  const bool hiword = ((addr & 2) != 0);
  if (hiword)
  {
    dest->y = value.x;
    dest->flags = (dest->flags & ~VALID_Y) | ((value.flags & VALID_X) << 1);
    dest->value = (dest->value & UINT32_C(0x0000FFFF)) | (value.value << 16);
  }
  else
  {
    dest->x = value.x;
    dest->flags = (dest->flags & ~VALID_X) | (value.flags & VALID_X);
    dest->value = (dest->value & UINT32_C(0xFFFF0000)) | (value.value & UINT32_C(0x0000FFFF));
  }

  // overwrite z/w if valid
  // TODO: Check modified
  if (value.flags & VALID_Z)
  {
    dest->z = value.z;
    dest->flags |= VALID_Z | (hiword ? VALID_HIGHZ : VALID_LOWZ);
  }
  else
  {
    dest->flags &= hiword ? ~VALID_HIGHZ : ~VALID_LOWZ;
    if (dest->flags & VALID_Z && !(dest->flags & (VALID_HIGHZ | VALID_LOWZ)))
      dest->flags &= ~VALID_Z;
  }
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::CopyZIfMissing(PGXPValue& dst, const PGXPValue& src)
{
  dst.z = (dst.flags & VALID_Z) ? dst.z : src.z;
  dst.flags |= (src.flags & VALID_Z);
}

ALWAYS_INLINE_RELEASE bool CPU::PGXP::IsExactZero(const PGXPValue& val, u32 psxval)
{
  // Known to be zero without fractions or depth, e.g. $zero or a copy of it, so it has no precision to give.
  return (psxval == 0 && (val.flags & (VALID_XY | VALID_Z)) == VALID_XY && val.x == 0.0f && val.y == 0.0f);
}

ALWAYS_INLINE_RELEASE bool CPU::PGXP::IsNativeValue(const PGXPValue& val, u32 psxval)
{
  // Nothing more precise than the native value, e.g. pointers and counters, so arithmetic can use the native result.
  if (val.flags & VALID_Z)
    return false;

  // The bits of the mask are the same as VALID_X/VALID_Y. Halves which aren't valid use the native value.
  const GSVector2 native = GSVector2(GSVector2i::set32(static_cast<s32>(psxval)).s16to32());
  const u32 equal = static_cast<u32>((GSVector2::load<false>(&val.x) == native).mask());
  return ((val.flags & VALID_XY & ~equal) == 0);
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::SetNativeValue(PGXPValue& dst, u32 psxval, u32 flags)
{
  dst.x = static_cast<float>(LOWORD_S16(psxval));
  dst.y = static_cast<float>(HIWORD_S16(psxval));
  dst.z = 0.0f;
  dst.value = psxval;
  dst.flags = flags;
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::SelectZ(float& dst_z, u32& dst_flags, const PGXPValue& src1,
                                              const PGXPValue& src2)
{
  // Prefer src2 if src1 is missing Z, or is potentially an imprecise value, when src2 is precise.
  dst_z = (!(src1.flags & VALID_Z) ||
           (src1.flags & VALID_TAINTED_Z && (src2.flags & (VALID_Z | VALID_TAINTED_Z)) == VALID_Z)) ?
            src2.z :
            src1.z;
  dst_flags |= ((src1.flags | src2.flags) & VALID_Z);
}

bool CPU::PGXP::StartTrace(const char* path, bool trace_values, Error* error)
{
#ifdef ENABLE_PGXP_TRACING
  StopTrace();

  // The recompiler doesn't update the address of the current instruction.
  if (trace_values && g_settings.cpu_execution_mode == CPUExecutionMode::Recompiler)
  {
    Error::SetStringView(error, "Tracing PGXP values requires one of the interpreters.");
    return false;
  }

  s_log = FileSystem::OpenCFile(path, "wb", error);
  if (!s_log)
    return false;

  // Needed to tell which addresses are mirrors.
  std::fprintf(s_log, "RAM %08X", g_bus.ram_size);
  s_log_values = trace_values;
  return true;
#else
  Error::SetStringView(error, "Not built with ENABLE_PGXP_TRACING.");
  return false;
#endif
}

void CPU::PGXP::StopTrace()
{
#ifdef ENABLE_PGXP_TRACING
  if (!s_log)
    return;

  std::fputc('\n', s_log);
  std::fclose(s_log);
  s_log = nullptr;
  s_log_values = false;
#endif
}

#ifdef ENABLE_PGXP_TRACING
void CPU::PGXP::LogVertex(u32 addr, u32 value, int x, int y, const PGXPValue* used_vert)
{
  const PGXPValue* const mem_vert = GetPtr(addr);
  const PGXPValue& vert = used_vert ? *used_vert : (mem_vert ? *mem_vert : INVALID_VALUE);

  const char* status;
  if (used_vert && used_vert != mem_vert)
    status = "CACHE";
  else if (used_vert && !(vert.flags & VALID_Z))
    status = "NOZ";
  else if (used_vert)
    status = (vert.flags & VALID_TAINTED_Z) ? "TAINT" : "OK";
  else if (!mem_vert)
    status = "NOPTR";
  else if (vert.value != value)
    status = "STALE";
  else if ((vert.flags & VALID_XY) != VALID_XY)
    status = "INVALID";
  else
    status = "TOLERANCE";

  std::fprintf(s_log, "\nVTX %08X %08X %d %d %s %.4f %.4f %.2f F%u", addr, value, x, y, status, vert.x, vert.y, vert.z,
               System::GetFrameNumber());
}

void CPU::PGXP::LogInstruction(u32 pc, Instruction instr)
{
  SmallString str;
  DisassembleInstruction(&str, pc, instr.bits);
  std::fprintf(s_log, "\n%08X %08X %-20s", pc, instr.bits, str.c_str());
}

void CPU::PGXP::LogValue(const char* name, u32 rval, const PGXPValue* val)
{
  SmallString str;
  LogValueStr(str, name, rval, val);
  std::fprintf(s_log, " %s", str.c_str());
}

void CPU::PGXP::LogValueStr(SmallStringBase& str, const char* name, u32 rval, const PGXPValue* val)
{
  str.append_format("{}=[{:08X}", name, rval);
  if (!val)
  {
    str.append(", NULL]");
  }
  else
  {
    if (val->value != rval)
      str.append_format(", PGXP{:08X}", val->value);

    str.append_format(", {{{},{},{}}}", val->x, val->y, val->z);

    if (val->flags & VALID_ALL)
    {
      str.append(", valid=");
      if (val->flags & VALID_X)
        str.append('X');
      if (val->flags & VALID_Y)
        str.append('Y');
      if (val->flags & VALID_Z)
        str.append('Z');
    }

    // if (val->flags & VALID_TAINTED_Z)
    // str.append(", tainted");

    str.append(']');
  }
}

#endif

void CPU::PGXP::GTE_RTPS(float x, float y, float z, u32 value)
{
  PGXPValue& SXYP = PGXP_GTE_REGISTER(SXYP);
  SXYP.x = x;
  SXYP.y = y;
  SXYP.z = z;
  SXYP.value = value;
  SXYP.flags = VALID_ALL;
  PushScreenXYFIFO();

#ifdef ENABLE_PGXP_TRACING
  if (s_log_values)
  {
    LogInstruction(g_state.current_instruction_pc, g_state.current_instruction);
    const GTE::Regs& regs = g_state.gte_regs;
    std::fprintf(s_log,
                 " V0=(%d,%d,%d) V1=(%d,%d,%d) V2=(%d,%d,%d)"
                 " RT=[%d,%d,%d;%d,%d,%d;%d,%d,%d] TR=(%d,%d,%d) H=%u SZ3=%u",
                 regs.V0[0], regs.V0[1], regs.V0[2], regs.V1[0], regs.V1[1], regs.V1[2], regs.V2[0], regs.V2[1],
                 regs.V2[2], regs.RT[0][0], regs.RT[0][1], regs.RT[0][2], regs.RT[1][0], regs.RT[1][1], regs.RT[1][2],
                 regs.RT[2][0], regs.RT[2][1], regs.RT[2][2], regs.TR[0], regs.TR[1], regs.TR[2], regs.H, regs.SZ3);
    LogValue("sxy2", value, &SXYP);
  }
#endif

  if (g_settings.gpu_pgxp_vertex_cache)
    CacheVertex(value, SXYP);
}

bool CPU::PGXP::GTE_HasPreciseVertices(u32 sxy0, u32 sxy1, u32 sxy2)
{
  PGXPValue& SXY0 = PGXP_GTE_REGISTER(SXY0);
  SXY0.Validate(sxy0);
  PGXPValue& SXY1 = PGXP_GTE_REGISTER(SXY1);
  SXY1.Validate(sxy1);
  PGXPValue& SXY2 = PGXP_GTE_REGISTER(SXY2);
  SXY2.Validate(sxy2);

  // Don't use accurate clipping for game-constructed values, which don't have a valid Z.
  return (((SXY0.flags & SXY1.flags & SXY2.flags & VALID_XYZ) == VALID_XYZ));
}

float CPU::PGXP::GTE_NCLIP()
{
  const PGXPValue& SXY0 = PGXP_GTE_REGISTER(SXY0);
  const PGXPValue& SXY1 = PGXP_GTE_REGISTER(SXY1);
  const PGXPValue& SXY2 = PGXP_GTE_REGISTER(SXY2);
  float nclip = ((SXY0.x * SXY1.y) + (SXY1.x * SXY2.y) + (SXY2.x * SXY0.y) - (SXY0.x * SXY2.y) - (SXY1.x * SXY0.y) -
                 (SXY2.x * SXY1.y));

  // ensure fractional values are not incorrectly rounded to 0
  const float nclip_abs = std::abs(nclip);
  if (0.1f < nclip_abs && nclip_abs < 1.0f)
    nclip += (nclip < 0.0f ? -1.0f : 1.0f);

  return nclip;
}

void CPU::PGXP::GTE_MVMVA(u32 inst_bits, const u32 old_ir[3])
{
  // [MAC1,MAC2,MAC3] = (Tx*1000h + Mx1*Vx + Mx2*Vy + Mx3*Vz) SAR (sf*12), [IR1,IR2,IR3] = [MAC1,MAC2,MAC3]
  static constexpr u32 V0 = offsetof(GTE::Regs, V0) / sizeof(u32);
  static constexpr u32 IR1 = offsetof(GTE::Regs, IR1) / sizeof(u32);
  static constexpr u32 MAC1 = offsetof(GTE::Regs, MAC1) / sizeof(u32);
  static constexpr u32 BK = offsetof(GTE::Regs, BK) / sizeof(u32);
  static constexpr u32 LLM = offsetof(GTE::Regs, LLM) / sizeof(u32);
  static constexpr u32 LCM = offsetof(GTE::Regs, LCM) / sizeof(u32);

  const GTE::Instruction inst{inst_bits};
  const GTE::Regs& regs = g_state.gte_regs;
  const u32 matrix = (inst.mvmva_multiply_matrix == 1) ? LLM : LCM;
  DebugAssert(TracksMVMVAMatrix(inst.mvmva_multiply_matrix));
  const u32 vector = inst.mvmva_multiply_vector;
  const u32 translation = inst.mvmva_translation_vector;

  // Packed halves can have different validity, so each component is read separately.
  static constexpr auto get_component = [](u32 index, bool high, u32 native, bool* precise) -> double {
    PGXPValue& val = g_state.pgxp_gte[index];
    val.Validate(native);

    const double native_component = high ? HIWORD_S16(native) : LOWORD_S16(native);
    if (!(val.flags & (high ? VALID_Y : VALID_X)))
      return native_component;

    // CPU arithmetic may leave the precise half in the other signed representation.
    double result = high ? val.y : val.x;
    if (result - native_component > 32768.0)
      result -= 65536.0;
    else if (result - native_component < -32768.0)
      result += 65536.0;

    *precise = true;
    return result;
  };

  // IR is also an output, so read all three inputs before writing any results.
  double v[3];
  s16 native_v[3];
  bool v_precise[3] = {};
  for (u32 i = 0; i < 3; i++)
  {
    const u32 index = (vector == 3) ? (IR1 + i) : (V0 + vector * 2 + i / 2);
    const u32 native = (vector == 3) ? old_ir[i] : regs.r32[index];
    const bool high = (vector != 3 && i == 1);
    native_v[i] = high ? HIWORD_S16(native) : LOWORD_S16(native);
    v[i] = get_component(index, high, native, &v_precise[i]);
  }

  const double scale = static_cast<double>(1u << inst.GetShift());
  for (u32 row = 0; row < 3; row++)
  {
    PGXPValue& mac = g_state.pgxp_gte[MAC1 + row];
    PGXPValue& ir = g_state.pgxp_gte[IR1 + row];
    mac = {};
    ir = {};
    mac.value = regs.r32[MAC1 + row];
    ir.value = regs.r32[IR1 + row];

    // MAC overflow needs hardware-specific wrapping, so fall back. The old precise values are already cleared, so they
    // can't come back if the native result happens to match them.
    if (regs.FLAG.bits & ((1u << (30 - row)) | (1u << (27 - row))))
      continue;

    double result = 0.0;
    s64 native_result = 0;
    bool precise = false;
    u8 z_halves[5] = {};
    if (translation < 2)
    {
      const s32 native = (translation == 0) ? regs.TR[row] : regs.BK[row];
      native_result = static_cast<s64>(native) * 4096;
      result = static_cast<double>(native);
      if (translation == 1)
      {
        PGXPValue& val = g_state.pgxp_gte[BK + row];
        val.Validate(static_cast<u32>(native));

        const double precise_t = f16Unsign(val.x) + static_cast<double>(val.y) * 65536.0;
        if ((val.flags & VALID_XY) == VALID_XY)
        {
          result = precise_t;
          precise = true;
        }
      }
      result *= 4096.0;
    }

    // With FC selected, the translation and first column only affect the flags, not MAC/IR.
    for (u32 col = (translation == 2) ? 1 : 0; col < 3; col++)
    {
      const u32 offset = row * 3 + col;
      const u32 index = matrix + offset / 2;
      const bool high = (offset & 1) != 0;
      const s16 native_m = high ? HIWORD_S16(regs.r32[index]) : LOWORD_S16(regs.r32[index]);
      bool m_precise = false;
      const double m = get_component(index, high, regs.r32[index], &m_precise);
      result += m * v[col];
      native_result += static_cast<s64>(native_m) * native_v[col];
      precise |= (m_precise && v[col] != 0.0) || (v_precise[col] && m != 0.0);

      // Track which halves of the precise matrix words contribute, see below.
      if (m_precise && v[col] != 0.0)
        z_halves[offset / 2] |= high ? 2 : 1;
    }
    result /= scale;
    native_result >>= inst.GetShift();

    // MAC is only 32 bits, the native result wraps.
    if (!precise || native_result < INT_MIN || native_result > INT_MAX || result < static_cast<double>(INT_MIN) ||
        result > static_cast<double>(INT_MAX))
    {
      continue;
    }

    const double hi = std::floor(result / 65536.0);
    mac.x = static_cast<float>(f16Sign(result - hi * 65536.0));
    mac.y = static_cast<float>(hi);
    mac.flags = VALID_XY | VALID_TAINTED_Z;

    // Games that put screen coordinates in the light/colour matrix weight them to interpolate, e.g. Ape Escape's
    // subdivision computes (s0*z0 + s1*z1) / (z0+z1) for the projected midpoint. Its depth is the average depth of the
    // coordinates, which packing them in pairs already gives per matrix word, see CPU_BITWISE(). The word only has one
    // depth for both halves, so it only applies when both are weighted, not when one is selected. This is approximate:
    // the depth of a point interpolated with weights w is sum(w) / sum(w/z), which is only the average when the weights
    // are proportional to the depths (as in Ape Escape), e.g. weights (3,1) on depths (100,300) give 120, not 200.
    float z_sum = 0.0f;
    u32 z_count = 0;
    bool z_valid = true;
    for (u32 word = 0; word < std::size(z_halves); word++)
    {
      if (z_halves[word] == 0)
        continue;

      const PGXPValue& val = g_state.pgxp_gte[matrix + word];
      z_valid &= (z_halves[word] == 3 && (val.flags & VALID_Z));
      z_sum += val.z;
      z_count++;
    }

    if (z_valid && z_count > 0)
    {
      mac.z = z_sum / static_cast<float>(z_count);
      mac.flags |= VALID_Z;
    }

    // IR saturates to the same range as native, which makes a saturated IR exactly the native value.
    const double ir_result = std::clamp(result, inst.lm ? 0.0 : -32768.0, 32767.0);
    const double ir_hi = std::floor(ir_result / 65536.0);
    ir.x = static_cast<float>(f16Sign(ir_result - ir_hi * 65536.0));
    ir.y = static_cast<float>(ir_hi);
    ir.z = mac.z;
    ir.flags = mac.flags;
  }
}

void CPU::PGXP::GTE_GPF_GPL(const u32 old_ir[3], const u32* old_mac, u8 shift)
{
  // [MAC1,MAC2,MAC3] = (([IR1,IR2,IR3] * IR0) + [MAC1,MAC2,MAC3]) SAR (sf*12), [IR1,IR2,IR3] = [MAC1,MAC2,MAC3]
  // IR0 is a blend weight, so the native value is used, only the vector is interpolated precisely. MAC holds a
  // 32-bit value, so it is split into halves the same way as the CPU arithmetic does.
  const double ir0 = static_cast<double>(g_state.gte_regs.IR0);
  const double scale = static_cast<double>(1u << shift);
  for (u32 i = 0; i < 3; i++)
  {
    PGXPValue& ir = g_state.pgxp_gte[9 + i];
    PGXPValue& mac = g_state.pgxp_gte[25 + i];
    const u32 ir_val = g_state.gte_regs.dr32[9 + i];
    const u32 mac_val = g_state.gte_regs.dr32[25 + i];

    ir.Validate(old_ir[i]);

    // A previous GPF can leave the precise IR wrapped past the 16-bit sign boundary, use the representation closest
    // to the native value so the sign doesn't flip.
    double ir_x = static_cast<double>(ir.GetValidX(old_ir[i]));
    const double native_ir = static_cast<double>(static_cast<s16>(old_ir[i]));
    if (ir_x - native_ir > 32768.0)
      ir_x -= static_cast<double>(USHRT_MAX + 1);
    else if (ir_x - native_ir < -32768.0)
      ir_x += static_cast<double>(USHRT_MAX + 1);

    double value = ir_x * ir0;
    PGXPValue result = ir;
    bool precise = (ir.flags & VALID_X) != 0;
    if (old_mac)
    {
      mac.Validate(old_mac[i]);
      const bool mac_precise = ((mac.flags & VALID_XY) == VALID_XY);
      value += (mac_precise ? (f16Unsign(mac.x) + static_cast<double>(mac.y) * (USHRT_MAX + 1)) :
                              static_cast<double>(static_cast<s32>(old_mac[i]))) *
               scale;
      CopyZIfMissing(result, mac);
      precise |= mac_precise;
    }
    value /= scale;

    if (!precise || value < static_cast<double>(INT_MIN) || value > static_cast<double>(INT_MAX))
    {
      mac.value = mac_val;
      mac.flags = 0;
      ir.value = ir_val;
      ir.flags = 0;
      continue;
    }

    const double hi = std::floor(value / (USHRT_MAX + 1));
    mac.x = static_cast<float>(f16Sign(value - hi * (USHRT_MAX + 1)));
    mac.y = static_cast<float>(hi);
    mac.z = result.z;
    mac.value = mac_val;
    mac.flags = (result.flags & VALID_Z) | VALID_XY | VALID_TAINTED_Z;

    // IR is only precise when MAC wasn't saturated.
    ir = mac;
    ir.value = ir_val;
    if (ir_val != mac_val)
    {
      ir.x = static_cast<float>(LOWORD_S16(ir_val));
      ir.y = static_cast<float>(HIWORD_S16(ir_val));
    }
  }
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::CPU_MTC2(u32 reg, const PGXPValue& value, u32 val)
{
  switch (reg)
  {
    case 15:
    {
      // push FIFO
      PGXP_GTE_REGISTER(SXYP) = value;
      PushScreenXYFIFO();
      return;
    }

    // read-only registers
    case 29:
    case 31:
    {
      return;
    }

    // halfword registers, the upper half is replaced with the sign/zero extension of the lower half
    case 1:  // V0[z]
    case 3:  // V1[z]
    case 5:  // V2[z]
    case 7:  // OTZ
    case 8:  // IR0
    case 9:  // IR1
    case 10: // IR2
    case 11: // IR3
    case 16: // SZ0
    case 17: // SZ1
    case 18: // SZ2
    case 19: // SZ3
    case 36: // RT33
    case 44: // L33
    case 52: // LR33
    case 58: // H
    case 59: // DQA
    case 61: // ZSF3
    case 62: // ZSF4
    {
      const bool sign = (reg != 7 && (reg < 16 || reg > 19));
      PGXPValue& gteVal = g_state.pgxp_gte[reg];
      gteVal = value;

      // The precise low half may have wrapped past the 16-bit sign boundary, so take the upper half from the
      // representation closest to the native value.
      const float native = static_cast<float>(sign ? LOWORD_S16(val) : LOWORD_U16(val));
      const float diff = value.x - native;
      const float precise = value.x + ((diff > 32768.0f) ? -65536.0f : (diff < -32768.0f) ? 65536.0f : 0.0f);
      gteVal.y = std::floor(precise / static_cast<float>(USHRT_MAX + 1));
      gteVal.value = sign ? SignExtend32(Truncate16(val)) : ZeroExtend32(Truncate16(val));
      gteVal.flags = (value.flags & ~VALID_Y) | ((value.flags & VALID_X) << 1);
      return;
    }

    default:
    {
      PGXPValue& gteVal = g_state.pgxp_gte[reg];
      gteVal = value;
      gteVal.value = val;
      return;
    }
  }
}

void CPU::PGXP::CPU_MFC2(Instruction instr, u32 rdVal)
{
  // CPU[Rt] = GTE_D[Rd]
  const u32 idx = instr.cop.Cop2Index();
  LOG_VALUES_1(CPU::GetGTERegisterName(idx), rdVal, &g_state.pgxp_gte[idx]);

  PGXPValue& prdVal = g_state.pgxp_gte[idx];
  prdVal.Validate(rdVal);
  SetRtValue(instr, prdVal, rdVal);
}

void CPU::PGXP::CPU_MTC2(Instruction instr, u32 rtVal)
{
  // GTE_D[Rd] = CPU[Rt]
  const u32 idx = instr.cop.Cop2Index();
  LOG_VALUES_C1(instr.r.rt.GetValue(), rtVal);

  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);
  CPU_MTC2(idx, prtVal, rtVal);
}

void CPU::PGXP::CPU_LWC2(Instruction instr, u32 addr, u32 rtVal)
{
  // GTE_D[Rt] = Mem[addr]
  LOG_VALUES_LOAD(addr, rtVal);

  const PGXPValue& pMem = ValidateAndLoadMem(addr, rtVal);
  CPU_MTC2(static_cast<u32>(instr.r.rt.GetValue()), pMem, rtVal);
}

void CPU::PGXP::CPU_SWC2(Instruction instr, u32 addr, u32 rtVal)
{
  //  Mem[addr] = GTE_D[Rt]
  const u32 idx = static_cast<u32>(instr.r.rt.GetValue());
  PGXPValue& prtVal = g_state.pgxp_gte[idx];
#ifdef ENABLE_PGXP_TRACING
  LOG_VALUES_1(CPU::GetGTERegisterName(idx), rtVal, &prtVal);
  if (s_log_values)
    std::fprintf(s_log, " addr=%08X", addr);
#endif
  prtVal.Validate(rtVal);
  WriteMem(addr, prtVal);
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::CacheVertex(u32 value, const PGXPValue& vertex)
{
  const s16 sx = static_cast<s16>(value & 0xFFFFu);
  const s16 sy = static_cast<s16>(value >> 16);
  DebugAssert(sx >= -1024 && sx <= 1023 && sy >= -1024 && sy <= 1023);
  s_vertex_cache[(sy + 1024) * VERTEX_CACHE_WIDTH + (sx + 1024)] = vertex;
}

ALWAYS_INLINE_RELEASE CPU::PGXPValue* CPU::PGXP::GetCachedVertex(u32 value)
{
  const s16 sx = static_cast<s16>(value & 0xFFFFu);
  const s16 sy = static_cast<s16>(value >> 16);
  return (sx >= -1024 && sx <= 1023 && sy >= -1024 && sy <= 1023) ?
           &s_vertex_cache[(sy + 1024) * VERTEX_CACHE_WIDTH + (sx + 1024)] :
           nullptr;
}

ALWAYS_INLINE_RELEASE float CPU::PGXP::TruncateVertexPosition(float p)
{
  // Truncates positions to 11 bits before drawing.
  // Matches GPU command parsing, where the upper 5 bits are dropped.
  // Necessary for Jet Moto and Racingroovy VS.
  const s32 int_part = static_cast<s32>(p);
  const float int_part_f = static_cast<float>(int_part);
  return static_cast<float>(TruncateGPUVertexPosition(int_part)) + (p - int_part_f);
}

ALWAYS_INLINE_RELEASE bool CPU::PGXP::IsWithinTolerance(float precise_x, float precise_y, int int_x, int int_y)
{
  const float tolerance = g_settings.gpu_pgxp_tolerance;
  if (tolerance < 0.0f)
    return true;

  return (std::abs(precise_x - static_cast<float>(int_x)) <= tolerance &&
          std::abs(precise_y - static_cast<float>(int_y)) <= tolerance);
}

bool CPU::PGXP::GetPreciseVertex(u32 addr, u32 value, int x, int y, int xOffs, int yOffs, float* out_x, float* out_y,
                                 float* out_w)
{
  const PGXPValue* vert = GetPtr(addr);
  if (vert && (vert->flags & VALID_XY) == VALID_XY && vert->value == value)
  {
    *out_x = TruncateVertexPosition(vert->x) + static_cast<float>(xOffs);
    *out_y = TruncateVertexPosition(vert->y) + static_cast<float>(yOffs);
    *out_w = vert->z / static_cast<float>(GTE::MAX_Z);

#ifdef ENABLE_PGXP_LOOKUP_MARKERS
    GL_INS_FMT("0x{:08X} {},{} => {},{} ({},{},{}) ({},{})", addr, x, y, *out_x, *out_y,
               TruncateVertexPosition(vert->x), TruncateVertexPosition(vert->y), vert->z, std::abs(*out_x - x),
               std::abs(*out_y - y));
#endif

    if (IsWithinTolerance(*out_x, *out_y, x, y))
    {
      LOG_VERTEX(vert);

      // check validity of z component
      return ((vert->flags & VALID_Z) == VALID_Z);
    }
  }

  if (g_settings.gpu_pgxp_vertex_cache)
  {
    vert = GetCachedVertex(value);
    if (vert && (vert->flags & VALID_XY) == VALID_XY)
    {
      *out_x = TruncateVertexPosition(vert->x) + static_cast<float>(xOffs);
      *out_y = TruncateVertexPosition(vert->y) + static_cast<float>(yOffs);
      *out_w = vert->z / static_cast<float>(GTE::MAX_Z);

#ifdef ENABLE_PGXP_LOOKUP_MARKERS
      GL_INS_FMT("0x{:08X} {},{} => VERTEX_CACHE{{{},{} ({},{},{}) ({},{})}}", addr, x, y, *out_x, *out_y,
                 TruncateVertexPosition(vert->x), TruncateVertexPosition(vert->y), vert->z, std::abs(*out_x - x),
                 std::abs(*out_y - y));
#endif

      if (IsWithinTolerance(*out_x, *out_y, x, y))
      {
        LOG_VERTEX(vert);

        // This is only really used for Syphon Filter 3, and including Z tends to make things worse.
        // At least it can get rid of the jitter, but not the warping.
        return false;
      }
    }
  }

  // no valid value can be found anywhere, use the native PSX data
  *out_x = static_cast<float>(x);
  *out_y = static_cast<float>(y);
  *out_w = 1.0f;
  LOG_VERTEX(nullptr);

#ifdef ENABLE_PGXP_LOOKUP_MARKERS
  GL_INS_FMT("0x{:08X} {},{} => MISS", addr, x, y);
#endif
  return false;
}

void CPU::PGXP::CPU_LW(Instruction instr, u32 addr, u32 rtVal)
{
  // Rt = Mem[Rs + Im]
  LOG_VALUES_LOAD(addr, rtVal);
  SetRtValue(instr, ValidateAndLoadMem(addr, rtVal));
}

void CPU::PGXP::CPU_LBx(Instruction instr, u32 addr, u32 rtVal)
{
  LOG_VALUES_LOAD(addr, rtVal);
  SetRtValue(instr, INVALID_VALUE);
}

void CPU::PGXP::CPU_LH(Instruction instr, u32 addr, u32 rtVal)
{
  // Rt = Mem[Rs + Im] (sign extended)
  LOG_VALUES_LOAD(addr, rtVal);
  ValidateAndLoadMem16(GetRtValue(instr), addr, rtVal, true);
}

void CPU::PGXP::CPU_LHU(Instruction instr, u32 addr, u32 rtVal)
{
  // Rt = Mem[Rs + Im] (zero extended)
  LOG_VALUES_LOAD(addr, rtVal);
  ValidateAndLoadMem16(GetRtValue(instr), addr, rtVal, false);
}

void CPU::PGXP::CPU_SB(Instruction instr, u32 addr, u32 rtVal)
{
  LOG_VALUES_STORE(instr.r.rt.GetValue(), rtVal, addr);
  PGXPValue* const dest = GetPtr(addr);
  if (!dest)
    return;

  // Only invalidate the half which was written, the other half can still hold a precise coordinate.
  const u32 shift = (addr & 3) * 8;
  dest->value = (dest->value & ~(0xFFu << shift)) | ((rtVal & 0xFFu) << shift);
  dest->flags &= (addr & 2) ? ~(VALID_Y | VALID_HIGHZ) : ~(VALID_X | VALID_LOWZ);
  if (!(dest->flags & (VALID_LOWZ | VALID_HIGHZ)))
    dest->flags &= ~VALID_Z;
}

void CPU::PGXP::CPU_SH(Instruction instr, u32 addr, u32 rtVal)
{
  LOG_VALUES_STORE(instr.r.rt.GetValue(), rtVal, addr);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);
  WriteMem16(addr, prtVal);
}

void CPU::PGXP::CPU_SW(Instruction instr, u32 addr, u32 rtVal)
{
  // Mem[Rs + Im] = Rt
  LOG_VALUES_STORE(instr.r.rt.GetValue(), rtVal, addr);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);
  WriteMem(addr, prtVal);
}

void CPU::PGXP::CPU_LWx(Instruction instr, u32 addr, u32 rtVal)
{
  const u32 aligned_addr = addr & ~3u;
  PGXPValue* pmemVal = GetPtr(aligned_addr);
  u32 memVal;
  if (!pmemVal)
    return;
  if (!CPU::SafeReadMemoryWord(aligned_addr, &memVal)) [[unlikely]]
    return;
  pmemVal->Validate(memVal);
  LOG_VALUES_LOAD(addr, memVal);

  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  const u32 byte_shift = addr & 3u;

  if (instr.op == InstructionOp::lwl)
  {
    const u32 bit_shift = (byte_shift * 8);
    const u32 mixed_value = (rtVal & (UINT32_C(0x00FFFFFF) >> bit_shift)) | (memVal << (24 - bit_shift));

    switch (byte_shift)
    {
      case 0:
      {
        // only writing the upper half of Y, can't do much about that..
        prtVal.y = static_cast<float>(static_cast<s16>(mixed_value >> 16));
        prtVal.value = mixed_value;
        prtVal.flags = (prtVal.flags & ~VALID_Y);
      }
      break;

      case 1:
      {
        prtVal.y = pmemVal->x;
        prtVal.z = (pmemVal->flags & VALID_LOWZ) ? pmemVal->z : prtVal.z;
        prtVal.value = mixed_value;
        prtVal.flags =
          (prtVal.flags & ~VALID_Y) | ((pmemVal->flags & VALID_X) << 1) | ((pmemVal->flags & VALID_LOWZ) ? VALID_Z : 0);
      }
      break;

      case 2:
      {
        // making a dog's breakfast of both X and Y
        prtVal.x = static_cast<float>(static_cast<s16>(mixed_value));
        prtVal.y = static_cast<float>(static_cast<s16>(mixed_value >> 16));
        prtVal.value = mixed_value;
        prtVal.flags &= ~(VALID_X | VALID_Y | VALID_Z);
      }
      break;

      case 3:
      {
        // effectively the same as a normal load.
        prtVal = *pmemVal;
        prtVal.value = mixed_value;
      }
      break;

        DefaultCaseIsUnreachable();
    }
  }
  else
  {
    const u32 bit_shift = (byte_shift * 8);
    const u32 mixed_value = (rtVal & (UINT32_C(0xFFFFFF00) << (24 - bit_shift))) | (memVal >> bit_shift);

    switch (byte_shift)
    {
      case 0:
      {
        // effectively the same as a normal load.
        prtVal = *pmemVal;
        prtVal.value = mixed_value;
      }
      break;

      case 1:
      {
        // making a dog's breakfast of both X and Y
        prtVal.x = static_cast<float>(static_cast<s16>(mixed_value));
        prtVal.y = static_cast<float>(static_cast<s16>(mixed_value >> 16));
        prtVal.value = mixed_value;
        prtVal.flags &= ~(VALID_X | VALID_Y | VALID_Z);
      }
      break;

      case 2:
      {
        prtVal.x = pmemVal->y;
        prtVal.z = (pmemVal->flags & VALID_HIGHZ) ? pmemVal->z : prtVal.z;
        prtVal.value = mixed_value;
        prtVal.flags = (prtVal.flags & ~VALID_X) | ((pmemVal->flags & VALID_Y) >> 1) |
                       ((pmemVal->flags & VALID_HIGHZ) ? VALID_Z : 0);
      }
      break;

      case 3:
      {
        // only writing the lower half of X, can't do much about that..
        prtVal.x = static_cast<float>(static_cast<s16>(mixed_value));
        prtVal.value = mixed_value;
        prtVal.flags = (prtVal.flags & ~VALID_X);
      }
      break;

        DefaultCaseIsUnreachable();
    }
  }
}

void CPU::PGXP::CPU_SWx(Instruction instr, u32 addr, u32 rtVal)
{
  LOG_VALUES_STORE(instr.r.rt.GetValue(), rtVal, addr);

  const u32 aligned_addr = addr & ~3u;
  PGXPValue* pmemVal = GetPtr(aligned_addr);
  u32 memVal;
  if (!pmemVal)
    return;
  if (!CPU::SafeReadMemoryWord(aligned_addr, &memVal)) [[unlikely]]
    return;
  pmemVal->Validate(memVal);

  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  const u32 byte_shift = addr & 3u;

  if (instr.op == InstructionOp::swl)
  {
    const u32 bit_shift = (byte_shift * 8);
    const u32 mixed_value = (memVal & (UINT32_C(0xFFFFFF00) << bit_shift)) | (rtVal >> (24 - bit_shift));

    switch (byte_shift)
    {
      case 0:
      {
        // only writing the lower half of X, can't do much about that..
        pmemVal->x = static_cast<float>(static_cast<s16>(mixed_value));
        pmemVal->value = mixed_value;
        pmemVal->flags =
          (pmemVal->flags & ~(VALID_X | VALID_Z | VALID_LOWZ)) | ((pmemVal->flags & VALID_HIGHZ) ? VALID_Z : 0);
      }
      break;

      case 1:
      {
        pmemVal->x = prtVal.y;
        pmemVal->z = (prtVal.flags & VALID_Z) ? prtVal.z : pmemVal->z;
        pmemVal->value = mixed_value;
        pmemVal->flags = (pmemVal->flags & ~(VALID_X | VALID_Z | VALID_LOWZ)) | ((prtVal.flags & VALID_Y) >> 1) |
                         ((prtVal.flags & VALID_Z) ? (VALID_Z | VALID_LOWZ) : 0) |
                         ((pmemVal->flags & VALID_HIGHZ) ? VALID_Z : 0);
      }
      break;

      case 2:
      {
        // making a dog's breakfast of both X and Y
        pmemVal->x = static_cast<float>(static_cast<s16>(mixed_value));
        pmemVal->y = static_cast<float>(static_cast<s16>(mixed_value >> 16));
        pmemVal->value = mixed_value;
        pmemVal->flags &= ~(VALID_X | VALID_Y | VALID_Z | VALID_LOWZ | VALID_HIGHZ);
      }
      break;

      case 3:
      {
        // effectively the same as a normal store.
        *pmemVal = prtVal;
        pmemVal->value = mixed_value;
        pmemVal->flags =
          (prtVal.flags & ~(VALID_LOWZ | VALID_HIGHZ)) | ((prtVal.flags & VALID_Z) ? (VALID_LOWZ | VALID_HIGHZ) : 0);
      }
      break;

        DefaultCaseIsUnreachable();
    }
  }
  else
  {
    const u32 bit_shift = (byte_shift * 8);
    const u32 mixed_value = (memVal & (UINT32_C(0x00FFFFFF) >> (24 - bit_shift))) | (rtVal << bit_shift);

    switch (byte_shift)
    {
      case 0:
      {
        // effectively the same as a normal store.
        *pmemVal = prtVal;
        pmemVal->value = mixed_value;
        pmemVal->flags =
          (prtVal.flags & ~(VALID_LOWZ | VALID_HIGHZ)) | ((prtVal.flags & VALID_Z) ? (VALID_LOWZ | VALID_HIGHZ) : 0);
      }
      break;

      case 1:
      {
        // making a dog's breakfast of both X and Y
        pmemVal->x = static_cast<float>(static_cast<s16>(mixed_value));
        pmemVal->y = static_cast<float>(static_cast<s16>(mixed_value >> 16));
        pmemVal->value = mixed_value;
        pmemVal->flags &= ~(VALID_X | VALID_Y | VALID_LOWZ | VALID_HIGHZ);
      }
      break;

      case 2:
      {
        pmemVal->y = prtVal.x;
        pmemVal->z = (prtVal.flags & VALID_Z) ? prtVal.z : pmemVal->z;
        pmemVal->value = mixed_value;
        pmemVal->flags = (pmemVal->flags & ~(VALID_Y | VALID_Z | VALID_HIGHZ)) | ((prtVal.flags & VALID_X) << 1) |
                         ((prtVal.flags & VALID_Z) ? (VALID_Z | VALID_HIGHZ) : 0) |
                         ((pmemVal->flags & VALID_LOWZ) ? VALID_Z : 0);
      }
      break;

      case 3:
      {
        // only writing the upper half of Y, can't do much about that..
        pmemVal->y = static_cast<float>(static_cast<s16>(mixed_value >> 16));
        pmemVal->value = mixed_value;
        pmemVal->flags =
          (pmemVal->flags & ~(VALID_Y | VALID_Z | VALID_HIGHZ)) | ((pmemVal->flags & VALID_LOWZ) ? VALID_Z : 0);
      }
      break;

        DefaultCaseIsUnreachable();
    }
  }
}

void CPU::PGXP::CPU_MOVE_Packed(u32 rd_and_rs, u32 rsVal)
{
  const u32 Rs = (rd_and_rs & 0xFFu);
  const u32 Rd = (rd_and_rs >> 8);
  CPU_MOVE(Rd, Rs, rsVal);
}

void CPU::PGXP::CPU_MOVE(u32 Rd, u32 Rs, u32 rsVal)
{
#ifdef ENABLE_PGXP_TRACING
  const Instruction instr = g_state.current_instruction;
  LOG_VALUES_C1(Rs, rsVal);
#endif
  PGXPValue& prsVal = g_state.pgxp_gpr[Rs];
  prsVal.Validate(rsVal);
  g_state.pgxp_gpr[Rd] = prsVal;
}

void CPU::PGXP::CPU_ADDI(Instruction instr, u32 rsVal)
{
  LOG_VALUES_C1(instr.i.rs.GetValue(), rsVal);

  // Rt = Rs + Imm (signed)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);

  const u32 immVal = instr.i.imm_sext32();

  PGXPValue& prtVal = GetRtValue(instr);

  // Most values only need the native result, so check before copying the whole value.
  if (immVal != 0 && rsVal != 0 && IsNativeValue(prsVal, rsVal))
  {
    SetNativeValue(prtVal, rsVal + immVal, prsVal.flags | VALID_TAINTED_Z);
    return;
  }

  prtVal = prsVal;

  if (immVal == 0)
    return;

  if (rsVal == 0)
  {
    // x is low precision value
    prtVal.x = static_cast<float>(LOWORD_S16(immVal));
    prtVal.y = static_cast<float>(HIWORD_S16(immVal));
    prtVal.flags |= VALID_X | VALID_Y | VALID_TAINTED_Z;
    prtVal.value = immVal;
    return;
  }

  const double x = f16Unsign(prsVal.GetValidX(rsVal)) + LOWORD_U16(immVal);

  // carry on over/underflow
  const float of = (x >= (USHRT_MAX + 1)) ? 1.0f : (x < 0.0f) ? -1.0f : 0.0f;
  prtVal.x = static_cast<float>(f16Sign(x));
  prtVal.y = prsVal.GetValidY(rsVal) + HIWORD_S16(immVal) + of;

  // truncate on overflow/underflow
  prtVal.y += (prtVal.y >= (SHRT_MAX + 1)) ? -(USHRT_MAX + 1) : (prtVal.y < SHRT_MIN) ? (USHRT_MAX + 1) : 0.0f;

  prtVal.value = rsVal + immVal;

  prtVal.flags |= VALID_TAINTED_Z;
}

void CPU::PGXP::CPU_ANDI(Instruction instr, u32 rsVal)
{
  LOG_VALUES_C1(instr.i.rs.GetValue(), rsVal);

  // Rt = Rs & Imm
  const u32 imm = instr.i.imm_zext32();
  const u32 rtVal = rsVal & imm;
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = GetRtValue(instr);

  // remove upper 16-bits
  prtVal.y = 0.0f;
  prtVal.z = prsVal.z;
  prtVal.value = rtVal;
  prtVal.flags = prsVal.flags | VALID_Y | VALID_TAINTED_Z;

  // Masks narrower than a coordinate extract bits which aren't a position, so they have no depth. Tony Hawk's Pro
  // Skater makes a one pixel offset from sign bits, and ADD would average the offset's depth with the vertex's.
  if ((imm & GPU_COORDINATE_MASK) != GPU_COORDINATE_MASK)
    prtVal.flags &= ~VALID_Z;

  if (imm == 0)
  {
    // if 0 then x == 0
    prtVal.x = 0.0f;
    prtVal.flags |= VALID_X;
  }
  else if (LOWORD_U16(rtVal) == LOWORD_U16(rsVal))
  {
    // if the mask didn't change anything then x == x
    prtVal.x = prsVal.x;
  }
  else
  {
    // otherwise x is low precision value
    prtVal.x = static_cast<float>(LOWORD_S16(rtVal));
    prtVal.flags |= VALID_X;
  }
}

void CPU::PGXP::CPU_ORI(Instruction instr, u32 rsVal)
{
  LOG_VALUES_C1(instr.i.rs.GetValue(), rsVal);

  // Rt = Rs | Imm
  const u32 imm = instr.i.imm_zext32();
  const u32 rtVal = rsVal | imm;

  PGXPValue& pRsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& pRtVal = GetRtValue(instr);
  pRtVal = pRsVal;
  pRtVal.value = rtVal;

  if (LOWORD_U16(rtVal) == LOWORD_U16(rsVal))
  {
    // if no bits were set then x == x
  }
  else
  {
    // otherwise x is low precision value
    pRtVal.x = static_cast<float>(LOWORD_S16(rtVal));
    pRtVal.flags |= VALID_X | VALID_TAINTED_Z;
  }
}

void CPU::PGXP::CPU_XORI(Instruction instr, u32 rsVal)
{
  LOG_VALUES_C1(instr.i.rs.GetValue(), rsVal);

  // Rt = Rs ^ Imm
  const u32 imm = instr.i.imm_zext32();
  const u32 rtVal = rsVal ^ imm;

  PGXPValue& pRsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& pRtVal = GetRtValue(instr);
  pRtVal = pRsVal;
  pRtVal.value = rtVal;

  if (imm == 0) [[unlikely]]
  {
    // if 0 then x == x
  }
  else
  {
    // otherwise x is low precision value
    pRtVal.x = static_cast<float>(LOWORD_S16(rtVal));
    pRtVal.flags |= VALID_X | VALID_TAINTED_Z;
  }
}

void CPU::PGXP::CPU_SLTI(Instruction instr, u32 rsVal)
{
  LOG_VALUES_C1(instr.i.rs.GetValue(), rsVal);

  // Rt = Rs < Imm (signed)
  const s32 imm = instr.i.imm_s16();
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);

  // The result is always 0 or 1, comparing precise values can only make it disagree with the native result.
  PGXPValue& prtVal = GetRtValue(instr);
  prtVal.value = BoolToUInt32(static_cast<s32>(rsVal) < imm);
  prtVal.x = static_cast<float>(prtVal.value);
  prtVal.y = 0.0f;
  prtVal.z = prsVal.z;
  prtVal.flags = prsVal.flags | VALID_X | VALID_Y | VALID_TAINTED_Z;
}

void CPU::PGXP::CPU_SLTIU(Instruction instr, u32 rsVal)
{
  LOG_VALUES_C1(instr.i.rs.GetValue(), rsVal);

  // Rt = Rs < Imm (Unsigned)
  const u32 imm = instr.i.imm_sext32();
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);

  // See CPU_SLTI().
  PGXPValue& prtVal = GetRtValue(instr);
  prtVal.value = BoolToUInt32(rsVal < imm);
  prtVal.x = static_cast<float>(prtVal.value);
  prtVal.y = 0.0f;
  prtVal.z = prsVal.z;
  prtVal.flags = prsVal.flags | VALID_X | VALID_Y | VALID_TAINTED_Z;
}

void CPU::PGXP::CPU_LUI(Instruction instr)
{
  LOG_VALUES_NV();

  // Rt = Imm << 16
  PGXPValue& pRtVal = GetRtValue(instr);
  pRtVal.x = 0.0f;
  pRtVal.y = static_cast<float>(instr.i.imm_s16());
  pRtVal.z = 0.0f;
  pRtVal.value = instr.i.imm_zext32() << 16;
  pRtVal.flags = VALID_XY;
}

void CPU::PGXP::CPU_ADD(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs + Rt (signed)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  // Rd may be the same as Rs or Rt, so build the result separately to avoid clobbering the source.
  PGXPValue prdVal;

  // Only copy the other side when the zero has no fraction to add, e.g. a delta between two precise positions in the
  // same pixel. When both are natively zero, prefer the one that may have fractions.
  if (rtVal == 0 && !IsExactZero(prsVal, rsVal) && (!(prtVal.flags & VALID_X) || prtVal.x == 0.0f))
  {
    prdVal = prsVal;
    CopyZIfMissing(prdVal, prtVal);
  }
  else if (rsVal == 0 && (!(prsVal.flags & VALID_X) || prsVal.x == 0.0f))
  {
    prdVal = prtVal;
    CopyZIfMissing(prdVal, prsVal);
  }
  else if (IsNativeValue(prsVal, rsVal) && IsNativeValue(prtVal, rtVal))
  {
    SetNativeValue(prdVal, rsVal + rtVal, prsVal.flags | (prtVal.flags & VALID_XY) | VALID_TAINTED_Z);
  }
  else
  {
    const double x = f16Unsign(prsVal.GetValidX(rsVal)) + f16Unsign(prtVal.GetValidX(rtVal));

    // carry on over/underflow
    const float of = (x >= (USHRT_MAX + 1)) ? 1.0f : (x < 0.0f) ? -1.0f : 0.0f;
    prdVal.x = static_cast<float>(f16Sign(x));
    prdVal.y = prsVal.GetValidY(rsVal) + prtVal.GetValidY(rtVal) + of;

    // truncate on overflow/underflow
    prdVal.y += (prdVal.y >= (SHRT_MAX + 1)) ? -(USHRT_MAX + 1) : (prdVal.y < SHRT_MIN) ? (USHRT_MAX + 1) : 0.0f;

    prdVal.value = rsVal + rtVal;

    // valid x/y only if one side had a valid x/y
    prdVal.flags = prsVal.flags | (prtVal.flags & VALID_XY) | VALID_TAINTED_Z;

    SelectZ(prdVal.z, prdVal.flags, prsVal, prtVal);

    // When both sides have depth, use the average instead of the depth of one side. A screen space midpoint is computed
    // as a + ((b - a) >> 1), where the difference carries the depth of b, so this gives the depth of the midpoint.
    // Taking a's depth for all midpoints warps textures in Syphon Filter 3.
    if (prsVal.flags & prtVal.flags & VALID_Z)
      prdVal.z = 0.5f * (prsVal.z + prtVal.z);
  }

  GetRdValue(instr) = prdVal;
}

void CPU::PGXP::CPU_SUB(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs - Rt (signed)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  // Rd may be the same as Rs or Rt, so build the result separately to avoid clobbering the source.
  PGXPValue prdVal;

  // Only copy rs when the zero has no fraction to subtract, as in ADD.
  if (rtVal == 0 && (!(prtVal.flags & VALID_X) || prtVal.x == 0.0f))
  {
    prdVal = prsVal;
    CopyZIfMissing(prdVal, prtVal);

    // Negating a natively zero value. Its fractions aren't negated, so it's only precise when it's an exact zero.
    if (IsExactZero(prsVal, rsVal) && !IsExactZero(prtVal, rtVal))
      prdVal.flags &= ~VALID_XY;
  }
  else if (IsNativeValue(prsVal, rsVal) && IsNativeValue(prtVal, rtVal))
  {
    // an exact zero has no precision to give a negation, as below
    const u32 rs_flags = IsExactZero(prsVal, rsVal) ? 0 : prsVal.flags;
    SetNativeValue(prdVal, rsVal - rtVal, rs_flags | (prtVal.flags & VALID_XY) | VALID_TAINTED_Z);
  }
  else
  {
    const double x = f16Unsign(prsVal.GetValidX(rsVal)) - f16Unsign(prtVal.GetValidX(rtVal));

    // carry on over/underflow
    const float of = (x >= (USHRT_MAX + 1)) ? 1.0f : (x < 0.0f) ? -1.0f : 0.0f;
    prdVal.x = static_cast<float>(f16Sign(x));
    prdVal.y = prsVal.GetValidY(rsVal) - (prtVal.GetValidY(rtVal) - of);

    // truncate on overflow/underflow
    prdVal.y += (prdVal.y >= (SHRT_MAX + 1)) ? -(USHRT_MAX + 1) : (prdVal.y < SHRT_MIN) ? (USHRT_MAX + 1) : 0.0f;

    prdVal.value = rsVal - rtVal;

    // valid x/y only if one side had a valid x/y, an exact zero has none to give a negation
    prdVal.flags = (IsExactZero(prsVal, rsVal) ? 0 : prsVal.flags) | (prtVal.flags & VALID_XY) | VALID_TAINTED_Z;

    SelectZ(prdVal.z, prdVal.flags, prsVal, prtVal);
  }

  GetRdValue(instr) = prdVal;
}

template<CPU::InstructionFunct funct>
ALWAYS_INLINE_RELEASE void CPU::PGXP::CPU_BITWISE(Instruction instr, u32 rdVal, u32 rsVal, u32 rtVal)
{
  // Rd = Rs & Rt
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  // Prefer a source with a precise value when the half is unchanged.
  float x, y;
  const PGXPValue* x_src = nullptr;
  const PGXPValue* y_src = nullptr;
  if (LOWORD_U16(rdVal) == 0)
    x = 0.0f;
  else if (LOWORD_U16(rdVal) == LOWORD_U16(rsVal) && (prsVal.flags & VALID_X))
    x = (x_src = &prsVal)->x;
  else if (LOWORD_U16(rdVal) == LOWORD_U16(rtVal) && (prtVal.flags & VALID_X))
    x = (x_src = &prtVal)->x;
  else
    x = static_cast<float>(LOWORD_S16(rdVal));

  if (HIWORD_U16(rdVal) == 0)
    y = 0.0f;
  else if (HIWORD_U16(rdVal) == HIWORD_U16(rsVal) && (prsVal.flags & VALID_Y))
    y = (y_src = &prsVal)->y;
  else if (HIWORD_U16(rdVal) == HIWORD_U16(rtVal) && (prtVal.flags & VALID_Y))
    y = (y_src = &prtVal)->y;
  else
    y = static_cast<float>(HIWORD_S16(rdVal));

  // Tony Hawk's Pro Skater keeps clip flags in the upper bits of packed screen coordinates, which the GPU ignores.
  // Changing them doesn't move the vertex, so it keeps its offset from native. Only for 3D values, and when Y isn't
  // only sign bits, otherwise a shift can have put the fraction of Y in X. XOR with itself is exactly zero.
  if (funct != InstructionFunct::nor && instr.r.rs != instr.r.rt)
  {
    static constexpr u32 COORDINATES_MASK = (GPU_COORDINATE_MASK << 16) | GPU_COORDINATE_MASK;
    static constexpr u32 UNCHANGED_BITS = (funct == InstructionFunct::and_) ? COORDINATES_MASK : 0;
    const bool rs_is_vertex = ((prsVal.flags & VALID_ALL) == VALID_ALL && (rtVal & COORDINATES_MASK) == UNCHANGED_BITS);
    const bool rt_is_vertex = ((prtVal.flags & VALID_ALL) == VALID_ALL && (rsVal & COORDINATES_MASK) == UNCHANGED_BITS);
    const u32 srcVal = rs_is_vertex ? rsVal : rtVal;
    const PGXPValue& src = rs_is_vertex ? prsVal : prtVal;
    if ((rs_is_vertex || rt_is_vertex) && HIWORD_S16(srcVal) != 0 && HIWORD_S16(srcVal) != -1)
    {
      x = static_cast<float>(LOWORD_S16(rdVal)) + (src.x - static_cast<float>(LOWORD_S16(srcVal)));
      y = static_cast<float>(HIWORD_S16(rdVal)) + (src.y - static_cast<float>(HIWORD_S16(srcVal)));
      x_src = y_src = &src;
    }
  }

  // Tekken 3 halves packed vertices to average them with sra 1, then clears the bit of Y that the shift moved into X
  // with and 0xFFFF7FFF. The shift keeps the whole value, so the cleared bits are the remainder of Y, and it is only
  // the exact half with them. X keeps its offset from native, which is otherwise lost when its top bit was set. Only
  // for 3D values, clearing the top bits of a shift by 1-4, and when Y isn't only sign bits, otherwise the shift has
  // put the fraction of Y in X. The bits below the cleared ones have to be copies of X's sign, as Tony Hawk's Pro
  // Skater clears a flag in unshifted vertices with the same mask, but only after clearing the bit below it. An
  // unshifted vertex with negative X otherwise looks the same, and its sign extension is taken as Y's remainder.
  if constexpr (funct == InstructionFunct::and_)
  {
    const bool rt_is_mask = (HIWORD_U16(rtVal) == 0xFFFF);
    const u32 maskVal = rt_is_mask ? rtVal : rsVal;
    const u32 srcVal = rt_is_mask ? rsVal : rtVal;
    const PGXPValue& src = rt_is_mask ? prsVal : prtVal;
    const u16 mask = LOWORD_U16(maskVal);
    const u16 sign_bits = mask & ~static_cast<u16>(GPU_COORDINATE_MASK);
    const bool x_is_shifted = ((srcVal & sign_bits) == 0 || (srcVal & sign_bits) == sign_bits);
    if (HIWORD_U16(maskVal) == 0xFFFF && mask >= 0x0FFF && mask != 0xFFFF && (mask & (mask + 1)) == 0 && x_is_shifted &&
        HIWORD_S16(srcVal) != 0 && HIWORD_S16(srcVal) != -1 && (src.flags & VALID_ALL) == VALID_ALL)
    {
      x = static_cast<float>(LOWORD_S16(rdVal)) + (src.x - static_cast<float>(LOWORD_S16(srcVal)));
      y = src.y + static_cast<float>(LOWORD_U16(srcVal) & ~mask) / static_cast<float>(USHRT_MAX + 1);
      x_src = y_src = &src;
    }
  }

  // Bugs Bunny & Taz averages packed vertices by clearing the lowest bit of both halves, so that Y doesn't shift into
  // X, then sra 1. Keep the precise value, clearing the bit isn't meant to move the vertex. Only for 3D values, and
  // when Y isn't only sign bits after the shift, otherwise its fraction is put in X.
  if constexpr (funct == InstructionFunct::and_)
  {
    static constexpr u32 EVEN_MASK = 0xFFFEFFFEu;
    const PGXPValue& src = (rtVal == EVEN_MASK) ? prsVal : prtVal;
    if ((rtVal == EVEN_MASK || rsVal == EVEN_MASK) && HIWORD_S16(rdVal) != 0 && HIWORD_S16(rdVal) != -2 &&
        (src.flags & VALID_ALL) == VALID_ALL)
    {
      x = src.x;
      y = src.y;
      x_src = y_src = &src;
    }
  }

  // An exact zero has no precision to give, e.g. to a not, but a zero result from one is exact. Except with NOR, where
  // the result is only zero because of the other value.
  const bool rs_zero = IsExactZero(prsVal, rsVal);
  const bool rt_zero = IsExactZero(prtVal, rtVal);
  const u32 src_flags = (rs_zero ? 0 : prsVal.flags) | (rt_zero ? 0 : prtVal.flags);

  // Why not write directly to prdVal? Because it might be the same as the source.
  u32 flags = ((src_flags & VALID_XY) || (rdVal == 0 && (rs_zero || rt_zero) && funct != InstructionFunct::nor)) ?
                (VALID_XY | VALID_TAINTED_Z) :
                0;
  float z;
  SelectZ(z, flags, prsVal, prtVal);

  // Packing halves from two values, e.g. the X of two vertices, can only hold one depth. Use the average, which is the
  // depth of the midpoint when the halves are interpolated, as in Ape Escape's subdivision.
  if (BITWISE_AVERAGE_PACKED_DEPTH && x_src && y_src && x_src != y_src && (x_src->flags & y_src->flags & VALID_Z))
    z = 0.5f * (x_src->z + y_src->z);

  PGXPValue& prdVal = GetRdValue(instr);
  prdVal.z = z;
  prdVal.x = x;
  prdVal.y = y;
  prdVal.flags = flags;
  prdVal.value = rdVal;
}

void CPU::PGXP::CPU_AND_(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs & Rt
  const u32 rdVal = rsVal & rtVal;
  CPU_BITWISE<InstructionFunct::and_>(instr, rdVal, rsVal, rtVal);
}

void CPU::PGXP::CPU_OR_(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs | Rt
  // With zero, this is a move, and keeps fractions in halves that are natively zero. Same as the recompiler.
  // When both are natively zero, prefer the one that may have fractions.
  if (rtVal == 0 && !IsExactZero(g_state.pgxp_gpr[static_cast<u8>(instr.r.rs.GetValue())], rsVal))
    CPU_MOVE(static_cast<u32>(instr.r.rd.GetValue()), static_cast<u32>(instr.r.rs.GetValue()), rsVal);
  else if (rsVal == 0)
    CPU_MOVE(static_cast<u32>(instr.r.rd.GetValue()), static_cast<u32>(instr.r.rt.GetValue()), rtVal);
  else
    CPU_BITWISE<InstructionFunct::or_>(instr, rsVal | rtVal, rsVal, rtVal);
}

void CPU::PGXP::CPU_XOR_(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs ^ Rt
  // See CPU_OR_(). XOR with itself is exactly zero, even when the source is natively zero.
  if (instr.r.rs == instr.r.rt)
    CPU_BITWISE<InstructionFunct::xor_>(instr, 0, rsVal, rtVal);
  else if (rtVal == 0 && !IsExactZero(g_state.pgxp_gpr[static_cast<u8>(instr.r.rs.GetValue())], rsVal))
    CPU_MOVE(static_cast<u32>(instr.r.rd.GetValue()), static_cast<u32>(instr.r.rs.GetValue()), rsVal);
  else if (rsVal == 0)
    CPU_MOVE(static_cast<u32>(instr.r.rd.GetValue()), static_cast<u32>(instr.r.rt.GetValue()), rtVal);
  else
    CPU_BITWISE<InstructionFunct::xor_>(instr, rsVal ^ rtVal, rsVal, rtVal);
}

void CPU::PGXP::CPU_NOR(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs NOR Rt
  const u32 rdVal = ~(rsVal | rtVal);
  CPU_BITWISE<InstructionFunct::nor>(instr, rdVal, rsVal, rtVal);
}

void CPU::PGXP::CPU_SLT(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs < Rt (signed)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prdVal = GetRdValue(instr);

  // See CPU_SLTI().
  prdVal.value = BoolToUInt32(static_cast<s32>(rsVal) < static_cast<s32>(rtVal));
  prdVal.x = static_cast<float>(prdVal.value);
  prdVal.y = 0.0f;
  prdVal.z = prsVal.z;
  prdVal.flags = prsVal.flags | VALID_TAINTED_Z | VALID_X | VALID_Y;
}

void CPU::PGXP::CPU_SLTU(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Rd = Rs < Rt (unsigned)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prdVal = GetRdValue(instr);

  // See CPU_SLTI().
  prdVal.value = BoolToUInt32(rsVal < rtVal);
  prdVal.x = static_cast<float>(prdVal.value);
  prdVal.y = 0.0f;
  prdVal.z = prsVal.z;
  prdVal.flags = prsVal.flags | VALID_TAINTED_Z | VALID_X | VALID_Y;
}

void CPU::PGXP::CPU_MULT(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Hi/Lo = Rs * Rt (signed)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  PGXPValue& ploVal = g_state.pgxp_gpr[static_cast<u8>(Reg::lo)];
  PGXPValue& phiVal = g_state.pgxp_gpr[static_cast<u8>(Reg::hi)];
  ploVal = prsVal;
  CopyZIfMissing(ploVal, prtVal);

  // Z/valid is the same
  phiVal = ploVal;

  const float rsx = prsVal.GetValidX(rsVal);
  const float rsy = prsVal.GetValidY(rsVal);
  const float rtx = prtVal.GetValidX(rtVal);
  const float rty = prtVal.GetValidY(rtVal);

  // Multiply out components
  const double xx = f16Unsign(rsx) * f16Unsign(rtx);
  const double xy = f16Unsign(rsx) * (rty);
  const double yx = rsy * f16Unsign(rtx);
  const double yy = rsy * rty;

  // Split values into outputs
  double lx = xx;
  double ly = f16Overflow(xx) + (xy + yx);

  // Multiplying a fraction by a nonzero upper half, e.g. of a negative value, leaves a fraction in the upper half of
  // the result. Move it to the lower half, otherwise a following shift loses it. Packed coordinates have their own
  // fraction in the upper half, which has to stay there.
  if (rsy == std::floor(rsy) && rty == std::floor(rty))
  {
    lx = (lx - f16Overflow(lx) * (USHRT_MAX + 1)) + (ly - std::floor(ly)) * (USHRT_MAX + 1);
    ly = std::floor(ly) + f16Overflow(lx);
  }

  const double hx = f16Overflow(ly) + yy;
  const double hy = f16Overflow(hx);

  ploVal.x = static_cast<float>(f16Sign(lx));
  ploVal.y = static_cast<float>(f16Sign(ly));
  ploVal.flags |= VALID_TAINTED_Z | (prtVal.flags & VALID_XY);
  phiVal.x = static_cast<float>(f16Sign(hx));
  phiVal.y = static_cast<float>(f16Sign(hy));
  phiVal.flags |= VALID_TAINTED_Z | (prtVal.flags & VALID_XY);

  // compute PSX value
  const u64 result = static_cast<u64>(static_cast<s64>(SignExtend64(rsVal)) * static_cast<s64>(SignExtend64(rtVal)));
  phiVal.value = Truncate32(result >> 32);
  ploVal.value = Truncate32(result);
}

void CPU::PGXP::CPU_MULTU(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Hi/Lo = Rs * Rt (unsigned)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  PGXPValue& ploVal = g_state.pgxp_gpr[static_cast<u8>(Reg::lo)];
  PGXPValue& phiVal = g_state.pgxp_gpr[static_cast<u8>(Reg::hi)];
  ploVal = prsVal;
  CopyZIfMissing(ploVal, prtVal);

  // Z/valid is the same
  phiVal = ploVal;

  const float rsx = prsVal.GetValidX(rsVal);
  const float rsy = prsVal.GetValidY(rsVal);
  const float rtx = prtVal.GetValidX(rtVal);
  const float rty = prtVal.GetValidY(rtVal);

  // Multiply out components
  const double xx = f16Unsign(rsx) * f16Unsign(rtx);
  const double xy = f16Unsign(rsx) * f16Unsign(rty);
  const double yx = f16Unsign(rsy) * f16Unsign(rtx);
  const double yy = f16Unsign(rsy) * f16Unsign(rty);

  // Split values into outputs
  double lx = xx;
  double ly = f16Overflow(xx) + (xy + yx);

  // See CPU_MULT().
  if (rsy == std::floor(rsy) && rty == std::floor(rty))
  {
    lx = (lx - f16Overflow(lx) * (USHRT_MAX + 1)) + (ly - std::floor(ly)) * (USHRT_MAX + 1);
    ly = std::floor(ly) + f16Overflow(lx);
  }

  const double hx = f16Overflow(ly) + yy;
  const double hy = f16Overflow(hx);

  ploVal.x = static_cast<float>(f16Sign(lx));
  ploVal.y = static_cast<float>(f16Sign(ly));
  ploVal.flags |= VALID_TAINTED_Z | (prtVal.flags & VALID_XY);
  phiVal.x = static_cast<float>(f16Sign(hx));
  phiVal.y = static_cast<float>(f16Sign(hy));
  phiVal.flags |= VALID_TAINTED_Z | (prtVal.flags & VALID_XY);

  // compute PSX value
  const u64 result = ZeroExtend64(rsVal) * ZeroExtend64(rtVal);
  phiVal.value = Truncate32(result >> 32);
  ploVal.value = Truncate32(result);
}

void CPU::PGXP::CPU_DIV(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Lo = Rs / Rt (signed)
  // Hi = Rs % Rt (signed)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  PGXPValue& ploVal = g_state.pgxp_gpr[static_cast<u8>(Reg::lo)];
  PGXPValue& phiVal = g_state.pgxp_gpr[static_cast<u8>(Reg::hi)];
  ploVal = prsVal;
  CopyZIfMissing(ploVal, prtVal);

  // Z/valid is the same
  phiVal = ploVal;

  const double vs = f16Unsign(prsVal.GetValidX(rsVal)) + prsVal.GetValidY(rsVal) * static_cast<double>(1 << 16);
  const double vt = f16Unsign(prtVal.GetValidX(rtVal)) + prtVal.GetValidY(rtVal) * static_cast<double>(1 << 16);

  // There's no precise result for a zero divisor, the native values are used instead.
  const bool zero_divisor = (rtVal == 0 || vt == 0.0);
  const u32 divisor_flags = zero_divisor ? 0 : (prtVal.flags & VALID_XY);

  // Quantize before splitting, otherwise a tiny negative value has a zero low half and a -1 upper half.
  const double lo = zero_divisor ? 0.0 : (std::trunc(vs / vt * (USHRT_MAX + 1)) / (USHRT_MAX + 1));
  ploVal.y = static_cast<float>(f16Sign(f16Overflow(lo)));
  ploVal.x = static_cast<float>(f16Sign(lo));
  ploVal.flags |= VALID_TAINTED_Z | divisor_flags;

  const double hi = zero_divisor ? 0.0 : (std::trunc(std::fmod(vs, vt) * (USHRT_MAX + 1)) / (USHRT_MAX + 1));
  phiVal.y = static_cast<float>(f16Sign(f16Overflow(hi)));
  phiVal.x = static_cast<float>(f16Sign(hi));
  phiVal.flags |= VALID_TAINTED_Z | divisor_flags;

  // compute PSX value
  if (static_cast<s32>(rtVal) == 0)
  {
    // divide by zero
    ploVal.value = (static_cast<s32>(rsVal) >= 0) ? UINT32_C(0xFFFFFFFF) : UINT32_C(1);
    phiVal.value = static_cast<u32>(static_cast<s32>(rsVal));
  }
  else if (rsVal == UINT32_C(0x80000000) && static_cast<s32>(rtVal) == -1)
  {
    // unrepresentable
    ploVal.value = UINT32_C(0x80000000);
    phiVal.value = 0;
  }
  else
  {
    ploVal.value = static_cast<u32>(static_cast<s32>(rsVal) / static_cast<s32>(rtVal));
    phiVal.value = static_cast<u32>(static_cast<s32>(rsVal) % static_cast<s32>(rtVal));
  }

  if (zero_divisor)
  {
    ploVal.x = static_cast<float>(LOWORD_S16(ploVal.value));
    ploVal.y = static_cast<float>(HIWORD_S16(ploVal.value));
    phiVal.x = static_cast<float>(LOWORD_S16(phiVal.value));
    phiVal.y = static_cast<float>(HIWORD_S16(phiVal.value));
  }
}

void CPU::PGXP::CPU_DIVU(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rs.GetValue(), rsVal, instr.r.rt.GetValue(), rtVal);

  // Lo = Rs / Rt (unsigned)
  // Hi = Rs % Rt (unsigned)
  PGXPValue& prsVal = ValidateAndGetRsValue(instr, rsVal);
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);

  PGXPValue& ploVal = g_state.pgxp_gpr[static_cast<u8>(Reg::lo)];
  PGXPValue& phiVal = g_state.pgxp_gpr[static_cast<u8>(Reg::hi)];
  ploVal = prsVal;
  CopyZIfMissing(ploVal, prtVal);

  // Z/valid is the same
  phiVal = ploVal;

  // The precise value of a native zero can be just below zero, which would wrap to a huge unsigned value.
  const bool below_zero = (rsVal == 0 && prsVal.GetValidX(rsVal) < 0.0f);
  const double vs =
    below_zero ?
      0.0 :
      (f16Unsign(prsVal.GetValidX(rsVal)) + f16Unsign(prsVal.GetValidY(rsVal)) * static_cast<double>(1 << 16));
  const double vt =
    f16Unsign(prtVal.GetValidX(rtVal)) + f16Unsign(prtVal.GetValidY(rtVal)) * static_cast<double>(1 << 16);

  // There's no precise result for a zero divisor, the native values are used instead.
  const bool zero_divisor = (rtVal == 0 || vt == 0.0);
  const u32 divisor_flags = zero_divisor ? 0 : (prtVal.flags & VALID_XY);
  const double lo = zero_divisor ? 0.0 : (vs / vt);
  ploVal.y = static_cast<float>(f16Sign(f16Overflow(lo)));
  ploVal.x = static_cast<float>(f16Sign(lo));
  ploVal.flags |= VALID_TAINTED_Z | divisor_flags;

  const double hi = zero_divisor ? 0.0 : std::fmod(vs, vt);
  phiVal.y = static_cast<float>(f16Sign(f16Overflow(hi)));
  phiVal.x = static_cast<float>(f16Sign(hi));
  phiVal.flags |= VALID_TAINTED_Z | divisor_flags;

  if (rtVal == 0)
  {
    // divide by zero
    ploVal.value = UINT32_C(0xFFFFFFFF);
    phiVal.value = rsVal;
  }
  else
  {
    ploVal.value = rsVal / rtVal;
    phiVal.value = rsVal % rtVal;
  }

  if (zero_divisor)
  {
    ploVal.x = static_cast<float>(LOWORD_S16(ploVal.value));
    ploVal.y = static_cast<float>(HIWORD_S16(ploVal.value));
    phiVal.x = static_cast<float>(LOWORD_S16(phiVal.value));
    phiVal.y = static_cast<float>(HIWORD_S16(phiVal.value));
  }
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::CPU_SLL(Instruction instr, u32 rtVal, u32 sh)
{
  const u32 rdVal = rtVal << sh;
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);
  PGXPValue& prdVal = GetRdValue(instr);

  // Most shifted values have nothing precise, so they only need the native result.
  if (IsNativeValue(prtVal, rtVal))
  {
    u32 flags = prtVal.flags | VALID_TAINTED_Z;
    if (sh < 16)
    {
      const bool shifted_out = ((static_cast<s32>(rdVal) >> sh) != static_cast<s32>(rtVal));
      flags = (flags & ~BITFIELD) | (shifted_out ? BITFIELD : 0u);
    }
    else
    {
      // X is only valid if Y was, see below.
      flags |= ((prtVal.flags & VALID_Y) >> 1);
    }

    SetNativeValue(prdVal, rdVal, flags);
    return;
  }

  prdVal.z = prtVal.z;
  prdVal.value = rdVal;

  if (sh >= 32) [[unlikely]]
  {
    prdVal.x = 0.0f;
    prdVal.y = 0.0f;
    prdVal.flags = prtVal.flags | VALID_XY | VALID_TAINTED_Z;
  }
  else if (sh == 16)
  {
    prdVal.y = prtVal.GetValidX(rtVal);
    prdVal.x = 0.0f;

    // Only set valid X if there's also a valid Y. We could use GetValidX() to pull it from the low precision value
    // instead, need to investigate further. Spyro breaks if only X is set even if Y is not valid.
    // prdVal.flags = (prtVal.flags & ~VALID_Y) | ((prtVal.flags & VALID_X) << 1) | VALID_X | VALID_TAINTED_Z;
    prdVal.flags = (prtVal.flags | VALID_TAINTED_Z) | ((prtVal.flags & VALID_Y) >> 1);
  }
  else if (sh >= 16)
  {
    prdVal.y = static_cast<float>(f16Sign(f16Unsign(prtVal.GetValidX(rtVal) * static_cast<double>(1 << (sh - 16)))));
    prdVal.x = 0.0f;

    // See above.
    // prdVal.flags = (prtVal.flags & ~VALID_Y) | ((prtVal.flags & VALID_X) << 1) | VALID_X | VALID_TAINTED_Z;
    prdVal.flags = (prtVal.flags | VALID_TAINTED_Z) | ((prtVal.flags & VALID_Y) >> 1);
  }
  else
  {
    // When significant bits are shifted out of the top (e.g. extracting a bitfield), the upper half's precise offset
    // can belong to them, and would land in the integer bits of the field below. Use the native upper half instead.
    const bool shifted_out = ((static_cast<s32>(rdVal) >> sh) != static_cast<s32>(rtVal));
    const double x = f16Unsign(prtVal.GetValidX(rtVal)) * static_cast<double>(1 << sh);
    // Screen coordinates only have 11 bits, so games can keep flags in the top 5 (Tony Hawk's Pro Skater). The offset
    // belongs to the coordinate then.
    const bool is_vertex = (sh <= 5 && (prtVal.flags & VALID_ALL) == VALID_ALL);
    const double y_in =
      (shifted_out && !is_vertex) ? static_cast<double>(HIWORD_U16(rtVal)) : f16Unsign(prtVal.GetValidY(rtVal));
    const double y = (y_in * static_cast<double>(1 << sh)) + f16Overflow(x);
    prdVal.x = static_cast<float>(f16Sign(x));
    prdVal.y = static_cast<float>(f16Sign(y));
    prdVal.flags = (prtVal.flags & ~BITFIELD) | VALID_TAINTED_Z | (shifted_out ? BITFIELD : 0u);
  }
}

void CPU::PGXP::CPU_SLL(Instruction instr, u32 rtVal)
{
  LOG_VALUES_C1(instr.r.rt.GetValue(), rtVal);

  // Rd = Rt << Sa
  const u32 sh = instr.r.shamt;
  CPU_SLL(instr, rtVal, sh);
}

void CPU::PGXP::CPU_SLLV(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rt.GetValue(), rtVal, instr.r.rs.GetValue(), rsVal);

  // Rd = Rt << Rs
  const u32 sh = rsVal & 0x1F;
  CPU_SLL(instr, rtVal, sh);
}

ALWAYS_INLINE_RELEASE void CPU::PGXP::CPU_SRx(Instruction instr, u32 rtVal, u32 sh, bool sign, bool is_variable)
{
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);
  PGXPValue& prdVal = GetRdValue(instr);
  if (sh == 0)
  {
    prdVal = prtVal;
    return;
  }

  const u32 rdVal = sign ? static_cast<u32>(static_cast<s32>(rtVal) >> sh) : (rtVal >> sh);

  // Games turn fixed-point positions into grid cells this way, and need the fraction to be dropped (GTA, object heights
  // kept increasing). Same rounding as for shifts below 16, except that untracked values stay untracked.
  // Exactly 16 only extracts the upper half, and has to keep its fraction (used heavily by Persona 2).
  if (sh > 16 && sign && !is_variable && (prtVal.flags & (VALID_Y | VALID_Z)) == VALID_Y)
  {
    prdVal.x = static_cast<float>(LOWORD_S16(rdVal));
    prdVal.y = static_cast<float>(HIWORD_S16(rdVal));
    prdVal.z = 0.0f;
    prdVal.value = rdVal;
    prdVal.flags = VALID_XY | VALID_TAINTED_Z;
    return;
  }

  // Use low precision/rounded values when we're not shifting an entire component,
  // and it's not originally from a 3D value. Too many false positives in P2/etc.
  // What we probably should do is not set the valid flag on non-3D values to begin
  // with, only letting them become valid when used in another expression.
  if (sh < 16 && sign && !is_variable && !(prtVal.flags & VALID_Z))
  {
    prdVal.x = static_cast<float>(LOWORD_S16(rdVal));
    prdVal.y = static_cast<float>(HIWORD_S16(rdVal));
    prdVal.z = 0.0f;
    prdVal.value = rdVal;
    prdVal.flags = VALID_XY | VALID_TAINTED_Z;
    return;
  }

  // Nothing precise to shift. X/Y/Z aren't used without their flags, so they don't need to be written.
  if (!(prtVal.flags & VALID_ALL))
  {
    u32 flags = prtVal.flags | VALID_TAINTED_Z;
    if (sh >= 16)
      flags &= ~BITFIELD;

    prdVal.value = rdVal;
    prdVal.flags = flags;
    return;
  }

  if (sh >= 16)
  {
    // Only the upper half is left, so extract it, using the representation closest to the native value. The upper half
    // of the result is only sign bits, taken from the precise value so that the halves represent the same value.
    // If a left shift dropped significant bits, this is extracting a bitfield, and the native bits shifted out belong
    // to the field below, not a fraction of this one (Syphon Filter 3 packs vertices as z:10 y:11 x:11). Only shift the
    // precise offset from native then.
    const double y = ((prtVal.flags & BITFIELD) ?
                        (static_cast<double>(static_cast<s32>(rdVal)) * static_cast<double>(1 << (sh - 16))) :
                        static_cast<double>(sign ? HIWORD_S16(rtVal) : HIWORD_U16(rtVal))) +
                     f16Sign(prtVal.GetValidY(rtVal) - HIWORD_S16(rtVal));
    // Quantize before splitting, otherwise a tiny negative value has a zero low half and a -1 upper half.
    const double x =
      std::trunc(y / static_cast<double>(1 << (sh - 16)) * (USHRT_MAX + 1)) / static_cast<double>(USHRT_MAX + 1);
    prdVal.x = static_cast<float>(f16Sign(x));
    prdVal.y = static_cast<float>(std::floor(x / static_cast<double>(USHRT_MAX + 1)));
    prdVal.z = prtVal.z;
    prdVal.value = rdVal;
    prdVal.flags = (prtVal.flags & ~(VALID_X | BITFIELD)) | ((prtVal.flags & VALID_Y) >> 1) | VALID_TAINTED_Z;
    return;
  }

  double x = prtVal.GetValidX(rtVal);
  double y = sign ? prtVal.GetValidY(rtVal) : f16Unsign(prtVal.GetValidY(rtVal));

  // The precise value can cross the 16-bit sign boundary when the native value doesn't (e.g. 0x7F9E vs 32905.1),
  // use the representation of the low half closest to the native value, so it matches the sign tests below.
  const double native_x = static_cast<double>(LOWORD_S16(rtVal));
  if (x - native_x > 32768.0)
    x -= static_cast<double>(USHRT_MAX + 1);
  else if (x - native_x < -32768.0)
    x += static_cast<double>(USHRT_MAX + 1);
  const bool x_negative = (x < 0.0);

  const u32 iX = SignExtend32(LOWORD_S16(rtVal));   // remove Y
  const u32 iY = SET_LOWORD(rtVal, HIWORD_U16(iX)); // overwrite x with sign(x)

  // Shift test values
  const u32 dX = static_cast<u32>(static_cast<s32>(iX) >> sh);
  const u32 dY = sign ? static_cast<u32>(static_cast<s32>(iY) >> sh) : (iY >> sh);

  const bool y_is_sign = ((HIWORD_S16(dY) == 0) || (HIWORD_S16(dY) == -1));
  const bool x_is_scalar = (LOWORD_S16(dY) != HIWORD_S16(iX));

  // The low half on its own can shift down to only sign bits when bits of the upper half move into it. Its fraction is
  // still needed then.
  if (LOWORD_S16(dX) != HIWORD_S16(iX) || (y_is_sign && x_is_scalar))
    x = x / static_cast<double>(1 << sh);
  else
    x = LOWORD_S16(dX); // only sign bits left

  if (x_is_scalar)
  {
    // When the upper half keeps significant bits (e.g. averaging packed coordinates), its fraction stays in y below, so
    // only its native integer bits move into x. Otherwise the fraction is counted twice, scaled up in x.
    x += (y_is_sign ? y : static_cast<double>(HIWORD_U16(rtVal))) * static_cast<double>(1 << (16 - sh));
    // The borrow has to come from the same value as the upper half, precise or native.
    if (y_is_sign ? x_negative : (native_x < 0.0))
      x += static_cast<double>(1 << (16 - sh));
  }

  // When only sign bits are left in the upper half and it was shifted into x, x is the whole precise value, and its
  // sign can differ from the native value (e.g. 45 vs -57.9). Take the sign from it, so the halves don't represent a
  // value 65536 away.
  if (y_is_sign)
  {
    // Quantize first, so both halves come from the same value.
    x = std::trunc(x * (USHRT_MAX + 1)) / static_cast<double>(USHRT_MAX + 1);
    if (x_is_scalar)
    {
      y = std::floor(x / static_cast<double>(USHRT_MAX + 1));
    }
    else
    {
      // Follow the low half when it is on the other side of zero than the native one (e.g. -1 vs 0.0).
      y = HIWORD_S16(dY);
      if (LOWORD_S16(dX) < 0 && x >= 0.0)
        y += 1.0;
      else if (LOWORD_S16(dX) >= 0 && x < 0.0)
        y -= 1.0;
    }
  }
  else
  {
    // Use the native upper half, and only shift the precise offset from it, the integer bits shifted out go to x.
    y = HIWORD_S16(dY) + (f16Sign(prtVal.GetValidY(rtVal) - HIWORD_S16(rtVal)) / static_cast<double>(1 << sh));
  }

  prdVal.x = static_cast<float>(f16Sign(x));
  prdVal.y = static_cast<float>(f16Sign(y));
  prdVal.z = prtVal.z;
  prdVal.value = rdVal;
  prdVal.flags = prtVal.flags | VALID_TAINTED_Z;
}

void CPU::PGXP::CPU_SRL(Instruction instr, u32 rtVal)
{
  LOG_VALUES_C1(instr.r.rt.GetValue(), rtVal);

  // Rd = Rt >> Sa
  const u32 sh = instr.r.shamt;
  CPU_SRx(instr, rtVal, sh, false, false);
}

void CPU::PGXP::CPU_SRLV(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rt.GetValue(), rtVal, instr.r.rs.GetValue(), rsVal);

  // Rd = Rt >> Sa
  const u32 sh = rsVal & 0x1F;
  CPU_SRx(instr, rtVal, sh, false, true);
}

void CPU::PGXP::CPU_SRA(Instruction instr, u32 rtVal)
{
  LOG_VALUES_C1(instr.r.rt.GetValue(), rtVal);

  // Rd = Rt >> Sa
  const u32 sh = instr.r.shamt;
  CPU_SRx(instr, rtVal, sh, true, false);
}

void CPU::PGXP::CPU_SRAV(Instruction instr, u32 rsVal, u32 rtVal)
{
  LOG_VALUES_C2(instr.r.rt.GetValue(), rtVal, instr.r.rs.GetValue(), rsVal);

  // Rd = Rt >> Sa
  const u32 sh = rsVal & 0x1F;
  CPU_SRx(instr, rtVal, sh, true, true);
}

void CPU::PGXP::CPU_MFC0(Instruction instr)
{
  const u32 idx = static_cast<u8>(instr.r.rd.GetValue());
  const u32* rdValPtr = GetCop0RegPtr(static_cast<Cop0Reg>(idx));
  if (!rdValPtr) [[unlikely]]
    return;

  const u32 rdVal = *rdValPtr;
  LOG_VALUES_1(TinyString::from_format("cop0_{}", idx).c_str(), rdVal, &g_state.pgxp_cop0[idx]);

  // CPU[Rt] = CP0[Rd]
  PGXPValue& prdVal = g_state.pgxp_cop0[idx];
  prdVal.Validate(rdVal);

  PGXPValue& prtVal = GetRtValue(instr);
  prtVal = prdVal;
  prtVal.value = rdVal;
}

void CPU::PGXP::CPU_MTC0(Instruction instr, u32 rtVal)
{
  LOG_VALUES_C1(instr.r.rt.GetValue(), rtVal);

  // CP0[Rd] = CPU[Rt]
  PGXPValue& prtVal = ValidateAndGetRtValue(instr, rtVal);
  PGXPValue& prdVal = g_state.pgxp_cop0[static_cast<u8>(instr.r.rd.GetValue())];
  prdVal = prtVal;
  prdVal.value = rtVal;
}
