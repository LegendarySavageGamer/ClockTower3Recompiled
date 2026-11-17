#!/usr/bin/env python3
"""Static recompiler: PS2 EE ELF (R5900) -> C++ source.

Usage: recomp.py <SLUS_xxx.xx> <outdir> [--overrides overrides.txt]

Every function in the symbol table becomes a C++ function `void name_ADDR(Ctx* c)`
that operates on the emulated CPU context and RAM. Control flow inside a function
is translated to labels/goto, calls become direct C++ calls, and indirect calls
go through a lookup table (ee_call_indirect).
"""
import argparse, os, re, struct, sys, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elf import Elf
from r5900 import decode, LIKELY

R_MIPS_32, R_MIPS_HI16, R_MIPS_LO16 = 2, 5, 6


def cname(name, addr):
    s = re.sub(r"[^A-Za-z0-9_]", "_", name)[:60] or "sub"
    if s[0].isdigit():
        s = "_" + s
    return f"{s}_{addr:08X}"


class Func:
    def __init__(self, name, start, end):
        self.name, self.start, self.end = name, start, end
        self.cname = cname(name, start)
        self.labels = set()       # branch targets inside function
        self.jt_labels = set()    # targets of jr <reg> (jump tables)
        self.entries = []         # secondary entry points (jal into middle)


