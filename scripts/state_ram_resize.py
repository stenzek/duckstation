#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

"""Change the RAM size of a DuckStation save state, e.g. 2 MB to 8 MB.

Growing appends zeros after the existing RAM, as expanded memory starts out
cleared. With 2 MB the whole 8 MB window mirrors RAM, so a game may keep its
stack near 807FFFFF. The top of the old RAM (--mirror KB) is therefore also
copied to the top of the new RAM. The rest stays zero, so patches that check
for a zero word in place of a 2 MB mirror still install. Shrinking drops
everything above the new size. Nothing else in the state is modified.

    state_ram_resize.py input.sav output.sav [--size 8] [--mirror 256]
"""

import argparse
import struct
from compression import zstd

# SAVE_STATE_HEADER (src/core/save_state_version.h): magic, version, title[128], serial[32], then u32 fields.
MAGIC = 0x43435544
FIELDS_OFFSET = 8 + 128 + 32
DATA_COMPRESSION, DATA_COMPRESSED_SIZE, DATA_UNCOMPRESSED_SIZE, OFFSET_TO_DATA = 8, 9, 10, 11
ZSTD = 2

# Bus::DoState: u32 RAM size, five access time records (60 bytes), RAM, MEMCTRL (9 u32), RAM_SIZE register.
TIMINGS_SIZE = 60
MEMCTRL_SIZE = 9 * 4
RAM_SIZE_REGISTERS = (0xB88, 0x888)  # 8 MB and 2 MB window


def find_ram(data, size):
    """Return the offset of the RAM size field, checked against the RAM_SIZE register after RAM."""
    found = []
    key = struct.pack('<I', size)
    p = data.find(key)
    while p >= 0:
        reg = p + 4 + TIMINGS_SIZE + size + MEMCTRL_SIZE
        if reg + 4 <= len(data) and struct.unpack_from('<I', data, reg)[0] in RAM_SIZE_REGISTERS:
            found.append(p)
        p = data.find(key, p + 1)
    if len(found) != 1:
        raise SystemExit(f'Could not locate RAM uniquely ({len(found)} candidates)')
    return found[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('input')
    parser.add_argument('output')
    parser.add_argument('--size', type=int, choices=(2, 8), default=8, help='new RAM size in MB')
    parser.add_argument('--mirror', type=int, default=256,
                        help='KB at the top of RAM to copy to the top of the new RAM when growing')
    args = parser.parse_args()

    raw = bytearray(open(args.input, 'rb').read())
    if struct.unpack_from('<I', raw)[0] != MAGIC:
        raise SystemExit('Not a DuckStation save state')
    fields = list(struct.unpack_from('<12I', raw, FIELDS_OFFSET))
    if fields[DATA_COMPRESSION] != ZSTD:
        raise SystemExit(f'Unsupported data compression type {fields[DATA_COMPRESSION]}')
    offset = fields[OFFSET_TO_DATA]
    if offset + fields[DATA_COMPRESSED_SIZE] != len(raw):
        raise SystemExit('State data is not at the end of the file')
    data = zstd.decompress(bytes(raw[offset:]))

    new_size = args.size << 20
    for old_size in (2 << 20, 8 << 20):
        try:
            p = find_ram(data, old_size)
            break
        except SystemExit:
            continue
    else:
        raise SystemExit('Could not locate RAM in the state')
    if old_size == new_size:
        raise SystemExit(f'State already has {args.size} MB of RAM')

    ram = p + 4 + TIMINGS_SIZE
    body = bytearray(data[ram:ram + min(old_size, new_size)] + bytes(max(new_size - old_size, 0)))
    mirror = min(args.mirror << 10, old_size)
    if new_size > old_size and mirror:
        body[new_size - mirror:] = data[ram + old_size - mirror:ram + old_size]
    data = data[:p] + struct.pack('<I', new_size) + data[p + 4:ram] + bytes(body) + data[ram + old_size:]

    compressed = zstd.compress(data)
    fields[DATA_COMPRESSED_SIZE] = len(compressed)
    fields[DATA_UNCOMPRESSED_SIZE] = len(data)
    struct.pack_into('<12I', raw, FIELDS_OFFSET, *fields)
    open(args.output, 'wb').write(bytes(raw[:offset]) + compressed)
    print(f'{args.output}: {old_size >> 20} MB -> {args.size} MB, top {mirror >> 10} KB mirrored')


if __name__ == '__main__':
    main()
