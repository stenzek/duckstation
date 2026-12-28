#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: PolyForm-Strict-1.0.0

"""Reads PGXP traces from duckstation-regtest -pgxptrace, which needs a build with ENABLE_PGXP_TRACING.

  compare  Compares the vertices of two versions, and how far both are from their native positions.
  origins  Lists which instructions wrote the misplaced vertices. Needs a trace with -pgxptracevalues.

A precise position is normally within a pixel of the native one. Further away is usually a bug, but not always, the
native one can also be the imprecise one after calculations with rounded values.

Each vertex which the GPU looks up is written as:
  VTX <address> <native value> <native x> <native y> <status> <precise x> <precise y> <precise z> F<frame>
The status is one of:
  OK         Precise position with depth. Usually straight from the GTE, but halfword stores also reset TAINT to this.
  TAINT      Changed by the CPU since, the depth may be approximate.
  NOZ        Precise position without depth, usually 2D.
  CACHE      Precise position from the vertex cache, without depth.
  INVALID    Not tracked, the native position is used.
  STALE      Memory was changed without PGXP noticing, the native position is used.
  TOLERANCE  Too far from the native position for the tolerance setting, the native position is used.
  NOPTR      Not in RAM or the scratchpad, the native position is used.
"""

import argparse
from collections import Counter, OrderedDict, namedtuple

Vertex = namedtuple("Vertex", "address value native_x native_y status x y z frame")

# Which position is drawn for a status, all others use the native one.
PRECISE = "precise"
PRECISE_WITHOUT_DEPTH = "precise without depth"
NATIVE = "native"
POSITION_KINDS = {"OK": PRECISE, "TAINT": PRECISE, "NOZ": PRECISE_WITHOUT_DEPTH, "CACHE": PRECISE_WITHOUT_DEPTH}

RAM_REGION_SIZE = 0x800000
DEFAULT_RAM_SIZE = 0x200000

MAX_EXAMPLES = 8
MAX_ORIGINS = 12


def parse_vertex(line):
    fields = line.split()[1:]
    return Vertex(address=int(fields[0], 16), value=fields[1], native_x=int(fields[2]), native_y=int(fields[3]),
                  status=fields[4], x=float(fields[5]), y=float(fields[6]), z=float(fields[7]),
                  frame=int(fields[8][1:]))


def position_kind(vertex):
    return POSITION_KINDS.get(vertex.status, NATIVE)


def normalize_address(address, ram_size):
    """Makes all addresses of the same word equal, RAM is also visible uncached and mirrored."""
    physical = address & 0x1FFFFFFC
    if physical >= RAM_REGION_SIZE:
        return physical  # Scratchpad or hardware registers.

    return physical & (ram_size - 1)


def wrap_coordinate(coordinate):
    """Same as TruncateVertexPosition(), only the lower 11 bits are drawn, games can keep other things in the rest."""
    integer = int(coordinate)
    return (integer + 1024) % 2048 - 1024 + (coordinate - integer)


def native_offset(vertex):
    """Returns how far the vertex is drawn from its native position, as X and Y."""
    return (wrap_coordinate(vertex.x) - vertex.native_x, wrap_coordinate(vertex.y) - vertex.native_y)


def native_distance(vertex):
    return max(abs(offset) for offset in native_offset(vertex))


def read_frames(path, first_frame, last_frame):
    """Returns a list of vertices for each frame number."""
    frames = OrderedDict()
    with open(path, errors="replace") as f:
        for line in f:
            if not line.startswith("VTX"):
                continue

            vertex = parse_vertex(line)
            if first_frame <= vertex.frame <= last_frame:
                frames.setdefault(vertex.frame, []).append(vertex)

    return frames


def have_same_polygons(vertices1, vertices2):
    """Polygons can differ when PGXP changes which ones the game culls, vertices can't be matched then."""
    positions1 = [(vertex.value, vertex.native_x, vertex.native_y) for vertex in vertices1]
    positions2 = [(vertex.value, vertex.native_x, vertex.native_y) for vertex in vertices2]
    return positions1 == positions2


def describe_distances(vertices, limit):
    distances = [native_distance(vertex) for vertex in vertices]
    mean = sum(distances) / len(distances)
    over = sum(distance > limit for distance in distances)
    return f"mean {mean:.2f}, max {max(distances):.1f}, {over} over {limit:g} pixels"


def describe_position(vertex):
    if position_kind(vertex) == NATIVE:
        return f"{vertex.status}, native"

    return f"{vertex.status} {vertex.x:.4f} {vertex.y:.4f} {vertex.z:.2f}"


