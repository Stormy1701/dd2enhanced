"""C code generation for analysed MIPS functions.

Generated code targets runtime/recomp.h. Conventions:
  R(n)            GPR n (writes to r0 are never emitted)
  c->hi / c->lo   multiply/divide results
  RD8/RD16/RD32   memory reads, WR8/WR16/WR32 memory writes
  CYC(n)          account n instructions of cycle time
  POLL()          event/IRQ check on loop back-edges
  CALL_DYN(t)     call through the runtime dispatcher (overlays, pointers)
"""
from mips import REG

FUNCS_PER_FILE = 400

# Approximate R3000A timing: instructions hit the i-cache (1 cycle); data has
# no cache so RAM loads stall ~4 extra cycles; mult/div stall when results
# are read (charged up front); GTE commands use their documented latencies.
GTE_CYCLES = {0x01: 15, 0x30: 23, 0x06: 8, 0x0C: 6, 0x10: 8, 0x11: 8, 0x12: 8, 0x13: 19,
              0x14: 13, 0x16: 44, 0x1B: 17, 0x1C: 11, 0x1E: 14, 0x20: 30, 0x28: 5,
              0x29: 8, 0x2A: 17, 0x2D: 5, 0x2E: 6, 0x3D: 5, 0x3E: 5, 0x3F: 39}


def insn_cost(i):
    op = i.op
    if op in ("lb", "lbu", "lh", "lhu", "lw", "lwl", "lwr", "lwc2"):
        return 5
    if op in ("mult", "multu"):
        return 7
    if op in ("div", "divu"):
        return 36
    if op == "cop2":
        return GTE_CYCLES.get(i.func & 0x3F, 8)
    return 1


def fname(module, addr):
    return f"{module}_{addr:08x}"


