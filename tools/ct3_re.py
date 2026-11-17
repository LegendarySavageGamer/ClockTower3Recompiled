#!/usr/bin/env python3
"""Clock Tower 3 reverse-engineering helper. Reads the game executable (SLUS_206.33) and, for
the script opcodes, the recompiled code in gen/. Nothing game-derived is stored in the repo:
run it on your own copy.

  python3 tools/ct3_re.py symbols [substring]   functions + globals (address, size, name)
  python3 tools/ct3_re.py var <name|0xaddr>     which global variable contains an address
  python3 tools/ct3_re.py xcmds                 the 256 event-script extended commands
  python3 tools/ct3_re.py opcodes               event-script opcodes handled by ssTrigExecuteActCmd
  python3 tools/ct3_re.py rooms                 scene id -> room code table
  python3 tools/ct3_re.py groups                function name prefixes (subsystems) with counts
  python3 tools/ct3_re.py scripts <dump> [actor] disassemble event scripts from a scripts_sceneN.bin
                                                dump (made by the debug_info mod with CT3_WATCH=1)
  python3 tools/ct3_re.py scripts-test <dump>    reassemble every actor and compare byte-for-byte
  python3 tools/ct3_re.py asm <in.txt> <out>     assemble a script; out = .bin or .h (C array for a mod)
"""
import bisect, os, re, struct, sys
from collections import Counter

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elf import Elf  # noqa: E402


class Game:
    def __init__(self, path):
        self.elf = Elf(path)
        sec = self.elf.section("main")
        self.base, self.data = sec.addr, sec.data
        self.syms = {}
        for s in self.elf.symbols:
            if s["name"] and s["value"] and s["type"] in (0, 1, 2):
                self.syms.setdefault(s["name"], (s["value"], s["size"], s["type"]))
        self.funcs = {a: n for n, (a, sz, t) in self.syms.items() if t == 2}
        self.objs = sorted((a, sz, n) for n, (a, sz, t) in self.syms.items() if t == 1)
        self._oa = [o[0] for o in self.objs]

    def u32(self, a):
        return struct.unpack_from("<I", self.data, a - self.base)[0]

    def cstr(self, a, n=64):
        o = a - self.base
        b = self.data[o:o + n]
        return b.split(b"\0")[0].decode("latin1")

    def owner(self, a):
        i = bisect.bisect_right(self._oa, a) - 1
        if i < 0:
            return None
        oa, sz, n = self.objs[i]
        return (n, a - oa, sz) if a < oa + max(sz, 1) else None

    @property
    def gp(self):
        return self.syms.get("_gp", (0,))[0]


def cmd_symbols(g, flt=""):
    for n, (a, sz, t) in sorted(g.syms.items(), key=lambda kv: kv[1][0]):
        if t in (1, 2) and flt.lower() in n.lower():
            print(f"{a:08X} {sz:7d} {'func' if t == 2 else 'data'} {n}")


def cmd_var(g, what):
    a = int(what, 16) if what.lower().startswith("0x") else g.syms[what][0]
    print(g.owner(a))


def cmd_xcmds(g):
    t = g.syms["ssXcmd_functions"][0]
    for i in range(256):
        print(f"{i:3d}  {g.funcs.get(g.u32(t + 4 * i), hex(g.u32(t + 4 * i)))}")


def cmd_opcodes(g):
    path = None
    for f in sorted(os.listdir(os.path.join(ROOT, "gen"))):
        if f.startswith("recomp_") and f.endswith(".cpp") and "void ssTrigExecuteActCmd_" in open(os.path.join(ROOT, "gen", f)).read():
            path = os.path.join(ROOT, "gen", f)
    if not path:
        sys.exit("gen/ has no ssTrigExecuteActCmd - run tools/recomp.py first")
    src = open(path).read()
    body = src[src.index("void ssTrigExecuteActCmd_"):]
    body = body[:body.index("\n}")]
    ops, val = {}, None
    for line in body.splitlines()[:900]:
        m = re.findall(r"GPR\(3\) = S32\(\(u32\)GPR\(0\) \+ (-?\d+)\)", line)
        j = re.search(r"_b = \(GPR\(2\) == GPR\(3\)\);.*goto (L_[0-9A-F]+)", line)
        if j and val is not None:
            ops[val] = j.group(1)
        if m:
            val = int(m[-1])
        if "GPR(3) = GPR(0) | 0xFFFEu" in line:
            val = 0xFFFE
    for k in sorted(ops):
        print(f"{k:5d} (0x{k:04X})  handler {ops[k]}")


