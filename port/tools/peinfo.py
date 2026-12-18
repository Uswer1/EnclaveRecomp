#!/usr/bin/env python3
"""Minimal PE32 reader: architecture, subsystem, imports, exports, sections.

Used to size up the Win32 API surface of the Enclave 2002 binaries before
choosing an Android porting strategy.  No third-party deps.
"""
import struct
import sys
import os
from collections import OrderedDict

IMAGE_FILE_MACHINE = {0x14c: "x86", 0x8664: "x64", 0x1c0: "arm", 0xaa64: "arm64"}

SUBSYSTEM = {
    1: "NATIVE", 2: "GUI", 3: "CUI", 5: "OS2_CUI", 7: "POSIX_CUI",
    9: "WINCE_GUI", 10: "EFI_APP",
}

DLL_CHARACTERISTICS = {
    0x0020: "HIGH_ENTROPY_VA", 0x0040: "DYNAMIC_BASE", 0x0080: "FORCE_INTEGRITY",
    0x0100: "NX_COMPAT", 0x0200: "NO_ISOLATION", 0x0400: "NO_SEH",
    0x0800: "NO_BIND", 0x1000: "APPCONTAINER", 0x2000: "WDM_DRIVER",
    0x8000: "TERMINAL_SERVER_AWARE",
}