class Emitter:
    def __init__(self, m, f, local_funcs, global_static):
        self.m = m
        self.f = f
        self.local = local_funcs          # entries in this module
        self.static_ok = global_static    # module may call own funcs directly
        self.out = []

    def w(self, s):
        self.out.append(s)

    # ---- helpers -----------------------------------------------------
    @staticmethod
    def r(n):
        return "0u" if n == 0 else f"R({n})"

    def setr(self, n, expr):
        if n != 0:
            self.w(f"    R({n}) = {expr};")

    def call(self, t):
        if t in self.local:
            return f"{fname(self.m.name, t)}(c);"
        return f"CALL_DYN(0x{t:08x}u);"

    # ---- single instruction (non-control-flow) -----------------------
    def simple(self, i):
        r, op = self.r, i.op
        rs, rt, rd = r(i.rs), r(i.rt), r(i.rd)
        ea = f"({rs} + (uint32_t){i.imm})" if i.imm else rs
        S = self.setr
        if op == "nop":
            return
        if op == "sll":
            S(i.rd, f"{rt} << {i.sa}")
        elif op == "srl":
            S(i.rd, f"{rt} >> {i.sa}")
        elif op == "sra":
            S(i.rd, f"(uint32_t)((int32_t){rt} >> {i.sa})")
        elif op == "sllv":
            S(i.rd, f"{rt} << ({rs} & 31)")
        elif op == "srlv":
            S(i.rd, f"{rt} >> ({rs} & 31)")
        elif op == "srav":
            S(i.rd, f"(uint32_t)((int32_t){rt} >> ({rs} & 31))")
        elif op in ("add", "addu"):
            S(i.rd, f"{rs} + {rt}")
        elif op in ("sub", "subu"):
            S(i.rd, f"{rs} - {rt}")
        elif op == "and":
            S(i.rd, f"{rs} & {rt}")
        elif op == "or":
            S(i.rd, f"{rs} | {rt}")
        elif op == "xor":
            S(i.rd, f"{rs} ^ {rt}")
        elif op == "nor":
            S(i.rd, f"~({rs} | {rt})")
        elif op == "slt":
            S(i.rd, f"(int32_t){rs} < (int32_t){rt}")
        elif op == "sltu":
            S(i.rd, f"{rs} < {rt}")
        elif op in ("addi", "addiu"):
            S(i.rt, f"{rs} + (uint32_t){i.imm}")
        elif op == "slti":
            S(i.rt, f"(int32_t){rs} < {i.imm}")
        elif op == "sltiu":
            S(i.rt, f"{rs} < (uint32_t){i.imm}")
        elif op == "andi":
            S(i.rt, f"{rs} & 0x{i.uimm:x}u")
        elif op == "ori":
            S(i.rt, f"{rs} | 0x{i.uimm:x}u")
        elif op == "xori":
            S(i.rt, f"{rs} ^ 0x{i.uimm:x}u")
        elif op == "lui":
            S(i.rt, f"0x{i.uimm << 16:08x}u")
        elif op == "mfhi":
            S(i.rd, "c->hi")
        elif op == "mflo":
            S(i.rd, "c->lo")
        elif op == "mthi":
            self.w(f"    c->hi = {rs};")
        elif op == "mtlo":
            self.w(f"    c->lo = {rs};")
        elif op == "mult":
            self.w(f"    MULT({rs}, {rt});")
        elif op == "multu":
            self.w(f"    MULTU({rs}, {rt});")
        elif op == "div":
            self.w(f"    DIV({rs}, {rt});")
        elif op == "divu":
            self.w(f"    DIVU({rs}, {rt});")
        elif op == "lb":
            S(i.rt, f"(uint32_t)(int32_t)(int8_t)RD8({ea})")
        elif op == "lbu":
            S(i.rt, f"RD8({ea})")
        elif op == "lh":
            S(i.rt, f"(uint32_t)(int32_t)(int16_t)RD16({ea})")
        elif op == "lhu":
            S(i.rt, f"RD16({ea})")
        elif op == "lw":
            S(i.rt, f"RD32({ea})")
        elif op == "lwl":
            S(i.rt, f"LWL({rt}, {ea})")
        elif op == "lwr":
            S(i.rt, f"LWR({rt}, {ea})")
        elif op == "sb":
            self.w(f"    WR8({ea}, {rt});")
        elif op == "sh":
            self.w(f"    WR16({ea}, {rt});")
        elif op == "sw":
            self.w(f"    WR32({ea}, {rt});")
        elif op == "swl":
            self.w(f"    SWL({ea}, {rt});")
        elif op == "swr":
            self.w(f"    SWR({ea}, {rt});")
        elif op == "lwc2":
            self.w(f"    GTE_LWC2(c, {i.rt}, {ea});")
        elif op == "swc2":
            self.w(f"    GTE_SWC2(c, {i.rt}, {ea});")
        elif op == "mfc2":
            S(i.rt, f"gte_mfc2(c, {i.rd})")
        elif op == "cfc2":
            S(i.rt, f"gte_cfc2(c, {i.rd})")
        elif op == "mtc2":
            self.w(f"    gte_mtc2(c, {i.rd}, {rt});")
        elif op == "ctc2":
            self.w(f"    gte_ctc2(c, {i.rd}, {rt});")
        elif op == "cop2":
            self.w(f"    gte_cmd(c, 0x{i.func:07x}u);")
        elif op == "mfc0":
            S(i.rt, f"cop0_read(c, {i.rd})")
        elif op == "mtc0":
            self.w(f"    cop0_write(c, {i.rd}, {rt});")
        elif op == "rfe":
            self.w("    cop0_rfe(c);")
        elif op == "syscall":
            self.w(f"    c->pc = 0x{i.addr:08x}u; rt_syscall(c);")
        elif op == "break":
            self.w(f"    rt_break(c, 0x{i.addr:08x}u);")
        else:
            self.w(f"    rt_invalid(c, 0x{i.addr:08x}u, 0x{i.word:08x}u);")

    # ---- whole function --------------------------------------------
    def emit(self):
        m, f = self.m, self.f
        name = fname(m.name, f.entry)
        hook = getattr(m, "hooks", {}).get(f.entry)
        if hook:
            # Original body is renamed; the public symbol calls the runtime hook.
            self.w(f"void {name}_orig(CPU* c);")
            self.w(f"void {name}(CPU* c) {{ {hook}(c, {name}_orig); }}")
            name = name + "_orig"
        self.w(f"void {name}(CPU* c) {{")
        self.w("    const uint32_t ra0 = R(31); (void)ra0;")
        self.w(f"    TRACE_ENTRY(0x{f.entry:08x}u);")
        addrs = sorted(f.addrs)
        aset = f.addrs
        # instructions that are delay slots of a preceding control-flow insn
        slot_of = {}
        for a in addrs:
            i = m.insn(a)
            if i.has_delay and (a + 4) in aset:
                slot_of[a + 4] = a
        # block boundaries for cycle accounting
        k = 0
        n = len(addrs)
        emitted_entry_goto = False
        if addrs and addrs[0] != f.entry:
            self.w(f"    goto L_{f.entry:08x};")
            emitted_entry_goto = True
        prev = None
        while k < n:
            a = addrs[k]
            i = m.insn(a)
            if prev is not None and a != prev + 4 and not self._ends_flow(prev):
                # non-contiguous fallthrough (should not happen) -> explicit jump
                self.w(f"    goto L_{prev + 4:08x};")
            is_slot = a in slot_of
            if is_slot and a not in f.labels:
                # emitted together with its branch
                prev = a
                k += 1
                continue
            if a in f.labels:
                self.w(f"L_{a:08x}:")
            # count straight-line instructions up to and including the next
            # control-flow instruction's delay slot
            if a in f.labels or (prev is not None and self._ends_block(prev)) or k == 0:
                cnt = 0
                j = k
                while j < n:
                    ia = m.insn(addrs[j])
                    cnt += insn_cost(ia)
                    if ia.has_delay:
                        if (addrs[j] + 4) in aset:
                            cnt += insn_cost(m.insn(addrs[j] + 4))
                        break
                    if j + 1 < n and addrs[j + 1] in f.labels:
                        break
                    j += 1
                self.w(f"    CYC({cnt});")
            if i.has_delay:
                self.control(i, a + 4 if (a + 4) in aset else None)
                if (a + 4) in f.labels and (a + 4) in aset:
                    # delay slot is also a jump target: emit it standalone
                    # after skipping it on the normal path.
                    if not self._unconditional(i):
                        self.w(f"    goto L_{a + 8:08x};")
                        f.labels.add(a + 8)
                prev = a
                k += 1
                continue
            # load delay: next instruction reads the loaded register
            if i.is_load and i.rt and k + 1 < n and addrs[k + 1] == a + 4 and \
                    (a + 4) not in f.labels:
                nx = m.insn(a + 4)
                if i.rt in nx.reads() and not nx.has_delay and i.op not in ("lwl", "lwr") \
                        and nx.op not in ("lwl", "lwr"):
                    self.w(f"    {{ uint32_t ld_old = R({i.rt});")
                    self.simple(i)
                    self.w(f"      uint32_t ld_new = R({i.rt}); R({i.rt}) = ld_old;")
                    self.simple(nx)
                    if nx.writes() != i.rt:
                        self.w(f"      R({i.rt}) = ld_new; }}")
                    else:
                        self.w("    }")
                    prev = a + 4
                    k += 2
                    continue
            self.simple(i)
            prev = a
            k += 1
        if prev is not None and not self._ends_flow(prev):
            nxt = prev + 4
            if nxt in f.fall_into:
                self.w(f"    {self.call(nxt)} return;")
            else:
                self.w(f"    rt_fell_off(c, 0x{nxt:08x}u); return;")
        # labels referenced but possibly missing (e.g. a+8 after slot labels)
        self.w("}")
        return self.fixup_labels("\n".join(self.out), aset)

    def fixup_labels(self, text, aset):
        import re
        defined = set(re.findall(r"^L_([0-9a-f]{8}):", text, re.M))
        used = set(re.findall(r"goto L_([0-9a-f]{8});", text))
        missing = used - defined
        if missing:
            # place trampolines for targets that ended up without a label
            tramp = []
            for mm in sorted(missing):
                t = int(mm, 16)
                tramp.append(f"L_{mm}: {self.call(t)} return;")
            text = text[:-1] + "\n".join(tramp) + "\n}"
        return text

    def _unconditional(self, i):
        return i.op in ("j", "jr") or (i.op == "beq" and i.rs == 0 and i.rt == 0) or \
            (i.op == "bgez" and i.rs == 0)

    def _ends_flow(self, a):
        """Does control never fall through past address a (a = last emitted insn)?"""
        m = self.m
        if a - 4 >= m.base and m.contains(a - 4):
            p = m.insn(a - 4)
            if p.has_delay and (a - 4) in self.f.addrs and self._unconditional(p):
                return True
        i = m.insn(a)
        if i.has_delay and self._unconditional(i):
            return True
        return False

    def _ends_block(self, a):
        m = self.m
        i = m.insn(a)
        if i.has_delay:
            return True
        if a - 4 >= m.base and m.contains(a - 4) and m.insn(a - 4).has_delay:
            return True
        return False

    def control(self, i, slot_addr):
        m, f = self.m, self.f
        slot = m.insn(slot_addr) if slot_addr is not None else None
        r = self.r

        def emit_slot():
            if slot is not None:
                self.simple(slot)

        op = i.op
        if op == "jal":
            self.w(f"    R(31) = 0x{i.addr + 8:08x}u;")
            emit_slot()
            self.w(f"    {self.call(i.target)}")
            return
        if op == "jalr":
            self.w(f"    {{ uint32_t jt = {r(i.rs)};")
            if i.rd:
                self.w(f"    R({i.rd}) = 0x{i.addr + 8:08x}u;")
            emit_slot()
            self.w("    CALL_DYN(jt); }")
            return
        if op == "j":
            emit_slot()
            t = i.target
            if t in f.tails or t not in f.addrs:
                self.w(f"    {self.call(t)} return;")
            else:
                if t <= i.addr:
                    self.w(f"    POLL_AT(0x{i.addr:08x}u);")
                self.w(f"    goto L_{t:08x};")
            return
        if op == "jr":
            if i.rs == 31:
                emit_slot()
                self.w("    return;")
                return
            self.w(f"    {{ uint32_t jt = {r(i.rs)};")
            emit_slot()
            self.w(f"    POLL_AT(0x{i.addr:08x}u);")
            cases = f.tables.get(i.addr, [])
            if cases:
                self.w("    switch (jt) {")
                for t in sorted(set(cases)):
                    self.w(f"    case 0x{t:08x}u: goto L_{t:08x};")
                self.w("    default: break; }")
            self.w("    if (jt == ra0) return;")
            self.w(f"    JR_DYN(jt, 0x{i.addr:08x}u); return; }}")
            return
        # conditional branches
        if op == "beq":
            cond = f"{r(i.rs)} == {r(i.rt)}"
        elif op == "bne":
            cond = f"{r(i.rs)} != {r(i.rt)}"
        elif op == "blez":
            cond = f"(int32_t){r(i.rs)} <= 0"
        elif op == "bgtz":
            cond = f"(int32_t){r(i.rs)} > 0"
        elif op in ("bltz", "bltzal"):
            cond = f"(int32_t){r(i.rs)} < 0"
        else:  # bgez, bgezal
            cond = f"(int32_t){r(i.rs)} >= 0"
        t = i.target
        link = op.endswith("al")
        self.w(f"    {{ int bc = {cond};")
        if link:
            self.w(f"    R(31) = 0x{i.addr + 8:08x}u;")
        emit_slot()
        if link:
            self.w(f"    if (bc) {self.call(t)} }}")
            return
        if t in f.addrs:
            poll = f" POLL_AT(0x{i.addr:08x}u);" if t <= i.addr else ""
            self.w(f"    if (bc) {{{poll} goto L_{t:08x}; }} }}")
        else:
            self.w(f"    if (bc) {{ {self.call(t)} return; }} }}")


