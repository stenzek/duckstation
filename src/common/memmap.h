// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "types.h"

#include <map>
#include <string>

#if defined(_WIN32)

// eww :/ but better than including windows.h
enum class PageProtect : u32
{
  NoAccess = 0x01,         // PAGE_NOACCESS
  ReadOnly = 0x02,         // PAGE_READONLY
  ReadWrite = 0x04,        // PAGE_READWRITE
  ReadExecute = 0x20,      // PAGE_EXECUTE_READ
  ReadWriteExecute = 0x40, // PAGE_EXECUTE_READWRITE
};

#elif defined(__APPLE__)

#include <mach/mach_vm.h>

enum class PageProtect : u32
{
  NoAccess = VM_PROT_NONE,
  ReadOnly = VM_PROT_READ,
  ReadWrite = VM_PROT_READ | VM_PROT_WRITE,
  ReadExecute = VM_PROT_READ | VM_PROT_EXECUTE,
  ReadWriteExecute = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE,
};

#else

#include <sys/mman.h>

enum class PageProtect : u32
{
  NoAccess = PROT_NONE,
  ReadOnly = PROT_READ,
  ReadWrite = PROT_READ | PROT_WRITE,
  ReadExecute = PROT_READ | PROT_EXEC,
  ReadWriteExecute = PROT_READ | PROT_WRITE | PROT_EXEC,
};

#endif

class Error;

namespace MemMap {
/// Returns the size of pages for the current host.
u32 GetRuntimePageSize();

std::string GetFileMappingName(const char* prefix);
void* CreateSharedMemory(const char* name, size_t size, Error* error);
void DeleteSharedMemory(const char* name);
void DestroySharedMemory(void* ptr);
void* MapSharedMemory(void* handle, size_t offset, size_t size);
void UnmapSharedMemory(void* baseaddr, size_t size);
bool MemProtect(void* baseaddr, size_t size, PageProtect mode);

/// Reserves page-aligned address space outside of the heap, without committing memory. Accesses fault until committed.
void* MemReserve(size_t size);

/// Commits memory in a range reserved with MemReserve(), with the specified protection.
bool MemCommit(void* ptr, size_t size, PageProtect mode);

/// Frees memory committed with MemCommit(), but keeps the range reserved. Accesses fault until committed again.
void MemDecommit(void* ptr, size_t size);

#ifdef __linux__

/// Allocates pages for a writable range up front, to avoid page faults when it is first written to.
/// Only a hint, the pages are allocated on first write if it's not supported by the kernel.
void MemPrefault(void* ptr, size_t size);

/// Frees the pages backing a private anonymous range, but keeps it accessible. The contents are reset to zero.
void MemDiscard(void* ptr, size_t size);

#endif

/// Releases address space reserved with MemReserve().
void MemRelease(void* ptr, size_t size);

/// Returns the base address for the current process.
const void* GetBaseAddress();

/// Reserves memory for code in branch range from the base address. Use MemCommit() to make it accessible.
/// On Apple Silicon, the memory is already RWX, and should not be committed or decommitted.
void* AllocateJITMemory(size_t size);

/// Releases memory allocated with AllocateJITMemory().
void ReleaseJITMemory(void* ptr, size_t size);

/// Flushes the instruction cache on the host for the specified range.
/// Only needed outside of X86, X86 has coherent D/I cache.
#if !defined(CPU_ARCH_ARM32) && !defined(CPU_ARCH_ARM64) && !defined(CPU_ARCH_RISCV64)
// clang-format off
ALWAYS_INLINE void FlushInstructionCache(void* address, size_t size) { }
// clang-format on
#else
void FlushInstructionCache(void* address, size_t size);
#endif

} // namespace MemMap

class SharedMemoryMappingArea
{
public:
  SharedMemoryMappingArea();
  ~SharedMemoryMappingArea();

  ALWAYS_INLINE size_t GetSize() const { return m_size; }

  ALWAYS_INLINE u8* BasePointer() const { return m_base_ptr; }
  ALWAYS_INLINE u8* OffsetPointer(size_t offset) const { return m_base_ptr + offset; }

  bool Create(size_t size);
  void Destroy();

  u8* Map(void* file_handle, size_t file_offset, void* map_base, size_t map_size);
  bool Unmap(void* map_base, size_t map_size);

private:
  u8* m_base_ptr = nullptr;
  size_t m_size = 0;
  size_t m_num_mappings = 0;

#ifdef _WIN32
  using PlaceholderMap = std::map<size_t, size_t>;

  PlaceholderMap::iterator FindPlaceholder(size_t page);

  PlaceholderMap m_placeholder_ranges;
#endif
};

/// Read-only mapping of an entire file.
class MappedFile
{
public:
  MappedFile();
  MappedFile(const MappedFile&) = delete;
  ~MappedFile();

  MappedFile& operator=(const MappedFile&) = delete;

  ALWAYS_INLINE bool IsOpen() const { return (m_data != nullptr); }
  ALWAYS_INLINE const u8* GetData() const { return m_data; }
  ALWAYS_INLINE size_t GetSize() const { return m_size; }

  bool Open(const char* path, Error* error);
  void Close();

private:
  const u8* m_data = nullptr;
  size_t m_size = 0;

#ifdef _WIN32
  void* m_file = nullptr; // Kept open to prevent writes while mapped.
#endif
};
