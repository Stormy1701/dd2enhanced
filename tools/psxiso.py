#!/usr/bin/env python3
"""Minimal ISO9660 reader for PS1 MODE2/2352 raw disc images.

Usage:
  psxiso.py <track01.bin> list
  psxiso.py <track01.bin> extract <out_dir>      # Form 1 data (2048-byte user data)
  psxiso.py <track01.bin> cat <path>             # print a file (e.g. SYSTEM.CNF)

Files whose sectors are Mode 2 Form 2 (XA audio / STR video) are extracted
as raw 2336-byte-per-sector streams (subheader + data) with a .raw2336 suffix
next to the cooked copy, so streaming code can be fed the real sector layout.
"""
import os
import struct
import sys

RAW = 2352
USER_OFF = 24          # 12 sync + 4 header + 8 subheader (Mode 2 XA)
FORM1 = 2048


class Disc:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.size = os.path.getsize(path)

    def raw(self, lba):
        self.f.seek(lba * RAW)
        return self.f.read(RAW)

    def sector(self, lba):
        return self.raw(lba)[USER_OFF:USER_OFF + FORM1]

    def is_form2(self, lba):
        sub = self.raw(lba)[16:24]
        return len(sub) == 8 and bool(sub[2] & 0x20)

    def in_track(self, lba):
        # ISO entries can point at CD-DA tracks that live in other .bin files
        return (lba + 1) * RAW <= self.size

    def read(self, lba, length):
        out = bytearray()
        n = (length + FORM1 - 1) // FORM1
        for i in range(n):
            out += self.sector(lba + i)
        return bytes(out[:length])


def parse_dir(disc, lba, size, prefix=""):
    data = disc.read(lba, size)
    pos = 0
    entries = []
    while pos < len(data):
        rlen = data[pos]
        if rlen == 0:
            # skip to next sector boundary
            pos = (pos // FORM1 + 1) * FORM1
            continue
        rec = data[pos:pos + rlen]
        ext_lba = struct.unpack_from("<I", rec, 2)[0]
        ext_len = struct.unpack_from("<I", rec, 10)[0]
        flags = rec[25]
        nlen = rec[32]
        name = rec[33:33 + nlen]
        pos += rlen
        if name in (b"\x00", b"\x01"):
            continue
        name = name.decode("ascii", "replace").split(";")[0]
        full = prefix + "/" + name
        if flags & 2:
            entries.append((full, ext_lba, ext_len, True))
            entries += parse_dir(disc, ext_lba, ext_len, full)
        else:
            entries.append((full, ext_lba, ext_len, False))
    return entries


def walk(disc):
    pvd = disc.sector(16)
    assert pvd[1:6] == b"CD001", "not an ISO9660 volume"
    root = pvd[156:156 + 34]
    lba = struct.unpack_from("<I", root, 2)[0]
    size = struct.unpack_from("<I", root, 10)[0]
    return parse_dir(disc, lba, size)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    disc = Disc(sys.argv[1])
    cmd = sys.argv[2]
    ents = walk(disc)
    if cmd == "list":
        for path, lba, ln, d in ents:
            if d:
                kind = "DIR "
            elif not disc.in_track(lba):
                kind = "CDDA"
            elif ln and disc.is_form2(lba):
                kind = "XA2 "
            else:
                kind = "    "
            print(f"{kind}{lba:7d} {ln:10d}  {path}")
    elif cmd == "cat":
        want = sys.argv[3].upper().lstrip("/")
        for path, lba, ln, d in ents:
            if path.upper().lstrip("/") == want:
                sys.stdout.write(disc.read(lba, ln).decode("ascii", "replace"))
                return
        sys.exit("not found")
    elif cmd == "extract":
        out = sys.argv[3]
        for path, lba, ln, d in ents:
            dst = os.path.join(out, path.lstrip("/"))
            if d:
                os.makedirs(dst, exist_ok=True)
                continue
            if not disc.in_track(lba):
                continue  # CD audio track reference, not data
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if ln and disc.is_form2(lba):
                # XA stream: ISO length counts 2048 per sector
                n = (ln + FORM1 - 1) // FORM1
                with open(dst + ".raw2336", "wb") as o:
                    for i in range(n):
                        o.write(disc.raw(lba + i)[16:16 + 2336])
            with open(dst, "wb") as o:
                o.write(disc.read(lba, ln))
        print(f"extracted {sum(1 for e in ents if not e[3])} files to {out}")


if __name__ == "__main__":
    main()