def generate(modules, outdir):
    import os
    os.makedirs(outdir, exist_ok=True)
    decls = []
    tables = []
    files = []
    for m in modules:
        entries = sorted(m.funcs)
        local = set(entries)
        for e in entries:
            decls.append(f"void {fname(m.name, e)}(CPU* c);")
        chunk = []
        part = 0

        def flush():
            nonlocal chunk, part
            if not chunk:
                return
            path = os.path.join(outdir, f"{m.name}_{part:03d}.c")
            with open(path, "w") as fp:
                fp.write('#include "recomp.h"\n#include "funcs.h"\n\n')
                fp.write("\n\n".join(chunk))
                fp.write("\n")
            files.append(path)
            chunk = []
            part += 1

        for e in entries:
            em = Emitter(m, m.funcs[e], local, True)
            chunk.append(em.emit())
            if len(chunk) >= FUNCS_PER_FILE:
                flush()
        flush()
        rows = ",\n".join(f"    {{0x{e:08x}u, {fname(m.name, e)}}}" for e in entries)
        tables.append((m, entries, rows))

    for m in modules:
        for h in getattr(m, "hooks", {}).values():
            decls.append(f"void {h}(CPU* c, RecompFunc orig);")
    with open(os.path.join(outdir, "funcs.h"), "w") as fp:
        fp.write("#pragma once\n#include \"recomp.h\"\n")
        fp.write("\n".join(decls))
        fp.write("\n")

    with open(os.path.join(outdir, "modules.c"), "w") as fp:
        fp.write('#include "recomp.h"\n#include "funcs.h"\n\n')
        for m, entries, rows in tables:
            fp.write(f"static const FuncEntry {m.name}_funcs[] = {{\n{rows}\n}};\n")
            sig = m.image[m.sig_off:m.sig_off + m.signature_len]
            sig_c = ", ".join(f"0x{b:02x}" for b in sig)
            fp.write(f"static const uint8_t {m.name}_sig[] = {{ {sig_c} }};\n\n")
        fp.write("const ModuleDesc g_modules[] = {\n")
        for m, entries, rows in tables:
            fp.write(f'    {{"{m.name}", 0x{m.base:08x}u, 0x{m.end:08x}u, '
                     f'0x{m.base + m.sig_off:08x}u, {m.name}_sig, {m.signature_len}, '
                     f'{m.name}_funcs, {len(entries)}}},\n')
        fp.write("};\n")
        fp.write(f"const int g_module_count = {len(tables)};\n")
    return files
