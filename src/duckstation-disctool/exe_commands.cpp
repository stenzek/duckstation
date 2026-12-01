// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "disctool.h"

#include "core/bios.h"
#include "core/cpu_disasm.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/elf_file.h"
#include "util/symbol_file.h"

#include "common/align.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/small_string.h"

#include "fmt/format.h"

#include <algorithm>
#include <cstring>

namespace DiscTool {

namespace {

struct ELFSection
{
  const char* name;
  ELFFile::Elf32_Shdr header;
  std::span<const u8> data;
};

} // namespace

static std::optional<std::vector<u8>> ConvertToELF(const BIOS::PSEXEHeader& header, std::span<const u8> exe,
                                                   Error* error);
static bool PrintDisassembly(const Args& args, const BIOS::PSEXEHeader& header, std::span<const u8> code, Error* error);
static void PrintStrings(const BIOS::PSEXEHeader& header, std::span<const u8> code, u32 min_length);
static bool ExeCommand(const Args& args, Error* error);

static constexpr std::array s_exe_options = {
  Option{"-image", "image", "read from a disc image, the boot executable is used if there is no file"},
  Option{"-disasm", nullptr, "disassemble"},
  Option{"-start", "address", "first address to disassemble"},
  Option{"-count", "n", "number of instructions to disassemble"},
  Option{"-symbols", "file", "symbol file for disassembly"},
  Option{"-strings", nullptr, "display strings"},
  Option{"-min", "n", "minimum string length, defaults to 6"},
  Option{"-elf", "file", "convert to ELF, for other tools"},
  FORCE_OPTION,
};

static constexpr Command s_exe_commands[] = {
  {"exe", "[file]", "Displays, disassembles or converts PS-EXE executables", 0, 1, s_exe_options, &ExeCommand},
};

const std::span<const Command> g_exe_commands = s_exe_commands;

} // namespace DiscTool

