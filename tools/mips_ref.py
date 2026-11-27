#!/usr/bin/env python3
"""Reference MIPS interpreter (delay slots + load delay) for checking a
recompiled function against a RAM snapshot. Debug tool only.
Usage: mips_ref.py ram.bin regs.txt start_pc [max_steps]"""
import struct, sys
sys.path.insert(0, __import__('os').path.join(__import__('os').path.dirname(__file__), '..', 'recomp'))
from mips import decode

ram = bytearray(open(sys.argv[1], 'rb').read())
r = [int(x, 16) for x in open(sys.argv[2]).read().split()]
pc = int(sys.argv[3], 16)
maxs = int(sys.argv[4]) if len(sys.argv) > 4 else 5_000_000
M = lambda a: a & 0x1FFFFF
def rd(a, n): return int.from_bytes(ram[M(a):M(a) + n], 'little')
def wr(a, n, v): ram[M(a):M(a) + n] = (v & ((1 << (8 * n)) - 1)).to_bytes(n, 'little')
s32 = lambda v: v - (1 << 32) if v & 0x80000000 else v
hi = lo = 0
ret_ra = r[31]
pending_load = None
next_pc = pc + 4
branch_to = None
steps = 0
writes = 0
while steps < maxs:
    steps += 1
    i = decode(pc, rd(pc, 4))
    rs, rt, rd_ = r[i.rs], r[i.rt], i.rd
    new_load = None
    op = i.op
    tgt = None
    def setr(n, v):
        if n: r[n] = v & 0xFFFFFFFF
    if op == 'nop': pass
    elif op == 'sll': setr(rd_, rt << i.sa)
    elif op == 'srl': setr(rd_, rt >> i.sa)
    elif op == 'sra': setr(rd_, s32(rt) >> i.sa)
    elif op == 'sllv': setr(rd_, rt << (rs & 31))
    elif op == 'srlv': setr(rd_, rt >> (rs & 31))
    elif op == 'srav': setr(rd_, s32(rt) >> (rs & 31))
    elif op in ('addu', 'add'): setr(rd_, rs + rt)
    elif op in ('subu', 'sub'): setr(rd_, rs - rt)
    elif op == 'and': setr(rd_, rs & rt)
    elif op == 'or': setr(rd_, rs | rt)
    elif op == 'xor': setr(rd_, rs ^ rt)
    elif op == 'nor': setr(rd_, ~(rs | rt))
    elif op == 'slt': setr(rd_, int(s32(rs) < s32(rt)))
    elif op == 'sltu': setr(rd_, int(rs < rt))
    elif op in ('addiu', 'addi'): setr(i.rt, rs + i.imm)
    elif op == 'slti': setr(i.rt, int(s32(rs) < i.imm))
    elif op == 'sltiu': setr(i.rt, int(rs < (i.imm & 0xFFFFFFFF)))
    elif op == 'andi': setr(i.rt, rs & i.uimm)
    elif op == 'ori': setr(i.rt, rs | i.uimm)
    elif op == 'xori': setr(i.rt, rs ^ i.uimm)
    elif op == 'lui': setr(i.rt, i.uimm << 16)
    elif op in ('lw', 'lhu', 'lh', 'lbu', 'lb'):
        a = rs + i.imm
        n = {'lw': 4, 'lhu': 2, 'lh': 2, 'lbu': 1, 'lb': 1}[op]
        v = rd(a, n)
        if op == 'lh' and v & 0x8000: v -= 0x10000
        if op == 'lb' and v & 0x80: v -= 0x100
        new_load = (i.rt, v & 0xFFFFFFFF)
    elif op in ('sw', 'sh', 'sb'):
        wr(rs + i.imm, {'sw': 4, 'sh': 2, 'sb': 1}[op], rt); writes += 1
    elif op in ('beq', 'bne', 'blez', 'bgtz', 'bltz', 'bgez'):
        c = {'beq': rs == rt, 'bne': rs != rt, 'blez': s32(rs) <= 0, 'bgtz': s32(rs) > 0,
             'bltz': s32(rs) < 0, 'bgez': s32(rs) >= 0}[op]
        if c: tgt = i.target
    elif op == 'j': tgt = i.target
    elif op == 'jr': tgt = rs
    elif op == 'jal': setr(31, pc + 8); tgt = i.target
    elif op == 'mult': m = s32(rs) * s32(rt); lo, hi = m & 0xFFFFFFFF, (m >> 32) & 0xFFFFFFFF
    elif op == 'mflo': setr(rd_, lo)
    elif op == 'mfhi': setr(rd_, hi)
    else:
        print('unsupported', hex(pc), i); break
    # retire the previous load after this instruction read the old value
    if pending_load and pending_load[0] != (i.rd if op in ('sll','srl','sra','sllv','srlv','srav','addu','add','subu','sub','and','or','xor','nor','slt','sltu','mflo','mfhi') else (i.rt if op in ('addiu','addi','slti','sltiu','andi','ori','xori','lui') else -1)):
        setr(*pending_load)
    pending_load = new_load
    if branch_to is not None:
        pc, branch_to = branch_to, None
    else:
        pc += 4
    if tgt is not None:
        branch_to = tgt
    if pc == ret_ra and branch_to is None:
        if pending_load: setr(*pending_load)
        print('returned after %d steps, v0=%08x, out ptr a1=%08x, writes=%d' % (steps, r[2], r[5], writes))
        break
else:
    print('no return after %d steps; a1=%08x writes=%d' % (steps, r[5], writes))
