"""MIPS R3000A (PS1) instruction decoder.

Decodes one 32-bit word into an Insn with a mnemonic and operand fields.
Covers the full R3000A integer ISA, COP0 moves/RFE, and COP2 (GTE)
moves/commands plus LWC2/SWC2.
"""
from dataclasses import dataclass

REG = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
       "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
       "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
       "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]


@dataclass
class Insn:
    addr: int
    word: int
    op: str
    rs: int = 0
    rt: int = 0
    rd: int = 0
    sa: int = 0
    imm: int = 0        # sign-extended for arithmetic/branches/loads
    uimm: int = 0       # zero-extended 16-bit
    target: int = 0     # absolute target for j/jal/branches
    func: int = 0       # raw function / cop2 command

    @property
    def is_branch(self):
        return self.op in BRANCHES

    @property
    def is_jump(self):
        return self.op in ("j", "jal", "jr", "jalr")

    @property
    def has_delay(self):
        return self.is_branch or self.is_jump

    @property
    def is_load(self):
        return self.op in ("lb", "lbu", "lh", "lhu", "lw", "lwl", "lwr")

    def writes(self):
        """GPR written by this instruction (0 if none)."""
        if self.op in RD_WRITERS:
            return self.rd
        if self.op in RT_WRITERS:
            return self.rt
        if self.op in ("jal", "bltzal", "bgezal"):
            return 31
        if self.op == "jalr":
            return self.rd
        return 0

    def reads(self):
        op = self.op
        if op in ("sll", "srl", "sra"):
            return {self.rt}
        if op in ("sllv", "srlv", "srav", "add", "addu", "sub", "subu", "and", "or",
                  "xor", "nor", "slt", "sltu", "mult", "multu", "div", "divu"):
            return {self.rs, self.rt}
        if op in ("jr", "jalr", "mthi", "mtlo"):
            return {self.rs}
        if op in ("beq", "bne"):
            return {self.rs, self.rt}
        if op in ("blez", "bgtz", "bltz", "bgez", "bltzal", "bgezal",
                  "addi", "addiu", "slti", "sltiu", "andi", "ori", "xori",
                  "lb", "lbu", "lh", "lhu", "lw", "lwc2", "swc2"):
            return {self.rs}
        if op in ("lwl", "lwr"):
            return {self.rs, self.rt}
        if op in ("sb", "sh", "sw", "swl", "swr"):
            return {self.rs, self.rt}
        if op in ("mtc0", "mtc2", "ctc2"):
            return {self.rt}
        return set()

    def __str__(self):
        return disasm(self)


BRANCHES = {"beq", "bne", "blez", "bgtz", "bltz", "bgez", "bltzal", "bgezal"}
RD_WRITERS = {"sll", "srl", "sra", "sllv", "srlv", "srav", "mfhi", "mflo",
              "add", "addu", "sub", "subu", "and", "or", "xor", "nor", "slt", "sltu"}
RT_WRITERS = {"addi", "addiu", "slti", "sltiu", "andi", "ori", "xori", "lui",
              "lb", "lh", "lwl", "lw", "lbu", "lhu", "lwr", "mfc0", "mfc2", "cfc2"}

SPECIAL = {0: "sll", 2: "srl", 3: "sra", 4: "sllv", 6: "srlv", 7: "srav",
           8: "jr", 9: "jalr", 12: "syscall", 13: "break",
           16: "mfhi", 17: "mthi", 18: "mflo", 19: "mtlo",
           24: "mult", 25: "multu", 26: "div", 27: "divu",
           32: "add", 33: "addu", 34: "sub", 35: "subu",
           36: "and", 37: "or", 38: "xor", 39: "nor", 42: "slt", 43: "sltu"}
PRIMARY = {2: "j", 3: "jal", 4: "beq", 5: "bne", 6: "blez", 7: "bgtz",
           8: "addi", 9: "addiu", 10: "slti", 11: "sltiu", 12: "andi",
           13: "ori", 14: "xori", 15: "lui",
           32: "lb", 33: "lh", 34: "lwl", 35: "lw", 36: "lbu", 37: "lhu", 38: "lwr",
           40: "sb", 41: "sh", 42: "swl", 43: "sw", 46: "swr",
           50: "lwc2", 58: "swc2"}