class Recompiler:
    def __init__(self, path, overrides):
        self.elf = Elf(path)
        self.sec = self.elf.section("main")
        self.base, self.data = self.sec.addr, self.sec.data
        self.overrides = overrides
        self.unimpl = collections.Counter()
        self.prof_names = []
        self.warnings = []
        self.build_functions()

    # ------------------------------------------------------------------ helpers
    def word(self, a):
        return struct.unpack_from("<I", self.data, a - self.base)[0]

    def in_code(self, a):
        return self.code_lo <= a < self.code_hi

    # ------------------------------------------------------------ discovery
    def build_functions(self):
        syms = [s for s in self.elf.symbols
                if s["shndx"] != 0 and self.base <= s["value"] < self.base + len(self.data)]
        funcs = {}
        for s in syms:
            if s["type"] == 2 and s["size"] > 0:
                if s["value"] not in funcs or funcs[s["value"]][1] < s["size"]:
                    funcs[s["value"]] = (s["name"], s["size"])
        self.code_lo = min(funcs)
        self.code_hi = max(a + sz for a, (n, sz) in funcs.items())
        self.code_lo = min(self.code_lo, self.elf.entry & ~0xF)
        self.code_lo = self.base
        # Fill gaps (hand-written asm such as crt0) using any symbol name in the gap.
        names_at = collections.defaultdict(list)
        for s in syms:
            if s["type"] in (0, 2, 3) and s["name"] and not s["name"].startswith("."):
                names_at[s["value"]].append(s["name"])
        starts = sorted(funcs)
        covered = []
        for a in starts:
            covered.append((a, a + funcs[a][1]))
        gaps, prev = [], self.code_lo
        for a, b in sorted(covered):
            if a > prev:
                gaps.append((prev, a))
            prev = max(prev, b)
        if prev < self.code_hi:
            gaps.append((prev, self.code_hi))
        for g0, g1 in gaps:
            pts = sorted(set([g0] + [a for a in names_at if g0 <= a < g1]))
            for i, a in enumerate(pts):
                b = pts[i + 1] if i + 1 < len(pts) else g1
                if all(self.word(x) == 0 for x in range(a, b, 4)):
                    continue
                nm = (names_at.get(a) or [f"asm"])[0]
                funcs[a] = (nm, b - a)
        self.funcs = {}
        for a in sorted(funcs):
            n, sz = funcs[a]
            self.funcs[a] = Func(n, a, a + sz)
        self.sorted_starts = sorted(self.funcs)
        # Code pointers stored in data (R_MIPS_32) and built with lui/addiu (HI16/LO16).
        self.code_ptrs = set()
        for r in self.elf.relocs:
            if r["type"] == R_MIPS_32 and self.base <= r["addr"] < self.base + len(self.data):
                v = self.word(r["addr"])
                if self.in_code(v):
                    self.code_ptrs.add(v)
        self.code_ptrs |= self.scan_hilo_pointers()
        # Analyse every function: labels, jump tables, cross-function calls.
        self.secondary = {}
        for f in self.funcs.values():
            for pc in range(f.start, f.end, 4):
                i = decode(self.word(pc), pc)
                if i.target is not None and f.start <= i.target < f.end and i.mn != "jal":
                    f.labels.add(i.target)
            f.jt_labels = {p for p in self.code_ptrs if f.start < p < f.end}
            f.labels |= f.jt_labels
        for f in self.funcs.values():
            for pc in range(f.start, f.end, 4):
                i = decode(self.word(pc), pc)
                if i.mn in ("jal", "j", "bgezal", "bltzal") or (i.target is not None):
                    t = i.target
                    if t is None or (f.start <= t < f.end):
                        continue
                    self.ensure_entry(t)
        for p in self.code_ptrs:
            if p not in self.funcs:
                owner = self.owner(p)
                if owner and p not in owner.jt_labels:
                    self.ensure_entry(p)

    def scan_hilo_pointers(self):
        out = set()
        his = {}
        for r in self.elf.relocs:
            if r["type"] == R_MIPS_HI16:
                his[(self.word(r["addr"]) >> 16) & 31] = self.word(r["addr"]) & 0xFFFF
            elif r["type"] == R_MIPS_LO16:
                w = self.word(r["addr"])
                rs = (w >> 21) & 31
                if rs in his:
                    lo = w & 0xFFFF
                    lo = lo - 0x10000 if lo & 0x8000 else lo
                    v = ((his[rs] << 16) + lo) & 0xFFFFFFFF
                    if self.in_code(v) and (w >> 26) in (0x09, 0x0D):  # addiu / ori
                        out.add(v)
        return out

    def owner(self, a):
        import bisect
        k = bisect.bisect_right(self.sorted_starts, a) - 1
        if k < 0:
            return None
        f = self.funcs[self.sorted_starts[k]]
        return f if f.start <= a < f.end else None

    def ensure_entry(self, t):
        if t in self.funcs or t in self.secondary:
            return
        f = self.owner(t)
        if f is None:
            self.warnings.append(f"call/branch to non-code address {t:08X}")
            return
        f.entries.append(t)
        self.secondary[t] = f

    def func_symbol(self, a):
        if a in self.funcs:
            return self.funcs[a].cname
        if a in self.secondary:
            return f"{self.secondary[a].cname}_E{a:08X}"
        return None

    # ------------------------------------------------------------ emission
    def emit_function(self, f, entry=None):
        out = []
        start = entry if entry is not None else f.start
        name = f.cname if entry is None else f"{f.cname}_E{entry:08X}"
        if f.name in self.overrides and entry is None:
            out.append(f"void {name}(Ctx* c) {{ hle_{self.overrides[f.name]}(c); }}")
            name = name + "_orig"
        out.append(f"// {f.name} [{f.start:08X}-{f.end:08X}]" +
                   (f" entry {entry:08X}" if entry is not None else ""))
        out.append(f"void {name}(Ctx* c) {{")
        pid = len(self.prof_names)
        self.prof_names.append(name.replace("_orig", ""))
        out.append(f"\tPROF_HIT({pid});")
        labels = {l for l in f.labels if l >= start}
        jt = sorted(l for l in f.jt_labels if l >= start)
        self.cur = f
        self.cur_labels = labels
        self.cur_jt = jt
        self.cur_start = start
        pc = start
        skip_delay = set()
        while pc < f.end:
            if pc in skip_delay:  # already emitted as part of the preceding branch
                pc += 4
                continue
            if pc in labels or pc == start:
                out.append(f"L_{pc:08X}:")
            i = decode(self.word(pc), pc)
            if i.has_delay:
                d = decode(self.word(pc + 4), pc + 4) if pc + 4 < f.end else decode(0, pc + 4)
                code = self.emit_control(i, d)
                out.append(f"\t/*{pc:08X}*/ {code}")
                if pc + 4 in labels:  # delay slot is also a jump target
                    labels.add(pc + 8)
                    out.append(f"\tgoto L_{pc + 8:08X};")
                    out.append(f"L_{pc + 4:08X}:")
                    out.append(f"\t/*{pc + 4:08X}*/ {self.emit_simple(d)}")
                skip_delay.add(pc + 4)
                pc += 4
                continue
            out.append(f"\t/*{pc:08X}*/ {self.emit_simple(i)}")
            pc += 4
        # fell off the end (last insn was not a return) -> continue into next function
        out.append(f"\tee_fallthrough(c, 0x{f.end:08X}u);")
        out.append("}")
        return "\n".join(out)

    # ---- control flow
    def goto_or_call(self, t, tail=True):
        f = self.cur
        if self.cur_start <= t < f.end and t in self.cur_labels:
            return f"goto L_{t:08X};"
        if f.start <= t < f.end:
            # Branch backwards before a secondary entry's start: tail into the full function.
            sym = self.func_symbol(t)
            if sym is None:
                self.ensure_entry(t)
                sym = self.func_symbol(t)
            return f"{{ {sym}(c); return; }}"
        sym = self.func_symbol(t)
        if sym is None:
            return f"{{ ee_call_indirect(c, 0x{t:08X}u); return; }}"
        return f"{{ {sym}(c); return; }}" if tail else f"{sym}(c);"

    def cond(self, i):
        rs, rt = f"GPR({i.rs})", f"GPR({i.rt})"
        m = i.mn
        if m in ("beq", "beql"):
            return "true" if i.rs == i.rt else f"({rs} == {rt})"
        if m in ("bne", "bnel"):
            return f"({rs} != {rt})"
        if m in ("blez", "blezl"): return f"((s64){rs} <= 0)"
        if m in ("bgtz", "bgtzl"): return f"((s64){rs} > 0)"
        if m in ("bltz", "bltzl", "bltzal", "bltzall"): return f"((s64){rs} < 0)"
        if m in ("bgez", "bgezl", "bgezal", "bgezall"):
            return "true" if i.rs == 0 else f"((s64){rs} >= 0)"
        if m.startswith("bc1"): return "FPU_C" if m[3] == "t" else "!FPU_C"
        if m.startswith("bc0"): return "c->cpcond0" if m[3] == "t" else "!c->cpcond0"
        if m.startswith("bc2"): return "c->vu0_busy" if m[3] == "t" else "!c->vu0_busy"
        raise ValueError(m)

    def emit_control(self, i, d):
        m = i.mn
        ds = self.emit_simple(d)
        ret_addr = f"0x{i.pc + 8:08X}u"
        if m == "jal":
            sym = self.func_symbol(i.target)
            call = f"{sym}(c);" if sym else f"ee_call_indirect(c, 0x{i.target:08X}u);"
            return f"{{ {ds} GPR(31) = {ret_addr}; {call} }}"
        if m == "j":
            return f"{{ {ds} {self.goto_or_call(i.target)} }}"
        if m == "jr":
            if i.rs == 31:
                return f"{{ {ds} return; }}"
            t = f"(u32)GPR({i.rs})"
            if self.cur_jt:
                cases = " ".join(f"case 0x{l:08X}u: goto L_{l:08X};" for l in self.cur_jt)
                return (f"{{ u32 _t = {t}; {ds} switch (_t) {{ {cases} "
                        f"default: ee_call_indirect(c, _t); return; }} }}")
            return f"{{ u32 _t = {t}; {ds} ee_call_indirect(c, _t); return; }}"
        if m == "jalr":
            link = f"GPR({i.rd}) = {ret_addr};" if i.rd else ""
            return f"{{ u32 _t = (u32)GPR({i.rs}); {ds} {link} ee_call_indirect(c, _t); }}"
        # conditional branches
        cnd = self.cond(i)
        link = f"GPR(31) = {ret_addr}; " if m in ("bltzal", "bgezal", "bltzall", "bgezall") else ""
        if m in ("bltzal", "bgezal", "bltzall", "bgezall"):
            sym = self.func_symbol(i.target)
            call = f"{sym}(c);" if sym else f"ee_call_indirect(c, 0x{i.target:08X}u);"
            if m in LIKELY:
                return f"{{ if ({cnd}) {{ {ds} {link}{call} }} }}"
            return f"{{ bool _b = {cnd}; {ds} if (_b) {{ {link}{call} }} }}"
        g = self.goto_or_call(i.target)
        if self.is_spin_loop(i):
            # short read-only polling loop: let the runtime deliver interrupts / advance time
            g = f"{{ ee_spin(c, 0x{i.pc:08X}u); {g} }}"
        if m in LIKELY:
            return f"if ({cnd}) {{ {ds} {g} }}"
        if cnd == "true":
            return f"{{ {ds} {g} }}"
        return f"{{ bool _b = {cnd}; {ds} if (_b) {g} }}"

    SIDE_EFFECTS = {"sb", "sh", "sw", "sd", "sq", "swl", "swr", "sdl", "sdr", "swc1", "sqc2",
                    "jal", "jalr", "syscall", "bgezal", "bltzal", "vcallms", "vcallmsr"}

    LOADS = {"lb", "lbu", "lh", "lhu", "lw", "lwu", "ld", "lq", "lwl", "lwr", "ldl", "ldr", "lwc1", "lqc2"}
    RT_WRITERS = {"addiu", "addi", "daddiu", "daddi", "lui", "andi", "ori", "xori", "slti", "sltiu",
                  "lb", "lbu", "lh", "lhu", "lw", "lwu", "ld", "lq", "lwl", "lwr", "ldl", "ldr",
                  "mfc0", "mfc1", "cfc1", "qmfc2", "cfc2"}

    @classmethod
    def gpr_written(cls, i):
        if i.mn in cls.RT_WRITERS:
            return i.rt
        if i.mn in ("jal", "bgezal", "bltzal", "bltzall", "bgezall"):
            return 31
        if i.op in (0, 0x1C) and i.mn not in ("jr", "syscall", "break", "sync", "mthi", "mtlo", "mthi1",
                                               "mtlo1", "mtsa", "pmthi", "pmtlo", "mult", "multu", "div",
                                               "divu", "mult1", "multu1", "div1", "divu1", "madd", "maddu",
                                               "teq", "tne", "tge", "tgeu", "tlt", "tltu"):
            return i.rd
        if i.mn in ("mult", "multu", "mult1", "multu1", "madd", "maddu", "madd1", "maddu1"):
            return i.rd
        return None

    def is_spin_loop(self, br):
        """A short backward loop that only re-reads the same memory (a poll of a flag or a
        hardware register). Loops that walk through memory (memchr, strlen, ...) or only
        count are not polls."""
        t = br.target
        if t is None or t > br.pc or br.pc - t > 48 or not (self.cur.start <= t < self.cur.end):
            return False
        insns = [decode(self.word(pc), pc) for pc in range(t, br.pc + 8, 4)]
        if any(i.mn in self.SIDE_EFFECTS for i in insns):
            return False
        loads = [i for i in insns if i.mn in self.LOADS]
        if not loads:
            return False
        # Registers that *advance* each iteration: updated from their own value (p += 4) or
        # loaded from memory (p = p->next). Re-materialised constants (lui) don't count.
        advancing = set()
        for i in insns:
            w = self.gpr_written(i)
            if w in (None, 0):
                continue
            if i.mn in self.LOADS or w in (i.rs, i.rt) and i.mn not in ("lui",):
                advancing.add(w)
        return all(l.rs not in advancing for l in loads)

    # ---- straight-line instructions
    def emit_simple(self, i):
        m = i.mn
        rs, rt, rd, sa = i.rs, i.rt, i.rd, i.sa
        S, T, D = f"GPR({rs})", f"GPR({rt})", f"GPR({rd})"
        simm, imm = i.simm, i.imm
        ea = f"(u32)(GPR({rs}) + {simm})" if simm else f"(u32)GPR({rs})"

        def W(dst, expr):
            return f"{dst} = {expr};" if not dst.endswith("(0)") else f"(void)({expr});"

        if m == "nop": return ";"
        if m is None:
            self.unimpl["<invalid>"] += 1
            return f"ee_unimpl(c, 0x{i.pc:08X}u, 0x{i.word:08X}u);"
        # integer ALU
        if m in ("addiu", "addi"): return "" if rt == 0 else f"{T} = S32((u32){S} + {simm});"
        if m in ("daddiu", "daddi"): return "" if rt == 0 else f"{T} = {S} + (s64){simm};"
        if m == "lui": return "" if rt == 0 else f"{T} = S32(0x{imm << 16:08X}u);"
        if m == "andi": return "" if rt == 0 else f"{T} = {S} & 0x{imm:X}u;"
        if m == "ori": return "" if rt == 0 else f"{T} = {S} | 0x{imm:X}u;"
        if m == "xori": return "" if rt == 0 else f"{T} = {S} ^ 0x{imm:X}u;"
        if m == "slti": return "" if rt == 0 else f"{T} = (s64){S} < (s64){simm};"
        if m == "sltiu": return "" if rt == 0 else f"{T} = {S} < (u64)(s64){simm};"
        if rd == 0 and m in ("addu", "add", "subu", "sub", "daddu", "dadd", "dsubu", "dsub", "and",
                             "or", "xor", "nor", "slt", "sltu", "sll", "srl", "sra", "sllv", "srlv",
                             "srav", "dsll", "dsrl", "dsra", "dsll32", "dsrl32", "dsra32", "dsllv",
                             "dsrlv", "dsrav", "movz", "movn", "mfhi", "mflo", "mfhi1", "mflo1", "mfsa"):
            return ";"
        if m in ("addu", "add"): return f"{D} = S32((u32){S} + (u32){T});"
        if m in ("subu", "sub"): return f"{D} = S32((u32){S} - (u32){T});"
        if m in ("daddu", "dadd"): return f"{D} = {S} + {T};"
        if m in ("dsubu", "dsub"): return f"{D} = {S} - {T};"
        if m == "and": return f"{D} = {S} & {T};"
        if m == "or": return f"{D} = {S} | {T};"
        if m == "xor": return f"{D} = {S} ^ {T};"
        if m == "nor": return f"{D} = ~({S} | {T});"
        if m == "slt": return f"{D} = (s64){S} < (s64){T};"
        if m == "sltu": return f"{D} = {S} < {T};"
        if m == "sll": return f"{D} = S32((u32){T} << {sa});"
        if m == "srl": return f"{D} = S32((u32){T} >> {sa});"
        if m == "sra": return f"{D} = S32((s32){T} >> {sa});"
        if m == "sllv": return f"{D} = S32((u32){T} << ({S} & 31));"
        if m == "srlv": return f"{D} = S32((u32){T} >> ({S} & 31));"
        if m == "srav": return f"{D} = S32((s32){T} >> ({S} & 31));"
        if m == "dsll": return f"{D} = {T} << {sa};"
        if m == "dsrl": return f"{D} = {T} >> {sa};"
        if m == "dsra": return f"{D} = (u64)((s64){T} >> {sa});"
        if m == "dsll32": return f"{D} = {T} << {sa + 32};"
        if m == "dsrl32": return f"{D} = {T} >> {sa + 32};"
        if m == "dsra32": return f"{D} = (u64)((s64){T} >> {sa + 32});"
        if m == "dsllv": return f"{D} = {T} << ({S} & 63);"
        if m == "dsrlv": return f"{D} = {T} >> ({S} & 63);"
        if m == "dsrav": return f"{D} = (u64)((s64){T} >> ({S} & 63));"
        if m == "movz": return f"if ({T} == 0) {D} = {S};"
        if m == "movn": return f"if ({T} != 0) {D} = {S};"
        if m == "mfhi": return f"{D} = c->hi.ud[0];"
        if m == "mflo": return f"{D} = c->lo.ud[0];"
        if m == "mfhi1": return f"{D} = c->hi.ud[1];"
        if m == "mflo1": return f"{D} = c->lo.ud[1];"
        if m == "mthi": return f"c->hi.ud[0] = {S};"
        if m == "mtlo": return f"c->lo.ud[0] = {S};"
        if m == "mthi1": return f"c->hi.ud[1] = {S};"
        if m == "mtlo1": return f"c->lo.ud[1] = {S};"
        if m == "mfsa": return f"{D} = c->sa;"
        if m == "mtsa": return f"c->sa = {S} & 0x7F;"
        if m == "mtsab": return f"c->sa = (((u32){S} & 15) ^ ({imm} & 15)) * 8;"
        if m == "mtsah": return f"c->sa = (((u32){S} & 7) ^ ({imm} & 7)) * 16;"
        if m in ("mult", "multu", "mult1", "multu1", "madd", "maddu", "madd1", "maddu1",
                 "div", "divu", "div1", "divu1"):
            return f"ee_{m}(c, {rd}, {rs}, {rt});"
        if m == "plzcw": return f"ee_plzcw(c, {rd}, {rs});"
        # loads / stores
        if m == "lb": return W(T, f"(u64)(s64)(s8)rd8({ea})")
        if m == "lbu": return W(T, f"(u64)rd8({ea})")
        if m == "lh": return W(T, f"(u64)(s64)(s16)rd16({ea})")
        if m == "lhu": return W(T, f"(u64)rd16({ea})")
        if m == "lw": return W(T, f"S32(rd32({ea}))")
        if m == "lwu": return W(T, f"(u64)rd32({ea})")
        if m == "ld": return W(T, f"rd64({ea})")
        if m == "lq": return f"rd128({ea} & ~15u, &c->r[{rt}]);" if rt else ";"
        if m == "sb": return f"wr8({ea}, (u8){T});"
        if m == "sh": return f"wr16({ea}, (u16){T});"
        if m == "sw": return f"wr32({ea}, (u32){T});"
        if m == "sd": return f"wr64({ea}, {T});"
        if m == "sq": return f"wr128({ea} & ~15u, &c->r[{rt}]);"
        if m in ("lwl", "lwr", "ldl", "ldr"):
            return f"ee_{m}(c, {rt}, {ea});" if rt else ";"
        if m in ("swl", "swr", "sdl", "sdr"):
            return f"ee_{m}(c, {rt}, {ea});"
        if m == "lwc1": return f"c->f[{rt}].u = rd32({ea});"
        if m == "swc1": return f"wr32({ea}, c->f[{rt}].u);"
        if m == "lqc2": return f"rd128({ea} & ~15u, &c->vf[{rt}]);" if rt else ";"
        if m == "sqc2": return f"wr128({ea} & ~15u, &c->vf[{rt}]);"
        if m in ("cache", "pref", "sync"): return ";"
        if m == "syscall": return f"c->pc = 0x{i.pc:08X}u; ee_syscall(c);"
        if m == "break": return f"ee_break(c, 0x{i.pc:08X}u);"
        if m in ("teq", "tne", "tge", "tgeu", "tlt", "tltu"):
            op = {"teq": "==", "tne": "!=", "tge": ">=", "tgeu": ">=", "tlt": "<", "tltu": "<"}[m]
            cast = "(u64)" if m.endswith("u") else "(s64)"
            return f"if ({cast}{S} {op} {cast}{T}) ee_trap(c, 0x{i.pc:08X}u);"
        if m in ("teqi", "tnei", "tgei", "tgeiu", "tlti", "tltiu"):
            return ";"
        # MMI (128-bit integer SIMD)
        if m in MMI_IMPL:
            if rd == 0 and m not in ("pmthi", "pmtlo", "pmthl"):
                return ";"
            return f"mmi_{m}(c, {rd}, {rs}, {rt}, {sa});"
        # COP0
        if m == "mfc0": return W(T, f"S32(ee_mfc0(c, {rd}))")
        if m == "mtc0": return f"ee_mtc0(c, {rd}, (u32){T});"
        if m in ("ei", "di"): return f"c->cop0[12] = {'c->cop0[12] | 0x10000' if m == 'ei' else 'c->cop0[12] & ~0x10000u'};"
        if m in ("tlbr", "tlbwi", "tlbwr", "tlbp"): return ";"
        if m == "eret": return "ee_eret(c); return;"
        # COP1 (FPU)
        if m == "mfc1": return W(T, f"S32(c->f[{i.fs}].u)")
        if m == "mtc1": return f"c->f[{i.fs}].u = (u32){T};"
        if m == "cfc1": return W(T, f"S32({'c->fcr31' if i.fs == 31 else '0x2E30u'})")
        if m == "ctc1": return f"c->fcr31 = (u32){T};" if i.fs == 31 else ";"
        if m in FPU_IMPL:
            return FPU_IMPL[m].format(d=i.fd, s=i.fs, t=i.ft)
        # COP2 (VU0 macro)
        if m == "qmfc2": return f"c->r[{rt}] = c->vf[{rd}];" if rt else ";"
        if m == "qmtc2": return f"if ({rd}) c->vf[{rd}] = c->r[{rt}];"
        if m == "cfc2": return W(T, f"S32(vu0_cfc2(c, {rd}))")
        if m == "ctc2": return f"vu0_ctc2(c, {rd}, (u32){T});"
        if m == "vcallms": return f"vu0_callms(c, {((i.word >> 6) & 0x7FFF) * 8}u);"
        if m == "vcallmsr": return "vu0_callms(c, (c->vi[27] & 0xFFFF) * 8u);"
        if m.startswith("v"):
            return self.emit_vu(i)
        self.unimpl[m] += 1
        return f"ee_unimpl(c, 0x{i.pc:08X}u, 0x{i.word:08X}u); /* {m} */"

    def emit_vu(self, i):
        m, w = i.mn, i.word
        dest = (w >> 21) & 15
        ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        bc = w & 3
        fsf, ftf = (w >> 21) & 3, (w >> 23) & 3
        if m in ("vnop", "vwaitq"): return ";"
        # broadcast arithmetic: vaddx, vmaddax, ...
        mt = re.fullmatch(r"v(add|sub|madd|msub|mul|max|mini)(a?)([xyzw])", m)
        if mt:
            op, acc, _ = mt.groups()
            return f"vu_{op}{acc}(c, {dest}, {fd}, {fs}, VU_BC(c, {ft}, {bc}));"
        mt = re.fullmatch(r"v(add|sub|madd|msub|mul|max|mini)(a?)([qi])", m)
        if mt:
            op, acc, r = mt.groups()
            src = "c->Q" if r == "q" else "c->I"
            return f"vu_{op}{acc}(c, {dest}, {fd}, {fs}, VU_SC({src}));"
        mt = re.fullmatch(r"v(add|sub|madd|msub|mul|max|mini)(a?)", m)
        if mt:
            op, acc = mt.groups()
            return f"vu_{op}{acc}(c, {dest}, {fd}, {fs}, VU_V(c, {ft}));"
        if m == "vopmula": return f"vu_opmula(c, {fs}, {ft});"
        if m == "vopmsub": return f"vu_opmsub(c, {fd}, {fs}, {ft});"
        if m == "vdiv": return f"vu_div(c, {fs}, {fsf}, {ft}, {ftf});"
        if m == "vsqrt": return f"vu_sqrt(c, {ft}, {ftf});"
        if m == "vrsqrt": return f"vu_rsqrt(c, {fs}, {fsf}, {ft}, {ftf});"
        if m == "vmove": return f"vu_move(c, {dest}, {ft}, {fs});"
        if m == "vmr32": return f"vu_mr32(c, {dest}, {ft}, {fs});"
        if m == "vabs": return f"vu_abs(c, {dest}, {ft}, {fs});"
        if m.startswith("vitof"): return f"vu_itof(c, {dest}, {ft}, {fs}, {m[5:]});"
        if m.startswith("vftoi"): return f"vu_ftoi(c, {dest}, {ft}, {fs}, {m[5:]});"
        if m == "vclipw": return f"vu_clip(c, {fs}, {ft});"
        if m == "viadd": return f"vu_iset(c, {fd}, c->vi[{fs}] + c->vi[{ft}]);"
        if m == "visub": return f"vu_iset(c, {fd}, c->vi[{fs}] - c->vi[{ft}]);"
        if m == "viand": return f"vu_iset(c, {fd}, c->vi[{fs}] & c->vi[{ft}]);"
        if m == "vior": return f"vu_iset(c, {fd}, c->vi[{fs}] | c->vi[{ft}]);"
        if m == "viaddi":
            im = (w >> 6) & 31
            im = im - 32 if im & 16 else im
            return f"vu_iset(c, {ft}, c->vi[{fs}] + ({im}));"
        if m == "vmtir": return f"vu_iset(c, {ft}, c->vf[{fs}].uw[{fsf}] & 0xFFFF);"
        if m == "vmfir": return f"vu_mfir(c, {dest}, {ft}, {fs});"
        if m in ("vlqi", "vsqi", "vlqd", "vsqd", "vilwr", "viswr",
                 "vrnext", "vrget", "vrinit", "vrxor"):
            return f"vu_{m[1:]}(c, {dest}, {ft}, {fs}, {fsf});"
        self.unimpl[m] += 1
        return f"ee_unimpl(c, 0x{i.pc:08X}u, 0x{i.word:08X}u); /* {m} */"

    # ------------------------------------------------------------ output
    def run(self, outdir, per_file=3000):
        os.makedirs(outdir, exist_ok=True)
        funcs = list(self.funcs.values())
        bodies, done = [], set()
        while True:  # emitting can discover new secondary entries; repeat until stable
            todo = [(f, None) for f in funcs if (f.start, None) not in done]
            todo += [(f, e) for f in funcs for e in f.entries if (f.start, e) not in done]
            if not todo:
                break
            for f, e in todo:
                done.add((f.start, e))
                bodies.append(self.emit_function(f, e))
        decls = []
        table = []
        for f in funcs:
            decls.append(f"void {f.cname}(Ctx* c);")
            if f.name in self.overrides:
                decls.append(f"void {f.cname}_orig(Ctx* c);")
            table.append(f"\t{{0x{f.start:08X}u, {f.cname}, \"{f.name}\"}},")
            for e in sorted(f.entries):
                n = f"{f.cname}_E{e:08X}"
                decls.append(f"void {n}(Ctx* c);")
                table.append(f"\t{{0x{e:08X}u, {n}, \"{f.name}+0x{e - f.start:X}\"}},")
        hle = sorted(set(self.overrides.values()))
        with open(os.path.join(outdir, "recomp_funcs.h"), "w") as fh:
            fh.write("// Auto-generated. Do not edit.\n#pragma once\n#include \"ee.h\"\n")
            fh.write("\n".join(f"void hle_{h}(Ctx* c);" for h in hle) + "\n")
            fh.write("\n".join(decls) + "\n")
        table.sort(key=lambda s: int(s.split("0x")[1][:8], 16))
        with open(os.path.join(outdir, "recomp_table.cpp"), "w") as fh:
            fh.write("// Auto-generated. Do not edit.\n#include \"recomp_funcs.h\"\n")
            fh.write("const FuncEntry g_func_table[] = {\n" + "\n".join(table) + "\n};\n")
            fh.write(f"const unsigned g_func_count = {len(table)};\n")
            fh.write(f"const unsigned g_entry_point = 0x{self.elf.entry:08X}u;\n")
        # Game symbol table (functions and global variables with sizes) for the mod API's
        # ct3::symbol() lookups. Generated from the user's own executable, like the code.
        seen = set(); rows = []
        for sy in self.elf.symbols:
            nm = sy["name"]
            if sy["type"] not in (1, 2) or not nm or nm in seen or not sy["value"]:
                continue
            if not all(32 < ord(ch) < 127 and ch not in '"\\' for ch in nm):
                continue
            seen.add(nm)
            rows.append((sy["value"], sy["size"], 1 if sy["type"] == 2 else 0, nm))
        rows.sort()
        with open(os.path.join(outdir, "ct3_symbols.cpp"), "w") as fh:
            fh.write("// Auto-generated from the game executable's symbol table. Do not edit.\n")
            fh.write("struct Ct3Symbol { unsigned addr, size; unsigned char is_func; const char* name; };\n")
            fh.write("extern const Ct3Symbol g_ct3_symbols[]; extern const unsigned g_ct3_symbol_count;\n")
            fh.write("const Ct3Symbol g_ct3_symbols[] = {\n")
            fh.write("\n".join(f'\t{{0x{a:08X}u, {sz}u, {f}, "{n}"}},' for a, sz, f, n in rows))
            fh.write(f"\n}};\nconst unsigned g_ct3_symbol_count = {len(rows)};\n")
        with open(os.path.join(outdir, "recomp_prof.cpp"), "w") as fh:
            fh.write("// Auto-generated. Function names for the optional profiler (CT3_PROFILE).\n")
            fh.write("#include \"ee.h\"\n")
            fh.write("extern const unsigned g_prof_count;\nextern const char* const g_prof_names[];\n")
            fh.write(f"const unsigned g_prof_count = {len(self.prof_names)};\n")
            fh.write("const char* const g_prof_names[] = {\n" + ",\n".join(f'\t"{n}"' for n in self.prof_names) + "\n};\n")
            fh.write(f"unsigned g_prof[{len(self.prof_names)}];\n")
        # Group bodies into translation units of ~per_file lines
        files, cur, n = [], [], 0
        for b in bodies:
            cur.append(b)
            n += b.count("\n")
            if n >= per_file:
                files.append(cur); cur, n = [], 0
        if cur:
            files.append(cur)
        for k, chunk in enumerate(files):
            with open(os.path.join(outdir, f"recomp_{k:03d}.cpp"), "w") as fh:
                fh.write("// Auto-generated. Do not edit.\n#include \"recomp_funcs.h\"\n\n")
                fh.write("\n\n".join(chunk) + "\n")
        # Data image (initialised part of the section) for the loader
        with open(os.path.join(outdir, "image.bin"), "wb") as fh:
            fh.write(self.data)
        with open(os.path.join(outdir, "image_info.txt"), "w") as fh:
            fh.write(f"base 0x{self.base:08X}\nsize 0x{len(self.data):X}\n"
                     f"entry 0x{self.elf.entry:08X}\n")
        return len(files), len(table)


