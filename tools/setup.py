#!/usr/bin/env python3
"""One-step setup: extract your disc, verify it, and run the recompiler.

Usage: py tools/setup.py "<path to Destruction Derby 2 (USA, Canada).cue>"

Outputs (all under build/, which is git-ignored):
  build/disc/      ISO9660 files from track 1
  build/dirinfo/   unpacked DIRINFO archive (overlays, level data)
  build/gen/       recompiled C sources
"""
import hashlib
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# SHA-1 of SCUS_943.50 on the Redump dump this project was developed against.
KNOWN_EXE_SHA1 = None


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    cue = sys.argv[1]
    text = open(cue, encoding="latin-1").read()
    m = re.search(r'FILE\s+"([^"]+)"\s+BINARY\s+TRACK\s+01\s+MODE2/2352', text, re.S)
    if not m:
        sys.exit("track 1 must be MODE2/2352 (raw BIN/CUE dump)")
    track1 = os.path.join(os.path.dirname(cue), m.group(1))
    build = os.path.join(ROOT, "build")
    root = os.path.join(build, "extract")
    py = [sys.executable, "-I"]
    subprocess.check_call(py + [os.path.join(HERE, "psxiso.py"), track1, "extract", os.path.join(root, "disc")])
    exe = os.path.join(root, "disc", "SCUS_943.50")
    if not os.path.exists(exe):
        sys.exit("SCUS_943.50 not found: this project targets the NTSC-U release (SCUS-94350)")
    sha = hashlib.sha1(open(exe, "rb").read()).hexdigest()
    print("SCUS_943.50 sha1", sha)
    if KNOWN_EXE_SHA1 and sha != KNOWN_EXE_SHA1:
        print("warning: executable differs from the known NTSC-U dump; recompiling anyway")
    subprocess.check_call(py + [os.path.join(HERE, "dirinfo.py"), os.path.join(root, "disc", "DIRINFO"),
                                os.path.join(root, "dirinfo"), "--json", os.path.join(root, "dirinfo.json")])
    subprocess.check_call(py + [os.path.join(ROOT, "recomp", "recomp.py"), root, os.path.join(build, "gen")])
    print("\nnext:\n  cmake -G Ninja -B build/bin -DCMAKE_BUILD_TYPE=Release\n  ninja -C build/bin")


if __name__ == "__main__":
    main()