def sext16(v):
    return v - 0x10000 if v & 0x8000 else v


def decode(addr, w):
    op = w >> 26
    rs = (w >> 21) & 31
    rt = (w >> 16) & 31
    rd = (w >> 11) & 31
    sa = (w >> 6) & 31
    fn = w & 63
    imm = sext16(w & 0xFFFF)
    i = Insn(addr, w, "invalid", rs, rt, rd, sa, imm, w & 0xFFFF, 0, fn)
    if w == 0:
        i.op = "nop"
    elif op == 0:
        i.op = SPECIAL.get(fn, "invalid")
    elif op == 1:
        i.op = {0: "bltz", 1: "bgez", 16: "bltzal", 17: "bgezal"}.get(rt, "invalid")
        if i.op == "invalid":
            # R3000 decodes any rt: bit0 = gez, bits 4..1 == 1000 = link
            i.op = ("bgez" if rt & 1 else "bltz") + ("al" if (rt & 0x1E) == 0x10 else "")
        i.target = (addr + 4 + (imm << 2)) & 0xFFFFFFFF
    elif op in (2, 3):
        i.op = PRIMARY[op]
        i.target = ((addr + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
    elif op == 16:
        i.op = {0: "mfc0", 4: "mtc0", 16: "rfe"}.get(rs, "invalid")
        if rs == 16 and fn != 16:
            i.op = "invalid"
    elif op == 18:
        if rs & 16:
            i.op = "cop2"
            i.func = w & 0x1FFFFFF
        else:
            i.op = {0: "mfc2", 2: "cfc2", 4: "mtc2", 6: "ctc2"}.get(rs, "invalid")
    else:
        i.op = PRIMARY.get(op, "invalid")
        if i.op in BRANCHES:
            i.target = (addr + 4 + (imm << 2)) & 0xFFFFFFFF
    return i


def disasm(i):
    r = REG
    op = i.op
    if op in ("nop", "syscall", "break", "rfe", "invalid"):
        return op
    if op in ("sll", "srl", "sra"):
        return f"{op} {r[i.rd]},{r[i.rt]},{i.sa}"
    if op in ("sllv", "srlv", "srav"):
        return f"{op} {r[i.rd]},{r[i.rt]},{r[i.rs]}"
    if op == "jr":
        return f"jr {r[i.rs]}"
    if op == "jalr":
        return f"jalr {r[i.rd]},{r[i.rs]}"
    if op in ("mfhi", "mflo"):
        return f"{op} {r[i.rd]}"
    if op in ("mthi", "mtlo"):
        return f"{op} {r[i.rs]}"
    if op in ("mult", "multu", "div", "divu"):
        return f"{op} {r[i.rs]},{r[i.rt]}"
    if op in RD_WRITERS:
        return f"{op} {r[i.rd]},{r[i.rs]},{r[i.rt]}"
    if op in ("j", "jal"):
        return f"{op} 0x{i.target:08x}"
    if op in ("beq", "bne"):
        return f"{op} {r[i.rs]},{r[i.rt]},0x{i.target:08x}"
    if op in BRANCHES:
        return f"{op} {r[i.rs]},0x{i.target:08x}"
    if op == "lui":
        return f"lui {r[i.rt]},0x{i.uimm:04x}"
    if op in ("andi", "ori", "xori"):
        return f"{op} {r[i.rt]},{r[i.rs]},0x{i.uimm:04x}"
    if op in ("addi", "addiu", "slti", "sltiu"):
        return f"{op} {r[i.rt]},{r[i.rs]},{i.imm}"
    if op in ("lwc2", "swc2"):
        return f"{op} gte{i.rt},{i.imm}({r[i.rs]})"
    if op in PRIMARY.values():
        return f"{op} {r[i.rt]},{i.imm}({r[i.rs]})"
    if op in ("mfc0", "mtc0"):
        return f"{op} {r[i.rt]},cop0r{i.rd}"
    if op in ("mfc2", "mtc2"):
        return f"{op} {r[i.rt]},gted{i.rd}"
    if op in ("cfc2", "ctc2"):
        return f"{op} {r[i.rt]},gtec{i.rd}"
    if op == "cop2":
        return f"cop2 0x{i.func:07x}"
    return op