class PE:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        self.path = path
        d = self.data
        if d[:2] != b"MZ":
            raise ValueError("not MZ")
        e_lfanew = struct.unpack_from("<I", d, 0x3C)[0]
        if d[e_lfanew:e_lfanew + 4] != b"PE\0\0":
            raise ValueError("not PE")
        coff = e_lfanew + 4
        (self.machine, self.nsections, self.timestamp, self.symptr, self.nsymbols,
         self.size_opt, self.characteristics) = struct.unpack_from("<HHIIIHH", d, coff)
        opt = coff + 20
        self.magic = struct.unpack_from("<H", d, opt)[0]
        self.is64 = self.magic == 0x20B
        self.entry = struct.unpack_from("<I", d, opt + 16)[0]
        self.image_base = struct.unpack_from("<I", d, opt + 28)[0]
        self.section_alignment, self.file_alignment = struct.unpack_from("<II", d, opt + 32)
        self.os_ver = struct.unpack_from("<HH", d, opt + 40)
        self.subsystem_ver = struct.unpack_from("<HH", d, opt + 48)
        self.dll_characteristics = struct.unpack_from("<H", d, opt + 70)[0]
        self.size_stack_reserve = struct.unpack_from("<I", d, opt + 72)[0]
        self.subsystem = struct.unpack_from("<H", d, opt + 68)[0]
        ndirs_off = opt + (108 if self.is64 else 92)
        self.ndirs = struct.unpack_from("<I", d, ndirs_off)[0]
        dirs = []
        for i in range(min(self.ndirs, 16)):
            rva, size = struct.unpack_from("<II", d, ndirs_off + 4 + i * 8)
            dirs.append((rva, size))
        self.dirs = dirs
        self.sections = []
        sec = opt + self.size_opt
        for i in range(self.nsections):
            base = sec + i * 40
            name = d[base:base + 8].rstrip(b"\0").decode("latin-1")
            vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", d, base + 8)
            chars = struct.unpack_from("<I", d, base + 36)[0]
            self.sections.append(dict(name=name, vaddr=vaddr, vsize=vsize,
                                      rawsize=rawsize, rawptr=rawptr,
                                      chars=chars))

    def rva2off(self, rva):
        for s in self.sections:
            if s["vaddr"] <= rva < s["vaddr"] + max(s["vsize"], s["rawsize"]):
                delta = rva - s["vaddr"]
                if delta < s["rawsize"]:
                    return s["rawptr"] + delta
                return None
        return None

    def cstr(self, off, limit=512):
        if off is None:
            return None
        end = self.data.find(b"\0", off, off + limit)
        if end < 0:
            end = off + limit
        return self.data[off:end].decode("latin-1", "replace")

    def imports(self):
        out = OrderedDict()
        if len(self.dirs) < 2:
            return out
        rva, size = self.dirs[1]
        if not rva:
            return out
        off = self.rva2off(rva)
        if off is None:
            return out
        idx = 0
        while True:
            desc = off + idx * 20
            if desc + 20 > len(self.data):
                break
            ilt, ts, fc, name_rva, iat = struct.unpack_from("<IIIII", self.data, desc)
            if not (ilt or name_rva or iat):
                break
            dll = self.cstr(self.rva2off(name_rva)) or "?"
            names = []
            thunk_rva = ilt or iat
            toff = self.rva2off(thunk_rva)
            if toff:
                tsize = 4
                k = 0
                while True:
                    val = struct.unpack_from("<I", self.data, toff + k * tsize)[0]
                    if val == 0:
                        break
                    if val & 0x80000000:
                        names.append("#%d" % (val & 0xFFFF))
                    else:
                        hn = self.rva2off(val & 0x7FFFFFFF)
                        if hn is not None and hn + 2 <= len(self.data):
                            nm = self.cstr(hn + 2)
                            names.append(nm)
                    k += 1
                    if k > 20000:
                        break
            out[dll] = names
            idx += 1
        return out

    def exports(self):
        res = []
        if len(self.dirs) < 1:
            return res
        rva, size = self.dirs[0]
        if not rva:
            return res
        off = self.rva2off(rva)
        if off is None:
            return res
        (chars, ts, maj, minr, name_rva, base, nfuncs, nnames,
         addr_funcs, addr_names, addr_ords) = struct.unpack_from("<IIHHIIIIIII", self.data, off)
        dllname = self.cstr(self.rva2off(name_rva))
        foff = self.rva2off(addr_funcs)
        noff = self.rva2off(addr_names)
        ooff = self.rva2off(addr_ords)
        if noff is None:
            return [(dllname, None, i + base) for i in range(min(nfuncs, 50))]
        for i in range(nnames):
            nrva = struct.unpack_from("<I", self.data, noff + i * 4)[0]
            ordv = struct.unpack_from("<H", self.data, ooff + i * 2)[0]
            nm = self.cstr(self.rva2off(nrva))
            res.append((dllname, nm, ordv + base))
        return res

    def summary(self):
        d = self.data
        return OrderedDict(
            file=os.path.basename(self.path),
            size=len(d),
            arch=IMAGE_FILE_MACHINE.get(self.machine, hex(self.machine)),
            pe="PE32+" if self.is64 else "PE32",
            timestamp=self.timestamp,
            subsystem=SUBSYSTEM.get(self.subsystem, str(self.subsystem)),
            dll_chars=[n for b, n in sorted(DLL_CHARACTERISTICS.items()) if self.dll_characteristics & b],
            sections=[(s["name"], s["vsize"], s["rawsize"]) for s in self.sections],
        )


def main(paths):
    for p in paths:
        pe = PE(p)
        s = pe.summary()
        print("=" * 78)
        print("%-22s %-6s %-6s %-5s %10d bytes  subsystem=%s" % (
            s["file"], s["arch"], s["pe"], "", s["size"], s["subsystem"]))
        print("  dll chars: %s" % (", ".join(s["dll_chars"]) or "-"))
        imps = pe.imports()
        total = sum(len(v) for v in imps.values())
        print("  imports: %d functions from %d modules" % (total, len(imps)))
        for dll, names in imps.items():
            print("    %-24s %3d" % (dll, len(names)))
        exps = pe.exports()
        if exps:
            print("  exports: %d" % len(exps))
            for dll, nm, o in exps[:20]:
                print("    %s" % nm)
        if "-v" in sys.argv:
            for dll, names in imps.items():
                print("  -- %s" % dll)
                for n in names:
                    print("     %s" % n)


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    main(args)