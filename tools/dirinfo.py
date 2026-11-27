#!/usr/bin/env python3
"""Unpack Destruction Derby 2's DIRINFO archive.

Table: 24-byte records {char name[16]; u32 loc; u32 size}, terminated by a
zero name. loc >> 16 is the sector (2048 bytes) offset inside DIRINFO; the
low 16 bits are a per-entry flag/hint word kept for reference.

Usage: dirinfo.py <DIRINFO> <out_dir> [--json manifest.json]
"""
import json
import os
import struct
import sys


def entries(data):
    i = 0
    while True:
        name = data[i:i + 16].split(b"\0")[0]
        if not name:
            break
        loc, size = struct.unpack_from("<II", data, i + 16)
        yield name.decode("ascii"), loc, size
        i += 24


def main():
    src, out = sys.argv[1], sys.argv[2]
    data = open(src, "rb").read()
    manifest = []
    for name, loc, size in entries(data):
        off = (loc >> 16) * 2048
        blob = data[off:off + size]
        path = os.path.join(out, *name.split("\\"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(blob)
        manifest.append({"name": name, "sector": loc >> 16, "hint": loc & 0xFFFF,
                         "size": size, "short": len(blob) != size})
    if "--json" in sys.argv:
        with open(sys.argv[sys.argv.index("--json") + 1], "w") as f:
            json.dump(manifest, f, indent=1)
    print(f"unpacked {len(manifest)} entries")


if __name__ == "__main__":
    main()