MMI_IMPL = {"paddw", "psubw", "pcgtw", "pmaxw", "paddh", "psubh", "pcgth", "pmaxh", "paddb",
            "psubb", "pcgtb", "paddsw", "psubsw", "pextlw", "ppacw", "paddsh", "psubsh", "pextlh",
            "ppach", "paddsb", "psubsb", "pextlb", "ppacb", "pabsw", "pceqw", "pminw", "pabsh",
            "pceqh", "pminh", "pceqb", "padduw", "psubuw", "pextuw", "padduh", "psubuh", "pextuh",
            "paddub", "psubub", "pextub", "qfsrv", "pmfhi", "pmflo", "pinth", "pcpyld", "pand",
            "pxor", "pexeh", "prevh", "pexew", "prot3w", "pmthi", "pmtlo", "pinteh", "pcpyud",
            "por", "pnor", "pexch", "pcpyh", "pexcw", "psllh", "psrlh", "psrah", "psllw", "psrlw",
            "psraw", "psllvw", "psrlvw", "psravw", "pmultw", "pmultuw", "pmaddw", "pmadduw",
            "pmulth", "pmfhl", "pmthl"}

FPU_IMPL = {
    "add.s": "c->f[{d}].f = fpu_add(c->f[{s}].f, c->f[{t}].f);",
    "sub.s": "c->f[{d}].f = fpu_sub(c->f[{s}].f, c->f[{t}].f);",
    "mul.s": "c->f[{d}].f = fpu_mul(c->f[{s}].f, c->f[{t}].f);",
    "div.s": "c->f[{d}].f = fpu_div(c, c->f[{s}].f, c->f[{t}].f);",
    "sqrt.s": "c->f[{d}].f = fpu_sqrt(c->f[{t}].f);",
    "rsqrt.s": "c->f[{d}].f = fpu_rsqrt(c, c->f[{s}].f, c->f[{t}].f);",
    "abs.s": "c->f[{d}].u = c->f[{s}].u & 0x7FFFFFFFu;",
    "neg.s": "c->f[{d}].u = c->f[{s}].u ^ 0x80000000u;",
    "mov.s": "c->f[{d}].u = c->f[{s}].u;",
    "adda.s": "c->facc.f = fpu_add(c->f[{s}].f, c->f[{t}].f);",
    "suba.s": "c->facc.f = fpu_sub(c->f[{s}].f, c->f[{t}].f);",
    "mula.s": "c->facc.f = fpu_mul(c->f[{s}].f, c->f[{t}].f);",
    "madd.s": "c->f[{d}].f = fpu_add(c->facc.f, fpu_mul(c->f[{s}].f, c->f[{t}].f));",
    "msub.s": "c->f[{d}].f = fpu_sub(c->facc.f, fpu_mul(c->f[{s}].f, c->f[{t}].f));",
    "madda.s": "c->facc.f = fpu_add(c->facc.f, fpu_mul(c->f[{s}].f, c->f[{t}].f));",
    "msuba.s": "c->facc.f = fpu_sub(c->facc.f, fpu_mul(c->f[{s}].f, c->f[{t}].f));",
    "max.s": "c->f[{d}].f = fpu_max(c->f[{s}].f, c->f[{t}].f);",
    "min.s": "c->f[{d}].f = fpu_min(c->f[{s}].f, c->f[{t}].f);",
    "cvt.w.s": "c->f[{d}].u = (u32)fpu_cvtw(c->f[{s}].f);",
    "cvt.s.w": "c->f[{d}].f = (float)(s32)c->f[{s}].u;",
    "c.f.s": "FPU_SETC(false);",
    "c.eq.s": "FPU_SETC(c->f[{s}].f == c->f[{t}].f);",
    "c.lt.s": "FPU_SETC(c->f[{s}].f < c->f[{t}].f);",
    "c.le.s": "FPU_SETC(c->f[{s}].f <= c->f[{t}].f);",
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("outdir")
    ap.add_argument("--overrides", action="append", default=[],
                    help="file with lines: <symbol> [hle_name] (may be given several times; mods/hooks.txt is added automatically)")
    a = ap.parse_args()
    ov = {}
    files = list(a.overrides)
    mods_hooks = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "mods", "hooks.txt")
    if os.path.exists(mods_hooks) and os.path.abspath(mods_hooks) not in [os.path.abspath(f) for f in files]:
        files.append(mods_hooks)
    for path in files:
        if not os.path.exists(path):
            continue
        for line in open(path):
            line = line.split("#")[0].split()
            if line:
                ov[line[0]] = line[1] if len(line) > 1 else line[0]
    r = Recompiler(a.elf, ov)
    nfiles, nfuncs = r.run(a.outdir)
    print(f"functions: {nfuncs}  files: {nfiles}  secondary entries: {len(r.secondary)}")
    print(f"code pointers found: {len(r.code_ptrs)}")
    if r.unimpl:
        print("unimplemented:", dict(r.unimpl))
    missing = set(ov) - {f.name for f in r.funcs.values()}
    if missing:
        print("override symbols not found:", sorted(missing))
    for w in r.warnings[:20]:
        print("warning:", w)
    if len(r.warnings) > 20:
        print(f"... {len(r.warnings) - 20} more warnings")


if __name__ == "__main__":
    main()