def has_changed(before, after):
    if position_kind(before) == NATIVE and position_kind(after) == NATIVE:
        return False

    return describe_position(before) != describe_position(after)


def compare(args):
    frames1 = read_frames(args.before, args.first, args.last)
    frames2 = read_frames(args.after, args.first, args.last)

    changed = []
    num_vertices = 0
    num_frames = 0
    num_different_frames = 0
    for frame in sorted(frames1.keys() & frames2.keys()):
        if not have_same_polygons(frames1[frame], frames2[frame]):
            num_different_frames += 1
            continue

        num_frames += 1
        num_vertices += len(frames1[frame])
        changed += [(before, after) for before, after in zip(frames1[frame], frames2[frame])
                    if has_changed(before, after)]

    print(f"{len(changed)} of {num_vertices} vertices in {num_frames} frames changed")
    if num_different_frames > 0:
        print(f"{num_different_frames} frames have different polygons and were skipped")
    for path, frames, other_frames in ((args.before, frames1, frames2), (args.after, frames2, frames1)):
        num_missing = len(frames.keys() - other_frames.keys())
        if not frames:
            print(f"{path} has no vertices")
        elif num_missing > 0:
            print(f"{num_missing} frames are only in {path} and were skipped")

    kinds = Counter((position_kind(before), position_kind(after)) for before, after in changed)
    for (kind_before, kind_after), count in kinds.items():
        if kind_before != kind_after:
            print(f"{count} vertices went from {kind_before} to {kind_after}")

    # Positions which aren't drawn can be anything, their distance says nothing.
    measured = [(before, after) for before, after in changed
                if position_kind(before) != NATIVE and position_kind(after) != NATIVE]
    if measured:
        print(f"Distance from native of the {len(measured)} vertices which are precise in both:")
        print("  Before: " + describe_distances([before for before, _ in measured], args.limit))
        print("  After:  " + describe_distances([after for _, after in measured], args.limit))

    for before, after in changed[:MAX_EXAMPLES]:
        print(f"  Frame {before.frame}, {before.address:08X}, native {before.native_x} {before.native_y}: "
              f"{describe_position(before)} -> {describe_position(after)}")


def find_origins(args):
    ram_size = DEFAULT_RAM_SIZE
    last_store = {}
    num_vertices = Counter()
    num_misplaced = Counter()
    examples = {}

    with open(args.log, errors="replace") as f:
        for line in f:
            if line.startswith("RAM"):
                ram_size = int(line.split()[1], 16)
                continue

            if line.startswith("VTX"):
                vertex = parse_vertex(line)
                if position_kind(vertex) == NATIVE:
                    continue

                store = last_store.get(normalize_address(vertex.address, ram_size), "")
                origin = store[:8] if store else "(before the log)"
                num_vertices[origin] += 1
                if native_distance(vertex) > args.limit:
                    num_misplaced[origin] += 1
                    examples.setdefault(origin, (vertex, store))
                continue

            address_pos = line.find(" addr=")
            if address_pos >= 0:
                address = int(line[address_pos + 6:address_pos + 14], 16)
                last_store[normalize_address(address, ram_size)] = line.strip()

    print(f"{sum(num_misplaced.values())} of {sum(num_vertices.values())} vertices are over {args.limit:g} pixels "
          "from native")
    for origin, count in num_misplaced.most_common(MAX_ORIGINS):
        vertex, store = examples[origin]
        offset_x, offset_y = native_offset(vertex)
        print(f"{origin}: {count} of the {num_vertices[origin]} vertices it wrote")
        print(f"  Off by {offset_x:.1f} {offset_y:.1f}, native {vertex.native_x} {vertex.native_y}: "
              f"{describe_position(vertex)}")
        if store:
            print(f"  {store}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)

    compare_parser = commands.add_parser("compare", help="compare the vertices of two versions")
    compare_parser.add_argument("before")
    compare_parser.add_argument("after")
    compare_parser.add_argument("-first", type=int, default=0, help="first frame to compare")
    compare_parser.add_argument("-last", type=int, default=0xFFFFFFFF, help="last frame to compare")
    compare_parser.add_argument("-limit", type=float, default=2.0, help="distance to count as misplaced, default: 2")
    compare_parser.set_defaults(function=compare)

    origins_parser = commands.add_parser("origins", help="find the code which wrote misplaced vertices")
    origins_parser.add_argument("log")
    origins_parser.add_argument("-limit", type=float, default=4.0, help="distance to count as misplaced, default: 4")
    origins_parser.set_defaults(function=find_origins)

    args = parser.parse_args()
    args.function(args)


if __name__ == "__main__":
    main()
