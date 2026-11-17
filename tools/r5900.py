"""R5900 (PS2 Emotion Engine) instruction decoder.

decode(word, pc) -> Insn with .mn (mnemonic) and operand fields.
Mnemonics are lower-case and follow the PS2SDK / PCSX2 naming.
"""

SPECIAL = {
    0x00: "sll", 0x02: "srl", 0x03: "sra", 0x04: "sllv", 0x06: "srlv", 0x07: "srav",
    0x08: "jr", 0x09: "jalr", 0x0A: "movz", 0x0B: "movn", 0x0C: "syscall", 0x0D: "break",
    0x0F: "sync", 0x10: "mfhi", 0x11: "mthi", 0x12: "mflo", 0x13: "mtlo",
    0x14: "dsllv", 0x16: "dsrlv", 0x17: "dsrav", 0x18: "mult", 0x19: "multu",
    0x1A: "div", 0x1B: "divu", 0x20: "add", 0x21: "addu", 0x22: "sub", 0x23: "subu",
    0x24: "and", 0x25: "or", 0x26: "xor", 0x27: "nor", 0x28: "mfsa", 0x29: "mtsa",
    0x2A: "slt", 0x2B: "sltu", 0x2C: "dadd", 0x2D: "daddu", 0x2E: "dsub", 0x2F: "dsubu",
    0x30: "tge", 0x31: "tgeu", 0x32: "tlt", 0x33: "tltu", 0x34: "teq", 0x36: "tne",
    0x38: "dsll", 0x3A: "dsrl", 0x3B: "dsra", 0x3C: "dsll32", 0x3E: "dsrl32", 0x3F: "dsra32",
}
REGIMM = {
    0x00: "bltz", 0x01: "bgez", 0x02: "bltzl", 0x03: "bgezl",
    0x08: "tgei", 0x09: "tgeiu", 0x0A: "tlti", 0x0B: "tltiu", 0x0C: "teqi", 0x0E: "tnei",
    0x10: "bltzal", 0x11: "bgezal", 0x12: "bltzall", 0x13: "bgezall",
    0x18: "mtsab", 0x19: "mtsah",
}
OPCODES = {
    0x02: "j", 0x03: "jal", 0x04: "beq", 0x05: "bne", 0x06: "blez", 0x07: "bgtz",
    0x08: "addi", 0x09: "addiu", 0x0A: "slti", 0x0B: "sltiu", 0x0C: "andi", 0x0D: "ori",
    0x0E: "xori", 0x0F: "lui", 0x14: "beql", 0x15: "bnel", 0x16: "blezl", 0x17: "bgtzl",
    0x18: "daddi", 0x19: "daddiu", 0x1A: "ldl", 0x1B: "ldr", 0x1E: "lq", 0x1F: "sq",
    0x20: "lb", 0x21: "lh", 0x22: "lwl", 0x23: "lw", 0x24: "lbu", 0x25: "lhu", 0x26: "lwr",
    0x27: "lwu", 0x28: "sb", 0x29: "sh", 0x2A: "swl", 0x2B: "sw", 0x2C: "sdl", 0x2D: "sdr",
    0x2E: "swr", 0x2F: "cache", 0x31: "lwc1", 0x33: "pref", 0x36: "lqc2", 0x37: "ld",
    0x39: "swc1", 0x3E: "sqc2", 0x3F: "sd",
}
MMI = {
    0x00: "madd", 0x01: "maddu", 0x04: "plzcw", 0x10: "mfhi1", 0x11: "mthi1",
    0x12: "mflo1", 0x13: "mtlo1", 0x18: "mult1", 0x19: "multu1", 0x1A: "div1",
    0x1B: "divu1", 0x20: "madd1", 0x21: "maddu1", 0x30: "pmfhl", 0x31: "pmthl",
    0x34: "psllh", 0x36: "psrlh", 0x37: "psrah", 0x3C: "psllw", 0x3E: "psrlw", 0x3F: "psraw",
}
MMI0 = ["paddw", "psubw", "pcgtw", "pmaxw", "paddh", "psubh", "pcgth", "pmaxh",
        "paddb", "psubb", "pcgtb", None, None, None, None, None,
        "paddsw", "psubsw", "pextlw", "ppacw", "paddsh", "psubsh", "pextlh", "ppach",
        "paddsb", "psubsb", "pextlb", "ppacb", None, None, "pext5", "ppac5"]
MMI1 = [None, "pabsw", "pceqw", "pminw", "padsbh", "pabsh", "pceqh", "pminh",
        None, None, "pceqb", None, None, None, None, None,
        "padduw", "psubuw", "pextuw", None, "padduh", "psubuh", "pextuh", None,
        "paddub", "psubub", "pextub", "qfsrv", None, None, None, None]