std::optional<std::vector<u8>> DiscTool::ConvertToELF(const BIOS::PSEXEHeader& header, std::span<const u8> exe,
                                                      Error* error)
{
  // Keep in sync with psx_exe_to_elf.py. The payload becomes one writable/executable section.
  static constexpr u32 SHT_MIPS_REGINFO = 0x70000006;
  static constexpr u32 SHF_WRITE = 1;
  static constexpr u32 SHF_EXECINSTR = 4;
  static constexpr u16 SHN_ABS = 0xFFF1;
  static constexpr u32 PF_X = 1;
  static constexpr u32 PF_W = 2;
  static constexpr u32 PF_R = 4;
  static constexpr u32 EF_MIPS_NOREORDER_O32 = 0x1001;
  static constexpr u8 SYMBOL_GLOBAL_NOTYPE = 0x10;
  static constexpr u8 SYMBOL_GLOBAL_FUNC = 0x12;

  struct Symbol
  {
    u32 name;
    u32 value;
    u32 size;
    u8 info;
    u8 other;
    u16 section;
  };
  static_assert(sizeof(Symbol) == 16);

  const u64 payload_end = static_cast<u64>(header.load_address) + header.file_size;
  const u64 bss_end = static_cast<u64>(header.memfill_start) + header.memfill_size;
  if (header.file_size == 0 || header.file_size > (exe.size() - sizeof(header)))
  {
    Error::SetStringFmt(error, "Invalid payload size {}, {} bytes are available", header.file_size,
                        exe.size() - sizeof(header));
    return std::nullopt;
  }
  if (payload_end > 0x100000000ULL || bss_end > 0x100000000ULL)
  {
    Error::SetStringView(error, "Payload or zero-fill range wraps the 32-bit address space");
    return std::nullopt;
  }

  std::vector<ELFSection> sections;
  const auto add_section = [&sections](const char* name, u32 type, u32 flags, u32 address, u32 size,
                                       std::span<const u8> data, u32 alignment, u32 entry_size) {
    ELFSection& section = sections.emplace_back();
    section.name = name;
    section.header.sh_type = type;
    section.header.sh_flags = flags;
    section.header.sh_addr = address;
    section.header.sh_size = size;
    section.header.sh_addralign = alignment;
    section.header.sh_entsize = entry_size;
    section.data = data;
    return &section;
  };

  add_section(".text", ELFFile::SHT_PROGBITS, SHF_WRITE | ELFFile::SHF_ALLOC | SHF_EXECINSTR, header.load_address,
              header.file_size, exe.subspan(sizeof(header), header.file_size), 1, 0);

  // Memory is cleared before the payload is loaded, so the payload takes precedence.
  const u64 bss_ranges[2][2] = {
    {header.memfill_start, std::min<u64>(bss_end, header.load_address)},
    {std::max<u64>(header.memfill_start, payload_end), bss_end},
  };
  bool has_bss = false;
  for (const auto& [start, end] : bss_ranges)
  {
    if (start >= end)
      continue;

    add_section(has_bss ? ".bss.1" : ".bss", ELFFile::SHT_NOBITS, SHF_WRITE | ELFFile::SHF_ALLOC,
                static_cast<u32>(start), static_cast<u32>(end - start), {}, 1, 0);
    has_bss = true;
  }

  const std::array<u32, 6> reginfo = {0, 0, 0, 0, 0, header.initial_gp};
  add_section(".reginfo", SHT_MIPS_REGINFO, 0, 0, sizeof(reginfo),
              std::span<const u8>(reinterpret_cast<const u8*>(reginfo.data()), sizeof(reginfo)), sizeof(u32),
              sizeof(reginfo));
  add_section(".psx_exe_header", ELFFile::SHT_PROGBITS, 0, 0, sizeof(header), exe.first(sizeof(header)), 1, 0);

  const auto add_string = [](std::vector<u8>& table, std::string_view str) {
    const u32 offset = static_cast<u32>(table.size());
    table.insert(table.end(), str.begin(), str.end());
    table.push_back(0);
    return offset;
  };

  std::vector<u8> symbol_names(1);
  std::vector<Symbol> symbols(1);
  const auto add_symbol = [&](std::string_view name, u32 value, u8 info, u16 section) {
    symbols.push_back(Symbol{add_string(symbol_names, name), value, 0, info, 0, section});
  };
  add_symbol("_start", header.initial_pc, SYMBOL_GLOBAL_FUNC,
             (header.initial_pc >= header.load_address && header.initial_pc < payload_end) ? u16(1) : SHN_ABS);
  add_symbol("_gp", header.initial_gp, SYMBOL_GLOBAL_NOTYPE, SHN_ABS);
  if (header.initial_sp_base != 0)
    add_symbol("__initial_sp", header.initial_sp_base + header.initial_sp_offset, SYMBOL_GLOBAL_NOTYPE, SHN_ABS);

  add_section(".strtab", ELFFile::SHT_STRTAB, 0, 0, static_cast<u32>(symbol_names.size()), symbol_names, 1, 0);
  const u32 strtab_index = static_cast<u32>(sections.size());
  const std::span<const u8> symbol_data(reinterpret_cast<const u8*>(symbols.data()), symbols.size() * sizeof(Symbol));
  ELFSection* const symtab = add_section(".symtab", ELFFile::SHT_SYMTAB, 0, 0, static_cast<u32>(symbol_data.size()),
                                         symbol_data, sizeof(u32), sizeof(Symbol));
  symtab->header.sh_link = strtab_index;
  symtab->header.sh_info = 1; // first global symbol

  std::vector<u8> section_names(1);
  for (ELFSection& section : sections)
    section.header.sh_name = add_string(section_names, section.name);
  const u32 shstrtab_name = add_string(section_names, ".shstrtab");
  add_section(".shstrtab", ELFFile::SHT_STRTAB, 0, 0, static_cast<u32>(section_names.size()), section_names, 1, 0)
    ->header.sh_name = shstrtab_name;

  const u32 num_segments = static_cast<u32>(std::ranges::count_if(
    sections, [](const ELFSection& it) { return (it.header.sh_flags & ELFFile::SHF_ALLOC) != 0; }));
  std::vector<u8> ret(sizeof(ELFFile::Elf32_Ehdr) + num_segments * sizeof(ELFFile::Elf32_Phdr));
  for (ELFSection& section : sections)
  {
    ret.resize(Common::AlignUpPow2(ret.size(), static_cast<size_t>(section.header.sh_addralign)));
    section.header.sh_offset = static_cast<u32>(ret.size());
    ret.insert(ret.end(), section.data.begin(), section.data.end());
  }

  // Starts with a null section.
  ret.resize(Common::AlignUpPow2(ret.size(), sizeof(u32)));
  const u32 section_table_offset = static_cast<u32>(ret.size());
  ret.resize(ret.size() + (sections.size() + 1) * sizeof(ELFFile::Elf32_Shdr));

  u32 segment_index = 0;
  for (size_t i = 0; i < sections.size(); i++)
  {
    const ELFFile::Elf32_Shdr& shdr = sections[i].header;
    std::memcpy(&ret[section_table_offset + (i + 1) * sizeof(shdr)], &shdr, sizeof(shdr));
    if (!(shdr.sh_flags & ELFFile::SHF_ALLOC))
      continue;

    ELFFile::Elf32_Phdr phdr = {};
    phdr.p_type = ELFFile::PT_LOAD;
    phdr.p_offset = shdr.sh_offset;
    phdr.p_vaddr = shdr.sh_addr;
    phdr.p_paddr = shdr.sh_addr;
    phdr.p_filesz = (shdr.sh_type == ELFFile::SHT_NOBITS) ? 0 : shdr.sh_size;
    phdr.p_memsz = shdr.sh_size;
    phdr.p_flags = PF_R | ((shdr.sh_flags & SHF_WRITE) ? PF_W : 0) | ((shdr.sh_flags & SHF_EXECINSTR) ? PF_X : 0);
    phdr.p_align = shdr.sh_addralign;
    std::memcpy(&ret[sizeof(ELFFile::Elf32_Ehdr) + (segment_index++) * sizeof(phdr)], &phdr, sizeof(phdr));
  }

  ELFFile::Elf32_Ehdr ehdr = {};
  static constexpr std::array<u8, 7> ident = {0x7F, 'E', 'L', 'F', 1, 1, 1}; // 32-bit, little endian, version 1
  std::ranges::copy(ident, ehdr.e_ident);
  ehdr.e_type = ELFFile::ET_EXEC;
  ehdr.e_machine = ELFFile::EM_MIPS;
  ehdr.e_version = 1;
  ehdr.e_entry = header.initial_pc;
  ehdr.e_phoff = sizeof(ELFFile::Elf32_Ehdr);
  ehdr.e_shoff = section_table_offset;
  ehdr.e_flags = EF_MIPS_NOREORDER_O32;
  ehdr.e_ehsize = sizeof(ELFFile::Elf32_Ehdr);
  ehdr.e_phentsize = sizeof(ELFFile::Elf32_Phdr);
  ehdr.e_phnum = static_cast<u16>(num_segments);
  ehdr.e_shentsize = sizeof(ELFFile::Elf32_Shdr);
  ehdr.e_shnum = static_cast<u16>(sections.size() + 1);
  ehdr.e_shstrndx = static_cast<u16>(sections.size());
  std::memcpy(ret.data(), &ehdr, sizeof(ehdr));
  return ret;
}

