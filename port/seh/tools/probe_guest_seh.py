#!/usr/bin/env python3
"""Ground-truth probe: how do the *shipped* Enclave.exe binaries use SEH?

Reads the original PE32 images (read-only) and reports, per module:

  * the IAT slots for kernel32!RaiseException / RtlUnwind /
    SetUnhandledExceptionFilter / UnhandledExceptionFilter,
  * every `call dword ptr [<iat>]` site and the function it lives in,
  * every MSVC SEH3 frame prologue
        push -1
        push <handler>
        mov  eax, fs:[0]
        push eax
        mov  fs:[0], esp
    together with the handler address it installs,
  * the disassembly of the function that installs each distinct handler,
    so the *frames* (handler argument) can be read off the artifact instead
    of assumed.

Everything here is evidence collection for port/seh/README.md; nothing is
patched and no guest code is executed.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SEH = os.path.dirname(HERE)                 # port/seh
PORT = os.path.dirname(SEH)                # port
SREC = os.path.join(PORT, "srec")
sys.path.insert(0, SREC)
sys.path.insert(0, os.path.join(PORT, "toolchain", "pylib"))
import capstone  # noqa: E402
from pe import PE  # noqa: E402

GAME = os.path.dirname(PORT)               # <repo root>
MODULES = [
    "Enclave.exe", "MSystem.dll", "MCCDyn.dll", "MXR.dll",
    "Sbz1/GameClasses.dll", "Sbz1/GameWorld.dll",
    "RndrGL.dll", "RndrD3D8.dll", "binkw32.dll",
]
WANTED = ("RaiseException", "RtlUnwind", "SetUnhandledExceptionFilter",
          "UnhandledExceptionFilter", "RtlUnwindEx")


def cs():
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    return md


def find_function_start(pe, md, rva, lo):
    """Walk back to a prologue-ish boundary (push ebp / mov ebp,esp / padding)."""
    cur = rva
    for _ in range(4096):
        if cur <= lo:
            return lo
        # try decoding from a few bytes back; accept int3/nop padding or a
        # `push ebp` (55) followed by `mov ebp,esp` (8B EC)
        for back in range(1, 8):
            p = cur - back
            b = bytes(pe.mem[p:p + 2])
            if b[:1] == b"\xcc" or (b[:2] == b"\x90\x90") or (
                    b[:1] == b"\x55" and bytes(pe.mem[p + 1:p + 3]) == b"\x8b\xec"):
                return p
        cur -= 1
    return cur


def iat_sites(pe, md, iat_va, text_lo, text_hi):
    """All `call dword ptr [iat]` / `jmp dword ptr [iat]` sites."""
    sites = []
    lo_off = iat_va
    pat = b"\xff\x15" + struct.pack("<I", lo_off)
    data = bytes(pe.mem)
    start = 0
    while True:
        k = data.find(pat, start)
        if k < 0:
            break
        if text_lo <= k < text_hi:
            sites.append(k)
        start = k + 1
    pat2 = b"\xff\x25" + struct.pack("<I", lo_off)
    start = 0
    while True:
        k = data.find(pat2, start)
        if k < 0:
            break
        if text_lo <= k < text_hi:
            sites.append(k)
        start = k + 1
    return sorted(sites)


def seh_prologues(pe, md, text_lo, text_hi):
    """Find `push -1; push imm32; mov eax,fs:[0]; push eax; mov fs:[0],esp`."""
    data = bytes(pe.mem)
    pat = (b"\x6a\xff"                       # push -1
           b"\x68")                          # push imm32
    res = []
    start = text_lo
    fs_mov = b"\x64\xa1\x00\x00\x00\x00"     # mov eax, fs:[0]
    fs_set = b"\x64\x89\x25\x00\x00\x00\x00"  # mov fs:[0], esp
    while True:
        k = data.find(pat, start, text_hi)
        if k < 0:
            break
        handler = struct.unpack_from("<I", data, k + 3)[0]
        tail = data[k + 7:k + 7 + 20]
        if tail.startswith(fs_mov) and tail[6] == 0x50 and fs_set in tail[7:]:
            res.append((k, handler))
        start = k + 1
    return res


def dis_range(pe, md, lo_rva, hi_rva):
    code = bytes(pe.mem[lo_rva:hi_rva])
    out = []
    for ins in md.disasm(code, pe.image_base + lo_rva):
        out.append("%08x: %-24s %s %s" % (ins.address, ins.bytes.hex(),
                                          ins.mnemonic, ins.op_str))
    return out


def main():
    md = cs()
    total_prologues = 0
    handler_counts = {}
    for rel in MODULES:
        path = os.path.join(GAME, rel)
        if not os.path.isfile(path):
            print("missing %s" % path)
            continue
        pe = PE(path)
        text_lo, text_hi = pe.text_range()
        # mapped-at-base virtual addresses
        va = lambda rva: pe.image_base + rva
        print("=" * 78)
        print("%s  base=%08x .text=%08x..%08x exports=%d"
              % (rel, pe.image_base, va(text_lo), va(text_hi), len(pe.exports)))
        print("  named exports: %s"
              % ", ".join(sorted(e["name"] for e in pe.exports)[:12]))
        for imp in pe.imports:
            if imp["name"] in WANTED:
                iat_va = va(imp["iat_rva"])
                sites = iat_sites(pe, md, iat_va, text_lo, text_hi)
                print("  import %s!%s iat=%08x call-sites=%d"
                      % (imp["dll"], imp["name"], iat_va, len(sites)))
                for s in sites[:6]:
                    fs = find_function_start(pe, md, s, text_lo)
                    print("    site %08x in fn %08x" % (va(s), va(fs)))
        pro = seh_prologues(pe, md, text_lo, text_hi)
        total_prologues += len(pro)
        print("  SEH3 frame prologues: %d" % len(pro))
        for rva, handler in pro:
            handler_counts[handler] = handler_counts.get(handler, 0) + 1
        if pro:
            for rva, handler in pro[:4]:
                print("    prologue %08x installs handler %08x"
                      % (va(rva), handler))
    print("=" * 78)
    print("total SEH3 prologues: %d" % total_prologues)
    print("distinct handlers:")
    for h, n in sorted(handler_counts.items(), key=lambda kv: -kv[1]):
        print("  handler %08x  frames=%d" % (h, n))


if __name__ == "__main__":
    main()
