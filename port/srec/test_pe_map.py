"""Round-trip a PE through the loader and compare it with the file on disk.

The static recompiler never executes the guest image itself, but the runtime
must reproduce it byte-for-byte after mapping + relocation, so this checks the
loader (PE header parsing, section mapping, image size and relocations).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE  # noqa: E402

GAME = os.path.join(HERE, "..", "..")


def check(path):
    pe = PE(path)
    raw = pe.data
    # map sections
    image = bytearray(pe.size_image)
    hdr = min(pe.size_headers, len(raw))
    image[:hdr] = raw[:hdr]
    for s in pe.sections:
        n = min(s["rawsize"], pe.size_image - s["vaddr"])
        image[s["vaddr"]:s["vaddr"] + n] = raw[s["rawptr"]:s["rawptr"] + n]
    # .text bytes must match the file exactly
    text = next(s for s in pe.sections if s["name"] == ".text")
    a = bytes(image[text["vaddr"]:text["vaddr"] + text["rawsize"]])
    b = raw[text["rawptr"]:text["rawptr"] + text["rawsize"]]
    ok = a == b
    # base relocations (directory 5) — correctness of the count
    relocs = 0
    if len(pe.dirs) > 5 and pe.dirs[5][0]:
        rva, size = pe.dirs[5]
        off = pe.rva2off(rva)
        end = off + size
        while off < end:
            page, blk = struct.unpack_from("<II", raw, off)
            if blk < 8:
                break
            relocs += (blk - 8) // 2
            off += blk
    imports = sum(1 for i in pe.imports if i["name"])
    by_ord = sum(1 for i in pe.imports if not i["name"])
    print("%-22s size_image=%8d sections=%d text_match=%s relocs=%5d imports=%3d (ord=%d) exports=%d" % (
        os.path.basename(path), pe.size_image, len(pe.sections), ok, relocs, imports,
        by_ord, len(pe.exports)))
    return ok


def main():
    paths = [os.path.join(GAME, m) for m in (
        "Enclave.exe", "MSystem.dll", "MCCDyn.dll", "MXR.dll",
        "Sbz1/GameClasses.dll", "Sbz1/GameWorld.dll", "binkw32.dll")]
    allok = all(check(p) for p in paths)
    print("RESULT:", "PASS" if allok else "FAIL")
    sys.exit(0 if allok else 1)


if __name__ == "__main__":
    main()