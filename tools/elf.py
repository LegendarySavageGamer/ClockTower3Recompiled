"""Minimal ELF32 little-endian parser (sections, symbols, REL relocations)."""
import struct


class Section:
    def __init__(self, name, typ, flags, addr, off, size, link, info, align, entsize, data):
        self.name, self.type, self.flags, self.addr = name, typ, flags, addr
        self.off, self.size, self.link, self.info = off, size, link, info
        self.align, self.entsize, self.data = align, entsize, data


class Elf:
    def __init__(self, path):
        self.raw = raw = open(path, "rb").read()
        assert raw[:4] == b"\x7fELF", "not an ELF"
        (self.type, self.machine, _, self.entry, phoff, shoff, self.flags,
         _, phes, phn, shes, shn, shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", raw, 16)
        hdrs = [struct.unpack_from("<IIIIIIIIII", raw, shoff + i * shes) for i in range(shn)]
        strtab = hdrs[shstrndx]
        def secname(o):
            s = strtab[4] + o
            return raw[s:raw.index(b"\0", s)].decode()
        self.sections = []
        for h in hdrs:
            name, typ, flags, addr, off, size, link, info, align, entsize = h
            data = raw[off:off + size] if typ != 8 else b""
            self.sections.append(Section(secname(name), typ, flags, addr, off, size,
                                         link, info, align, entsize, data))
        self.symbols = []
        for s in self.sections:
            if s.type == 2:  # SYMTAB
                st = self.sections[s.link].data
                for i in range(s.size // 16):
                    nm, val, size, info, other, shndx = struct.unpack_from("<IIIBBH", s.data, i * 16)
                    name = st[nm:st.index(b"\0", nm)].decode(errors="replace")
                    self.symbols.append(dict(name=name, value=val, size=size,
                                             bind=info >> 4, type=info & 15, shndx=shndx, idx=i))
        self.relocs = []
        for s in self.sections:
            if s.type == 9:  # REL
                # This toolchain (MW) stores absolute addresses in r_offset.
                for i in range(s.size // 8):
                    off, info = struct.unpack_from("<II", s.data, i * 8)
                    self.relocs.append(dict(addr=off, type=info & 0xFF, sym=info >> 8))

    def section(self, name):
        return next(s for s in self.sections if s.name == name)
