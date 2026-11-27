"""Function discovery for PS1 executables and overlays.

Strategy
--------
* Seeds come in two strengths:
    strong - module entry point, configured extra entries, `jal` targets
    weak   - code addresses built by lui/addiu pairs or stored in data
* A function body is the set of instructions reachable from its entry by
  following branches, intra-function `j`, and resolved jump tables. Tracing
  stops (with a tail call) when it falls through or jumps into another known
  entry; strong functions only stop at strong entries.
* `jr reg` sites are resolved as gcc jump tables when the table address can be
  reconstructed; otherwise data words pointing into the function's span are
  offered as switch cases, with the runtime dispatcher as the final fallback.
* Discovery iterates to a fixpoint across modules, then every function is
  re-traced against the final entry set so boundaries are consistent.
"""
import struct
from mips import decode

JR_RA = 0x03E00008


class Module:
    def __init__(self, name, image, base, entry=None, extra_entries=(), signature_len=16):
        self.name = name
        self.image = image
        self.base = base
        self.end = base + len(image)
        self.entry = entry
        self.extra = set(extra_entries)
        self.words = struct.unpack_from("<%dI" % (len(image) // 4), image)
        self._dec = {}
        self.funcs = {}
        self.strong = set()
        self.weak = set()
        if entry is not None:
            self.strong.add(entry)
        self.jumptable_words = set()
        self.external_calls = set()
        self.signature_len = signature_len
        self.sig_off = 0

    def contains(self, a):
        return self.base <= a < self.end and not (a & 3)

    def word(self, a):
        return self.words[(a - self.base) >> 2]

    def insn(self, a):
        d = self._dec.get(a)
        if d is None:
            d = decode(a, self.word(a))
            self._dec[a] = d
        return d

    def entries(self):
        return self.strong | self.weak

    def plausible_entry(self, a):
        if not self.contains(a):
            return False
        i = self.insn(a)
        if i.op == "invalid":
            return False
        if i.op == "addiu" and i.rs == 29 and i.rt == 29 and i.imm < 0:
            return True
        if a - 8 >= self.base and self.word(a - 8) == JR_RA:
            return True
        return False


class Function:
    def __init__(self, entry):
        self.entry = entry
        self.addrs = set()
        self.labels = {entry}
        self.calls = set()
        self.tails = set()
        self.fall_into = {}       # addr (first insn outside body) -> tail target
        self.tables = {}
        self.unresolved_jr = set()
        self.invalid = set()


def reg_value_before(m, addr, reg, limit=16):
    """Resolve the constant part of `reg` just before `addr` (ignores addu of
    a non-constant index). Returns (value or None, index_reg or None)."""
    off = 0
    idx = None
    a = addr
    for _ in range(limit):
        a -= 4
        if not m.contains(a):
            return None, idx
        i = m.insn(a)
        if i.writes() != reg:
            continue
        if i.op == "lui":
            return ((i.uimm << 16) + off) & 0xFFFFFFFF, idx
        if i.op == "addiu" and i.rs == reg:
            off += i.imm
            continue
        if i.op == "ori" and i.rs == reg:
            off += i.uimm
            continue
        if i.op == "addu" and reg in (i.rs, i.rt):
            idx = i.rt if i.rs == reg else i.rs
            continue
        if i.op == "addu":
            # table base built in another register then added: follow rs
            v, _ = reg_value_before(m, a, i.rs, limit)
            if v is not None:
                return (v + off) & 0xFFFFFFFF, i.rt
            v, _ = reg_value_before(m, a, i.rt, limit)
            if v is not None:
                return (v + off) & 0xFFFFFFFF, i.rs
            return None, idx
        return None, idx
    return None, idx


def find_jump_table(m, jr_addr, reg):
    lw = None
    a = jr_addr
    for _ in range(8):
        a -= 4
        if not m.contains(a):
            return None
        i = m.insn(a)
        if i.writes() == reg:
            if i.op == "lw":
                lw = (a, i)
            break
    if lw is None:
        return None
    la, li = lw
    base, _ = reg_value_before(m, la, li.rs)
    if base is None:
        return None
    table = (base + li.imm) & 0xFFFFFFFF
    count = None
    a = jr_addr
    for _ in range(24):
        a -= 4
        if not m.contains(a):
            break
        i = m.insn(a)
        if i.op == "sltiu" and i.uimm > 0:
            count = i.uimm
            break
    return read_table(m, table, count)


def read_table(m, table, count):
    targets = []
    n = 0
    while n < 1024:
        wa = table + 4 * n
        if not m.contains(wa):
            break
        t = m.word(wa)
        if count is not None and n >= count:
            break
        if not m.contains(t) or m.insn(t).op == "invalid":
            if count is None:
                break
            n += 1
            continue
        targets.append(t)
        m.jumptable_words.add(wa)
        n += 1
    return targets or None


def trace(m, entry, strong_set, all_set, extra_roots=()):
    f = Function(entry)
    is_strong = entry in strong_set
    stop_set = (strong_set if is_strong else all_set) - {entry}
    work = [entry] + list(extra_roots)
    f.labels |= set(extra_roots)
    # `walked` holds addresses traced as path instructions. Delay slots are
    # added to f.addrs without being walked: a branch that targets a delay
    # slot must still continue tracing past it.
    walked = set()
    while work:
        a = work.pop()
        first = True
        while True:
            if a in walked:
                break
            if not first and a in stop_set:
                f.fall_into[a] = a
                f.calls.add(a)
                break
            if a != entry and first and a in stop_set and a not in f.labels:
                f.calls.add(a)
                break
            first = False
            if not m.contains(a):
                f.invalid.add(a)
                break
            i = m.insn(a)
            if i.op == "invalid":
                f.invalid.add(a)
                break
            f.addrs.add(a)
            walked.add(a)
            if not i.has_delay:
                a += 4
                continue
            slot = a + 4
            if m.contains(slot):
                f.addrs.add(slot)
                if m.insn(slot).has_delay:
                    f.invalid.add(slot)
            op = i.op
            if op in ("jal", "bltzal", "bgezal"):
                f.calls.add(i.target)
                a += 8
                continue
            if op == "jalr":
                a += 8
                continue
            if op == "j":
                t = i.target
                if t in stop_set or not m.contains(t):
                    f.tails.add(t)
                    f.calls.add(t)
                else:
                    f.labels.add(t)
                    work.append(t)
                break
            if op == "jr":
                if i.rs == 31:
                    break
                tbl = find_jump_table(m, a, i.rs)
                if tbl:
                    f.tables[a] = tbl
                    for t in tbl:
                        f.labels.add(t)
                        work.append(t)
                else:
                    f.unresolved_jr.add(a)
                break
            t = i.target
            if m.contains(t) and t not in stop_set:
                f.labels.add(t)
                work.append(t)
            elif m.contains(t) and t in stop_set:
                f.calls.add(t)
                f.tails.add(t)
            else:
                f.calls.add(t)
            if (op == "beq" and i.rs == 0 and i.rt == 0) or (op == "bgez" and i.rs == 0):
                break
            a += 8
    return f


def code_pointers(m):
    """Addresses built in traced code by lui+addiu/ori, plus data words."""
    found = set()
    traced = set()
    for f in m.funcs.values():
        traced |= f.addrs
    hi = {}
    for a in sorted(traced):
        i = m.insn(a)
        if i.op == "lui":
            hi[i.rt] = (i.uimm << 16, a)
            continue
        if i.op in ("addiu", "ori") and i.rs in hi and a - hi[i.rs][1] <= 96:
            v = (hi[i.rs][0] + (i.imm if i.op == "addiu" else i.uimm)) & 0xFFFFFFFF
            found.add(v)
        w = i.writes()
        if w:
            hi.pop(w, None)
    data = set()
    for idx, w in enumerate(m.words):
        wa = m.base + 4 * idx
        if wa in traced or wa in m.jumptable_words:
            continue
        if 0x80000000 <= w < 0x80200000 and not (w & 3):
            data.add(w)
    return found, data


def resolve_spilled_tables(m):
    """For unresolved jr sites, offer data words pointing into the function's
    span (up to the next entry) as switch cases and re-trace."""
    ents = sorted(m.entries())
    import bisect
    changed = False
    _, data = code_pointers(m)
    def loaded_from_memory(jr):
        reg = m.insn(jr).rs
        a = jr
        for _ in range(8):
            a -= 4
            if not m.contains(a):
                return False
            i = m.insn(a)
            if i.writes() == reg:
                return i.op == "lw"
        return False

    for e, f in list(m.funcs.items()):
        if not any(loaded_from_memory(j) for j in f.unresolved_jr):
            continue
        k = bisect.bisect_right(ents, e)
        span_end = ents[k] if k < len(ents) else m.end
        cases = sorted(t for t in data if e < t < span_end and m.contains(t)
                       and m.insn(t).op != "invalid")
        if not cases:
            continue
        nf = trace(m, e, m.strong, m.entries(), cases)
        for jr in list(nf.unresolved_jr):
            nf.tables[jr] = cases
        nf.unresolved_jr -= set(nf.tables)
        nf.spilled = True
        m.funcs[e] = nf
        changed = True
    return changed


def analyze(modules, max_rounds=16):
    for rnd in range(max_rounds):
        changed = False
        for m in modules:
            todo = [e for e in m.entries() if e not in m.funcs]
            while todo:
                e = todo.pop()
                if e in m.funcs or not m.contains(e):
                    continue
                f = trace(m, e, m.strong, m.entries())
                m.funcs[e] = f
                changed = True
                for t in f.calls:
                    if m.contains(t):
                        if t not in m.strong and t not in f.fall_into and t not in f.tails:
                            m.strong.add(t)
                        elif t not in m.entries():
                            m.weak.add(t)
                        if t not in m.funcs:
                            todo.append(t)
                    else:
                        m.external_calls.add(t)
        for m in modules:
            built, data = code_pointers(m)
            for t in built | data | m.external_calls:
                for o in modules:
                    if not o.contains(t) or t in o.entries():
                        continue
                    if t in m.external_calls and o is not m and o.plausible_entry(t):
                        o.strong.add(t); changed = True
                    elif o.plausible_entry(t):   # own or cross-module code pointer
                        o.weak.add(t); changed = True
        if not changed:
            break
    # final consistent pass. Jump tables resolved here (spilled tables) add
    # case code that was never traced before, and the functions it calls
    # (e.g. FRONTEND 0x801D2C8C, called only from a case of the table at
    # 0x801CABDC) must become entries too, so repeat until none is new.
    # Calls into another module found this late (FRONTEND's credits screen
    # calls main 0x8004C5A8 only from such a case) make that module redo its
    # pass, so iterate over all modules until no entry is added anywhere.
    dirty = set(range(len(modules)))
    for _ in range(8):
        if not dirty:
            break
        added = set()
        for k in sorted(dirty):
            m = modules[k]
            for _ in range(8):
                m.jumptable_words.clear()
                m.funcs = {e: trace(m, e, m.strong, m.entries()) for e in sorted(m.entries())
                           if m.contains(e)}
                resolve_spilled_tables(m)
                new = {t for f in m.funcs.values() for t in f.calls
                       if m.contains(t) and t not in m.entries()}
                if not new:
                    break
                m.strong |= new
            ext = {t for f in m.funcs.values() for t in f.calls if not m.contains(t)}
            for t in ext:
                for j, o in enumerate(modules):
                    if o is not m and o.contains(t) and t not in o.entries() \
                            and o.plausible_entry(t):
                        o.strong.add(t)
                        added.add(j)
        dirty = added
    return modules