MMI2 = ["pmaddw", None, "psllvw", "psrlvw", "pmsubw", None, None, None,
        "pmfhi", "pmflo", "pinth", None, "pmultw", "pdivw", "pcpyld", None,
        "pmaddh", "phmadh", "pand", "pxor", "pmsubh", "phmsbh", None, None,
        None, None, "pexeh", "prevh", "pmulth", "pdivbw", "pexew", "prot3w"]
MMI3 = ["pmadduw", None, None, "psravw", None, None, None, None,
        "pmthi", "pmtlo", "pinteh", None, "pmultuw", "pdivuw", "pcpyud", None,
        None, None, "por", "pnor", None, None, None, None,
        None, None, "pexch", "pcpyh", None, None, "pexcw", None]
COP1_S = {
    0x00: "add.s", 0x01: "sub.s", 0x02: "mul.s", 0x03: "div.s", 0x04: "sqrt.s",
    0x05: "abs.s", 0x06: "mov.s", 0x07: "neg.s", 0x16: "rsqrt.s", 0x18: "adda.s",
    0x19: "suba.s", 0x1A: "mula.s", 0x1C: "madd.s", 0x1D: "msub.s", 0x1E: "madda.s",
    0x1F: "msuba.s", 0x24: "cvt.w.s", 0x28: "max.s", 0x29: "min.s",
    0x30: "c.f.s", 0x32: "c.eq.s", 0x34: "c.lt.s", 0x36: "c.le.s",
}
# VU0 macro-mode (COP2 CO=1) tables
VU_SPECIAL1 = {
    0x00: "vaddx", 0x01: "vaddy", 0x02: "vaddz", 0x03: "vaddw", 0x04: "vsubx", 0x05: "vsuby",
    0x06: "vsubz", 0x07: "vsubw", 0x08: "vmaddx", 0x09: "vmaddy", 0x0A: "vmaddz", 0x0B: "vmaddw",
    0x0C: "vmsubx", 0x0D: "vmsuby", 0x0E: "vmsubz", 0x0F: "vmsubw", 0x10: "vmaxx", 0x11: "vmaxy",
    0x12: "vmaxz", 0x13: "vmaxw", 0x14: "vminix", 0x15: "vminiy", 0x16: "vminiz", 0x17: "vminiw",
    0x18: "vmulx", 0x19: "vmuly", 0x1A: "vmulz", 0x1B: "vmulw", 0x1C: "vmulq", 0x1D: "vmaxi",
    0x1E: "vmuli", 0x1F: "vminii", 0x20: "vaddq", 0x21: "vmaddq", 0x22: "vaddi", 0x23: "vmaddi",
    0x24: "vsubq", 0x25: "vmsubq", 0x26: "vsubi", 0x27: "vmsubi", 0x28: "vadd", 0x29: "vmadd",
    0x2A: "vmul", 0x2B: "vmax", 0x2C: "vsub", 0x2D: "vmsub", 0x2E: "vopmsub", 0x2F: "vmini",
    0x30: "viadd", 0x31: "visub", 0x32: "viaddi", 0x34: "viand", 0x35: "vior",
    0x38: "vcallms", 0x39: "vcallmsr",
}
VU_SPECIAL2 = {
    0x00: "vaddax", 0x01: "vadday", 0x02: "vaddaz", 0x03: "vaddaw", 0x04: "vsubax", 0x05: "vsubay",
    0x06: "vsubaz", 0x07: "vsubaw", 0x08: "vmaddax", 0x09: "vmadday", 0x0A: "vmaddaz", 0x0B: "vmaddaw",
    0x0C: "vmsubax", 0x0D: "vmsubay", 0x0E: "vmsubaz", 0x0F: "vmsubaw", 0x10: "vitof0", 0x11: "vitof4",
    0x12: "vitof12", 0x13: "vitof15", 0x14: "vftoi0", 0x15: "vftoi4", 0x16: "vftoi12", 0x17: "vftoi15",
    0x18: "vmulax", 0x19: "vmulay", 0x1A: "vmulaz", 0x1B: "vmulaw", 0x1C: "vmulaq", 0x1D: "vabs",
    0x1E: "vmulai", 0x1F: "vclipw", 0x20: "vaddaq", 0x21: "vmaddaq", 0x22: "vaddai", 0x23: "vmaddai",
    0x24: "vsubaq", 0x25: "vmsubaq", 0x26: "vsubai", 0x27: "vmsubai", 0x28: "vadda", 0x29: "vmadda",
    0x2A: "vmula", 0x2C: "vsuba", 0x2D: "vmsuba", 0x2E: "vopmula", 0x2F: "vnop",
    0x30: "vmove", 0x31: "vmr32", 0x34: "vlqi", 0x35: "vsqi", 0x36: "vlqd", 0x37: "vsqd",
    0x38: "vdiv", 0x39: "vsqrt", 0x3A: "vrsqrt", 0x3B: "vwaitq", 0x3C: "vmtir", 0x3D: "vmfir",
    0x3E: "vilwr", 0x3F: "viswr", 0x40: "vrnext", 0x41: "vrget", 0x42: "vrinit", 0x43: "vrxor",
}