def cmd_rooms(g):
    ids, sz, _ = g.syms["RoomIdTbl"]
    names = g.syms["RoomNameTbl"][0]
    for i in range(sz // 4):
        print(f"scene {g.u32(ids + 4 * i):5d} (0x{g.u32(ids + 4 * i):04X})  room {g.cstr(g.u32(names + 4 * i))}")


def cmd_groups(g):
    c = Counter(re.match(r"^([a-z]+|[A-Z]+_|[A-Z][a-z]+)", n).group(1) for n in g.funcs.values() if re.match(r"^([a-z]+|[A-Z]+_|[A-Z][a-z]+)", n))
    for p, n in c.most_common(60):
        print(f"{n:5d}  {p}")


def _xcmd_names(g):
    t = g.syms["ssXcmd_functions"][0]
    return [g.funcs.get(g.u32(t + 4 * i), "?") for i in range(256)]


def _load_dump(path):
    d = open(path, "rb").read()
    n = 86
    return struct.unpack_from("<%dI" % n, d, 0), memoryview(d)[4 * n:]


def cmd_scripts(g, path, which=None):
    import ct3_script as S
    ptrs, ram = _load_dump(path)
    xn = _xcmd_names(g)
    for i, p in enumerate(ptrs):
        if not p or (which is not None and int(which, 0) != i):
            continue
        try:
            print(S.disassemble(ram, p & 0x1FFFFFF, xn, label=i)); print()
        except S.ScriptError as e:
            print("actor %d: %s\n" % (i, e))


def cmd_scripts_test(g, path):
    import ct3_script as S
    ptrs, ram = _load_dump(path)
    xn = _xcmd_names(g)
    xids = {n.split("Xcmd_")[-1]: i for i, n in enumerate(xn)}
    good = total = 0
    for i, p in enumerate(ptrs):
        if not p:
            continue
        total += 1
        try:
            base = p & 0x1FFFFFF
            orig = bytes(ram[base:base + S.blob_size(ram, base)])
            new = S.assemble(S.disassemble(ram, base, xn), xids)
            if new == orig:
                good += 1
            else:
                print("actor %d: differs (%d vs %d bytes)" % (i, len(new), len(orig)))
        except S.ScriptError as e:
            print("actor %d: %s" % (i, e))
    print("%d of %d actors reassemble byte-for-byte" % (good, total))


def cmd_asm(g, src, out):
    import ct3_script as S
    xn = _xcmd_names(g)
    xids = {n.split("Xcmd_")[-1]: i for i, n in enumerate(xn)}
    blob = S.assemble(open(src).read(), xids)
    if out.endswith(".h"):
        name = re.sub(r"\W", "_", os.path.splitext(os.path.basename(out))[0])
        rows = [", ".join("0x%02X" % b for b in blob[i:i + 16]) for i in range(0, len(blob), 16)]
        open(out, "w").write("// generated by tools/ct3_re.py asm from %s\n#pragma once\n"
                             "static const unsigned char %s[%d] = {\n    %s\n};\n"
                             % (os.path.basename(src), name, len(blob), ",\n    ".join(rows)))
    else:
        open(out, "wb").write(blob)
    print("%s: %d bytes" % (out, len(blob)))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return
    g = Game(os.path.join(ROOT, "SLUS_206.33"))
    cmd, args = sys.argv[1], sys.argv[2:]
    {"symbols": cmd_symbols, "var": cmd_var, "xcmds": cmd_xcmds, "opcodes": cmd_opcodes,
     "rooms": cmd_rooms, "groups": cmd_groups, "scripts": cmd_scripts,
     "scripts-test": cmd_scripts_test, "asm": cmd_asm}[cmd](g, *args)


if __name__ == "__main__":
    main()
