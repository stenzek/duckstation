// SPDX-FileCopyrightText: 2019-2027 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#pragma once

#include "common/types.h"

// Runs code from the ARM64 and RISC-V recompilers on an x64 host, for testing. Only the generated code is simulated,
// functions which it calls run natively. Enabled by the SIMULATE_*_RECOMPILER CMake options.
namespace CPU::RecompilerSimulator {

/// Simulates code starting from entry. Anything outside the code buffer is called as a host function.
/// Only CPU::ExitExecution() leaves the simulator.
[[noreturn]] void Execute(const void* entry, const void* code_start, const void* code_end);

/// Returns the address of the instruction currently being simulated, or nullptr if the host is running its own code.
/// For use in the page fault handler.
void* GetExecutingPC();

/// Abandons the current instruction, and executes it again. The page fault handler may have replaced its code.
[[noreturn]] void RestartInstruction();

} // namespace CPU::RecompilerSimulator