BRANCHES = {"beq", "bne", "blez", "bgtz", "beql", "bnel", "blezl", "bgtzl",
            "bltz", "bgez", "bltzl", "bgezl", "bltzal", "bgezal", "bltzall", "bgezall",
            "bc1f", "bc1t", "bc1fl", "bc1tl", "bc0f", "bc0t", "bc0fl", "bc0tl",
            "bc2f", "bc2t", "bc2fl", "bc2tl"}
LIKELY = {m for m in BRANCHES if m.endswith("l") and m not in ("bgezal", "bltzal")} | {"bgezall", "bltzall"}
JUMPS = {"j", "jal", "jr", "jalr"}


class Insn:
    __slots__ = ("word", "pc", "mn", "rs", "rt", "rd", "sa", "imm", "simm", "target",
                 "fs", "ft", "fd", "fmt", "dest", "funct", "op")

    def __init__(self, word, pc):
        self.word, self.pc = word, pc
        self.op = word >> 26
        self.rs = (word >> 21) & 31
        self.rt = (word >> 16) & 31
        self.rd = (word >> 11) & 31
        self.sa = (word >> 6) & 31
        self.funct = word & 63
        self.imm = word & 0xFFFF
        self.simm = self.imm - 0x10000 if self.imm & 0x8000 else self.imm
        self.target = None
        # FPU / VU aliases
        self.ft, self.fs, self.fd = self.rt, self.rd, self.sa
        self.fmt = self.rs
        self.dest = (word >> 21) & 15
        self.mn = None

    @property
    def is_branch(self):
        return self.mn in BRANCHES

    @property
    def has_delay(self):
        return self.mn in BRANCHES or self.mn in JUMPS


def decode(word, pc):
    i = Insn(word, pc)
    op = i.op
    if op == 0:
        i.mn = SPECIAL.get(i.funct)
        if word == 0:
            i.mn = "nop"
    elif op == 1:
        i.mn = REGIMM.get(i.rt)
    elif op in OPCODES:
        i.mn = OPCODES[op]
    elif op == 0x1C:  # MMI
        f = i.funct
        if f == 0x08: i.mn = MMI0[i.sa]
        elif f == 0x28: i.mn = MMI1[i.sa]
        elif f == 0x09: i.mn = MMI2[i.sa]
        elif f == 0x29: i.mn = MMI3[i.sa]
        else: i.mn = MMI.get(f)
    elif op == 0x10:  # COP0
        if i.rs == 0: i.mn = "mfc0"
        elif i.rs == 4: i.mn = "mtc0"
        elif i.rs == 8: i.mn = ["bc0f", "bc0t", "bc0fl", "bc0tl"][i.rt & 3]
        elif i.rs == 16:
            i.mn = {0x01: "tlbr", 0x02: "tlbwi", 0x06: "tlbwr", 0x08: "tlbp", 0x18: "eret",
                    0x38: "ei", 0x39: "di"}.get(i.funct)
    elif op == 0x11:  # COP1
        if i.rs == 0: i.mn = "mfc1"
        elif i.rs == 2: i.mn = "cfc1"
        elif i.rs == 4: i.mn = "mtc1"
        elif i.rs == 6: i.mn = "ctc1"
        elif i.rs == 8: i.mn = ["bc1f", "bc1t", "bc1fl", "bc1tl"][i.rt & 3]
        elif i.rs == 16: i.mn = COP1_S.get(i.funct)
        elif i.rs == 20 and i.funct == 0x20: i.mn = "cvt.s.w"
    elif op == 0x12:  # COP2
        if i.rs & 0x10:
            if i.funct >= 0x3C:
                i.mn = VU_SPECIAL2.get(((word >> 4) & 0x7C) | (word & 3))
            else:
                i.mn = VU_SPECIAL1.get(i.funct)
        elif i.rs == 1: i.mn = "qmfc2"
        elif i.rs == 2: i.mn = "cfc2"
        elif i.rs == 5: i.mn = "qmtc2"
        elif i.rs == 6: i.mn = "ctc2"
        elif i.rs == 8: i.mn = ["bc2f", "bc2t", "bc2fl", "bc2tl"][i.rt & 3]
    if i.mn in BRANCHES:
        i.target = (pc + 4 + (i.simm << 2)) & 0xFFFFFFFF
    elif i.mn in ("j", "jal"):
        i.target = ((pc + 4) & 0xF0000000) | ((word & 0x3FFFFFF) << 2)
    return i
