#!/usr/bin/env python3
"""Destruction Derby 2 (NTSC-U, SCUS-94350) static recompiler driver.

Usage: recomp.py <extracted_root> <out_dir> [--report]

<extracted_root> must contain disc/ (ISO files) and dirinfo/ (unpacked DIRINFO),
as produced by tools/setup.py.
"""
import hashlib
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from analyze import Module, analyze           # noqa: E402
from codegen import generate                  # noqa: E402

EXPECTED_SHA1 = {
    # Hashes of the executable from the Redump dump of SCUS-94350.
    # Filled in by tools/setup.py on first run; a mismatch is a warning only.
}


def load_psx_exe(path):
    d = open(path, "rb").read()
    assert d[:8] == b"PS-X EXE", path
    pc, gp, taddr, tsize = struct.unpack_from("<4I", d, 0x10)
    return d[0x800:0x800 + tsize], taddr, pc


def setjmp_continuations(m, stub_addrs):
    """Return addresses after every jal to a setjmp stub."""
    out = set()
    for idx, w in enumerate(m.words):
        if w >> 26 == 3:
            t = 0x80000000 | ((w & 0x3FFFFFF) << 2)
            if t in stub_addrs:
                out.add(m.base + 4 * idx + 8)
    return out


def bios_stubs(m):
    """Find `addiu t2,zero,0xA0/B0/C0; jr t2; addiu t1,zero,N` stubs."""
    stubs = {}
    w = m.words
    for k in range(len(w) - 2):
        a, b, c = w[k], w[k + 1], w[k + 2]
        if (a & 0xFFFFFF00) == 0x240A0000 and (a & 0xFF) in (0xA0, 0xB0, 0xC0) and \
                b == 0x01400008 and (c & 0xFFFF0000) == 0x24090000:
            stubs[m.base + 4 * k] = ((a & 0xFF), c & 0xFFFF)
    return stubs


def build_modules(root):
    main_img, main_base, main_pc = load_psx_exe(os.path.join(root, "disc", "SCUS_943.50"))
    intro_img, intro_base, intro_pc = load_psx_exe(os.path.join(root, "dirinfo", "NTSCINTR.EXE"))
    xtro_img, _, _ = load_psx_exe(os.path.join(root, "dirinfo", "NTSCXTRO.EXE"))

    def blob(n):
        return open(os.path.join(root, "dirinfo", n), "rb").read()

    main = Module("main", main_img, main_base, main_pc)
    main.bios_stubs = bios_stubs(main)
    # Enhancement hooks: runtime/hooks.cpp wraps these functions.
    main.hooks = {
        0x8004F0C0: "hook_frustum_setup",    # computes side/vertical culling planes
        0x8004F2E0: "hook_set_clip_range",   # set near (a0) / far (a1) object clip
        0x80026098: "hook_zones_start",      # race start: load the initial track zones
        0x80026164: "hook_zones_unload_all", # race end: unload every zone
        0x80025908: "hook_zones_update",     # per-frame zone streaming
        0x80025314: "hook_zones_draw",       # draw the scenery objects of loaded zones
        0x80024E90: "hook_object_draw",      # cull + draw cars and other moving objects
        0x800248A0: "hook_race_markers",     # 1ST/2ND/3RD markers over the leading opponents
        0x8002E61C: "hook_particle_draw",    # (particle) smoke / dust sprite: 32-bit offset, true depth
        0x8005B2F8: "hook_prim_arena_init",  # (size) malloc the two primitive arenas
        0x80026750: "hook_ai_controls",      # (car) computer driver: steering + throttle (gameplay.cpp)
        0x80019BF0: "hook_pit_menu",         # (car) one frame of the pit-stop repair menu
        0x8003CAC8: "hook_player_controls",  # (player) pad -> steering / throttle of the player's car
        0x80019810: "hook_camera_update",    # (player) race camera for the frame (gameplay.cpp: look back)
        0x8003CAE8: "hook_car_physics",      # (car) car physics: grip / drive by surface (gameplay.cpp: sand)
        0x8003E724: "hook_car_slide_stop",   # (car) low-speed slide stop, by surface grip (gameplay.cpp: sand)
        0x8003FE3C: "hook_hud_speed",       # player's HUD speed (mph) -> 0x8009568C (gameplay.cpp: km/h)
    }

    frontend = Module("frontend", blob("FRONTEND.BIN"), 0x801C4000, signature_len=8)
    frontend.hooks = {
        0x801CDCD0: "hook_name_entry",       # (mode, max names) name entry: number the multiplayer prompt
    }

    mods = [
        main,
        frontend,
        Module("results", blob("RESULTS.BIN"), 0x801C4000, signature_len=8),
        Module("general", blob("GENERAL.BIN"), 0x801E0000, signature_len=8),
        Module("intro", intro_img, intro_base, intro_pc),
        Module("xtro", xtro_img, intro_base, intro_pc),
    ]
    for m in mods:
        m.sig_off = 0
    # The FMV players are identical except for the stream file name at +0x68
    # (rewritten at runtime) and one frame-count immediate in code at +0x1AA4,
    # which is never modified, so that instruction is the signature.
    mods[-2].sig_off = mods[-1].sig_off = 0x1AA4
    mods[-2].signature_len = mods[-1].signature_len = 4

    # setjmp continuations: the interrupt "custom exit" re-enters code at the
    # instruction after a jal to the BIOS setjmp stub, so those addresses must
    # be function entries. Overlays call the main executable's stubs; the FMV
    # players carry their own.
    setjmp = set()
    for m in mods:
        setjmp |= {a for a, (t, n) in bios_stubs(m).items() if t == 0xA0 and n == 0x13}
    for m in mods:
        m.extra |= setjmp_continuations(m, setjmp)
        m.strong |= m.extra
    return mods


def report(mods):
    out = {}
    for m in mods:
        n_ins = sum(len(f.addrs) for f in m.funcs.values())
        unres = sorted({a for f in m.funcs.values() for a in f.unresolved_jr})
        inval = sorted({a for f in m.funcs.values() for a in f.invalid})
        tables = sum(len(f.tables) for f in m.funcs.values())
        out[m.name] = {
            "functions": len(m.funcs), "instructions": n_ins,
            "image_bytes": len(m.image), "jump_tables": tables,
            "unresolved_jr": [f"{a:08x}" for a in unres],
            "invalid_paths": [f"{a:08x}" for a in inval][:200],
        }
        print(f"{m.name:9s} funcs={len(m.funcs):5d} insns={n_ins:6d} "
              f"tables={tables:3d} unresolved_jr={len(unres):3d} invalid={len(inval):3d}")
    return out


def main():
    root, outdir = sys.argv[1], sys.argv[2]
    mods = build_modules(root)
    analyze(mods)
    intro, xtro = mods[-2], mods[-1]
    diff = [intro.base + i for i, (x, y) in enumerate(zip(intro.image, xtro.image)) if x != y]
    rep = report(mods)
    files = generate(mods, outdir)
    stubs = {f"{a:08x}": [t, n] for a, (t, n) in mods[0].bios_stubs.items()}
    with open(os.path.join(outdir, "recomp_report.json"), "w") as fp:
        json.dump({"modules": rep, "bios_stubs": stubs,
                   "intro_xtro_diff": [f"{a:08x}" for a in diff]}, fp, indent=1)
    print(f"wrote {len(files)} C files to {outdir}")


if __name__ == "__main__":
    main()