bool DiscTool::PrintDisassembly(const Args& args, const BIOS::PSEXEHeader& header, std::span<const u8> code,
                                Error* error)
{
  SymbolFile::SymbolList symbols;
  if (args.Has("-symbols"))
  {
    if (!SymbolFile::Load(std::string(args.Get("-symbols")).c_str(), &symbols, error))
      return false;

    SymbolFile::SortSymbols(&symbols);
  }

  const u32 code_size = static_cast<u32>(code.size());
  u32 start = header.load_address;
  if (!args.GetNumber("-start", &start, error))
    return false;

  const u32 start_offset = start - header.load_address;
  if (start_offset >= code_size || (start % sizeof(u32)) != 0)
  {
    Error::SetStringFmt(error, "Address 0x{:08X} is not in the executable, or not aligned", start);
    return false;
  }

  u32 count = (code_size - start_offset) / sizeof(u32);
  const u32 max_count = count;
  if (!args.GetNumber("-count", &count, error))
    return false;

  count = std::min(count, max_count);
  for (u32 i = 0; i < count; i++)
  {
    const u32 pc = start + i * sizeof(u32);
    u32 bits;
    std::memcpy(&bits, &code[start_offset + i * sizeof(u32)], sizeof(bits));

    for (const SymbolFile::Symbol& symbol : SymbolFile::GetSymbolsAtAddress(symbols, pc))
      Print("\n{}:\n", ToPrintable(symbol.name));

    SmallString text;
    CPU::DisassembleInstruction(&text, pc, bits);

    // j and jal
    const u32 op = bits >> 26;
    if (op == 2 || op == 3)
    {
      const u32 target = ((pc + 4) & 0xF0000000u) | ((bits & 0x03FFFFFFu) << 2);
      if (const SymbolFile::Symbol* symbol = SymbolFile::FindSymbol(symbols, target))
        text.append_format(" ; {}", ToPrintable(symbol->name));
    }

    Print("{:08X}: {:08X}  {}\n", pc, bits, text);
  }

  return true;
}

