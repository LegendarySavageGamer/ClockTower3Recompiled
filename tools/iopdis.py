#!/usr/bin/env python3
"""Disassemble part of an IRX module: iopdis.py MODULE.IRX start end   (module-relative addresses)."""
import struct, sys, os
sys.path.insert(0, os.path.dirname(__file__))
from r5900 import decode
R = ["zero","at","v0","v1","a0","a1","a2","a3","t0","t1","t2","t3","t4","t5","t6","t7",
     "s0","s1","s2","s3","s4","s5","s6","s7","t8","t9","k0","k1","gp","sp","fp","ra"]
def load(path):
    d = open(path, 'rb').read()
    phoff, = struct.unpack_from('<I', d, 28); phentsize, phnum = struct.unpack_from('<HH', d, 42)
    for i in range(phnum):
        ty, off, va, pa, fsz, msz = struct.unpack_from('<6I', d, phoff + i * phentsize)
        if ty == 1: return d[off:off + fsz]
    return b''
def fmt(i):
    mn = i.mn or '?'
    if mn in ('lw','sw','lh','lhu','sh','lb','lbu','sb','lwl','lwr','swl','swr'): return f"{mn} {R[i.rt]}, {i.simm}({R[i.rs]})"
    if mn in ('addiu','addi','slti','sltiu'): return f"{mn} {R[i.rt]}, {R[i.rs]}, {i.simm}"
    if mn in ('andi','ori','xori'): return f"{mn} {R[i.rt]}, {R[i.rs]}, 0x{i.imm:x}"
    if mn == 'lui': return f"lui {R[i.rt]}, 0x{i.imm:x}"
    if mn in ('beq','bne'): return f"{mn} {R[i.rs]}, {R[i.rt]}, {i.pc + 4 + i.simm * 4:x}"
    if mn in ('blez','bgtz','bltz','bgez','bltzal','bgezal'): return f"{mn} {R[i.rs]}, {i.pc + 4 + i.simm * 4:x}"
    if mn in ('j','jal'): return f"{mn} {((i.pc & 0xF0000000) | ((i.word & 0x3FFFFFF) << 2)):x}"
    if mn in ('jr',): return f"jr {R[i.rs]}"
    if mn in ('jalr',): return f"jalr {R[i.rd]}, {R[i.rs]}"
    if mn in ('sll','srl','sra'): return f"{mn} {R[i.rd]}, {R[i.rt]}, {i.sa}" if i.word else "nop"
    if mn in ('mfhi','mflo'): return f"{mn} {R[i.rd]}"
    if mn in ('mult','multu','div','divu'): return f"{mn} {R[i.rs]}, {R[i.rt]}"
    return f"{mn} {R[i.rd]}, {R[i.rs]}, {R[i.rt]}"
d = load(sys.argv[1]); a0 = int(sys.argv[2], 16); a1 = int(sys.argv[3], 16)
for a in range(a0, a1, 4):
    w, = struct.unpack_from('<I', d, a)
    print(f"{a:06x}: {w:08x}  {fmt(decode(w, a))}")
