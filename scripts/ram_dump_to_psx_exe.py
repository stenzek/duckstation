#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

"""Wrap a RAM dump in a PS-X EXE, to disassemble code as it is in memory.

This includes code which isn't in the boot EXE, e.g. overlays, compressed code
and patches. Dumps can be made with duckstation-regtest. The EXE is only for
analysis, it can't be run, as it covers all of RAM including the kernel.

    duckstation-regtest ... -dump 60:ram:/tmp/ram.bin -- game.chd
    ram_dump_to_psx_exe.py /tmp/ram.bin
    duckstation-disctool exe -disasm -start 0x80012340 -count 100 /tmp/ram.exe

psx_exe_to_elf.py can convert the EXE further, for tools which need an ELF.
"""

import argparse
import struct
import sys
from pathlib import Path

RAM_ADDRESS = 0x80000000
RAM_SIZES = (2 * 1024 * 1024, 8 * 1024 * 1024)

# PSEXEHeader (src/core/bios.h): id, padding, initial PC, initial GP, load address, payload size. The rest can be zero.
HEADER = struct.Struct("<8s8x4I")
HEADER_SIZE = 0x800


def make_exe(ram: bytes) -> bytes:
    header = HEADER.pack(b"PS-X EXE", RAM_ADDRESS, 0, RAM_ADDRESS, len(ram))
    return header.ljust(HEADER_SIZE, b"\0") + ram


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("input", type=Path, help="RAM dump, 2 MB or 8 MB")
    parser.add_argument("-o", "--output", type=Path, help="output EXE (default: input with an .exe suffix)")
    args = parser.parse_args()

    output = args.output or args.input.with_suffix(".exe")
    if output == args.input:
        parser.error("input and output are the same file")

    ram = args.input.read_bytes()
    if len(ram) not in RAM_SIZES:
        parser.error(f"{args.input} is {len(ram)} bytes, a RAM dump should be 2 MB or 8 MB")

    output.write_bytes(make_exe(ram))
    print(f"Wrote {output}, {RAM_ADDRESS:08X}-{RAM_ADDRESS + len(ram):08X}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