void DiscTool::PrintStrings(const BIOS::PSEXEHeader& header, std::span<const u8> code, u32 min_length)
{
  size_t start = 0;
  for (size_t i = 0; i <= code.size(); i++)
  {
    if (i < code.size() && ((code[i] >= 0x20 && code[i] < 0x7F) || code[i] == '\t'))
      continue;

    if (i > start && (i - start) >= min_length)
    {
      Print("{:08X}: {}\n", header.load_address + static_cast<u32>(start),
            std::string_view(reinterpret_cast<const char*>(&code[start]), i - start));
    }

    start = i + 1;
  }
}

bool DiscTool::ExeCommand(const Args& args, Error* error)
{
  std::vector<u8> data;
  std::string name;
  if (!args.positional.empty())
  {
    name = args.positional[0];
    if (!ReadInputFile(args, name, &data, error))
      return false;
  }
  else
  {
    if (!args.Has("-image"))
    {
      Error::SetStringView(error, "A file or -image is required.");
      return false;
    }

    Disc disc;
    if (!OpenDisc(args, std::string(args.Get("-image")), &disc, error))
      return false;

    if (!System::ReadExecutableFromImage(disc.image.get(), &name, &data))
    {
      Error::SetStringView(error, "Failed to read boot executable.");
      return false;
    }
  }

  BIOS::PSEXEHeader header;
  if (data.size() < sizeof(header))
  {
    Error::SetStringFmt(error, "'{}' is too small to be an executable.", ToPrintable(name));
    return false;
  }

  std::memcpy(&header, data.data(), sizeof(header));
  if (!BIOS::IsValidPSExeHeader(header, data.size()))
  {
    Error::SetStringFmt(error, "'{}' is not a PS-EXE.", ToPrintable(name));
    return false;
  }

  if (args.Has("-elf"))
  {
    const std::string path(args.Get("-elf"));
    const std::optional<std::vector<u8>> elf = ConvertToELF(header, data, error);
    if (!elf.has_value() || !PrepareOutputFile(args, path, error) ||
        !FileSystem::WriteAtomicRenamedFile(path, elf.value(), error))
    {
      return false;
    }

    Warn("Wrote {} ({} bytes)", path, elf->size());
  }

  const std::span<const u8> code =
    std::span<const u8>(data).subspan(sizeof(header), std::min<size_t>(header.file_size, data.size() - sizeof(header)));
  if (args.Has("-strings"))
  {
    u32 min_length = 6;
    if (!args.GetNumber("-min", &min_length, error))
      return false;

    PrintStrings(header, code, std::max(min_length, 1u));
  }

  if (args.Has("-disasm"))
    return PrintDisassembly(args, header, code, error);

  if (!args.Has("-strings") && !args.Has("-elf"))
  {
    Print("File:     {} ({} bytes)\n", ToPrintable(name), data.size());
    Print("Region:   {}\n", Settings::GetDiscRegionName(BIOS::GetPSExeDiscRegion(header)));
    Print("PC:       {:08X}\n", header.initial_pc);
    Print("GP:       {:08X}\n", header.initial_gp);
    Print("SP:       {:08X}+{:X}\n", header.initial_sp_base, header.initial_sp_offset);
    Print("Load:     {:08X}-{:08X} ({} bytes)\n", header.load_address, header.load_address + header.file_size,
          header.file_size);
    Print("Fill:     {:08X}, {} bytes\n", header.memfill_start, header.memfill_size);
  }

  return true;
}
