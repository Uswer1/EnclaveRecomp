"""Audit the emitted translation units for empty / ret-only function bodies.

Compares every emitted function body against the original module image bytes:

  * stub-trap   translator emitted the "no decodable block" trap instead of code
  * bare-ret    the only statement is SREC_RET -> a silent no-op at run time
  * entry-trap  the entry block could not be decoded (trap is the first statement)
  * trap-only   the body is a single SREC_TRAP/SREC_TRAP_OP
  * truncated   the sequential decode from the entry reaches an instruction that
                is neither emitted in this body nor a dispatched block start
  * empty       no statement at all

A *silent* stub is category `bare-ret`/`empty` whose original first instruction
is not a genuine `ret`/`int3`: the emitted body would look like a successful
no-op where retail executes code.  This script exists so that class can never
regress unnoticed after a translator change; run it after every regen:

    python port/srec/stub_audit.py

Writes port/work/stub_audit.json and prints a summary.
"""
import glob
import io
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SREC = HERE if os.path.exists(os.path.join(HERE, "srec.py")) \
    else os.path.join(os.path.dirname(HERE), "srec")
sys.path.insert(0, SREC)
sys.path.insert(0, os.path.join(os.path.dirname(SREC), "toolchain", "pylib"))

import capstone  # noqa: E402
from pe import PE  # noqa: E402
import modules_info  # noqa: E402

PORT = os.path.dirname(SREC)
GAME = os.path.dirname(PORT)
STAGE = os.path.join(PORT, "stage", "Enclave")

MD = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
MD.detail = False

MODULE_BY_PREFIX = {
    "f_enclave": ("Enclave.exe", 0x00400000),
    "f_msystem": ("MSystem.dll", 0x10000000),
    "f_mccdyn": ("MCCDyn.dll", 0x12000000),
    "f_mxr": ("MXR.dll", 0x14000000),
    "f_gameclasses": ("Sbz1/GameClasses.dll", 0x16000000),
    "f_gameworld": ("Sbz1/GameWorld.dll", 0x18000000),
    "f_rndrgl": ("RndrGL.dll", 0x1A000000),
    "f_rndrd3d8": ("RndrD3D8.dll", 0x1C000000),
    "f_binkw32": ("binkw32.dll", 0x30000000),
}

TERMINAL = {"ret", "retf", "jmp", "int3", "ud2", "hlt", "int", "iret"}

DEF_RE = re.compile(r"void (f_[a-zA-Z0-9_]+)\(cpu_t \*cpu\)")
STUB_RE = re.compile(r"/\* stub 0x([0-9A-Fa-f]+): no decodable block")
GUEST_RE = re.compile(r"/\* guest 0x([0-9A-Fa-f]+) \*/")
PRECEDING_RE = re.compile(
    r"/\* (?:guest 0x([0-9A-Fa-f]+) \*/|stub 0x([0-9A-Fa-f]+): no decodable block)")
INSN_RE = re.compile(r"/\* ([0-9A-Fa-f]+): ")
CASE_RE = re.compile(r"case (0x[0-9A-Fa-f]+)u:")

_PE_CACHE = {}


def module_pe(rel):
    if rel in _PE_CACHE:
        return _PE_CACHE[rel]
    for root in (GAME, STAGE):
        p = os.path.join(root, rel.replace("/", os.sep))
        if os.path.exists(p):
            _PE_CACHE[rel] = PE(p)
            return _PE_CACHE[rel]
    raise SystemExit("module not found: %s" % rel)


def strip_comments(text):
    out = []
    for line in text.split("\n"):
        i = line.find("/*")
        while i >= 0:
            j = line.find("*/", i + 2)
            if j < 0:
                line = line[:i]
                break
            line = line[:i] + " " + line[j + 2:]
            i = line.find("/*", i)
        out.append(line)
    return "\n".join(out)


def body_of(text, open_pos):
    depth = 0
    i = open_pos
    while i < len(text):
        ch = text[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[open_pos:i + 1]
        i += 1
    return text[open_pos:]


def actions_of(body):
    res = []
    for line in strip_comments(body).split("\n"):
        s = line.strip()
        if not s:
            continue
        if s in ("{", "}", "switch (cpu->pc) {", "break;",
                 "default: SREC_TRAP(cpu, cpu->pc);"):
            continue
        if s.startswith("case 0x"):
            continue
        # a refused instruction traps with the opcode bytes as extra arguments;
        # normalize to the plain form so category tests are shared
        s = s.replace("SREC_TRAP_OP(", "SREC_TRAP(")
        res.append(s)
    return res


def which_prefix(name):
    base = re.sub(r"_p\d+$", "", name)
    for pref in sorted(MODULE_BY_PREFIX, key=len, reverse=True):
        if base == pref or base.startswith(pref + "_"):
            return pref
    return None


def emitted_functions(path, case_set):
    text = io.open(path, encoding="utf-8", errors="replace").read()
    for m in DEF_RE.finditer(text):
        name = m.group(1)
        prefix = which_prefix(name)
        pre = text[max(0, m.start() - 240):m.start()]
        last = None
        for pm in PRECEDING_RE.finditer(pre):
            last = pm
        stub = bool(last and last.group(2))
        addr = None
        if last:
            addr = int(last.group(2) or last.group(1), 16)
        gp = text.find("{", m.end())
        body = body_of(text, gp) if gp >= 0 else ""
        act = actions_of(body)
        yield dict(
            file=os.path.basename(path),
            dir=os.path.basename(os.path.dirname(path)),
            name=name,
            prefix=prefix,
            guest=addr,
            stub=stub,
            emitted_insns=sorted(set(int(x, 16) for x in INSN_RE.findall(body))),
            actions=act,
            body_chars=len(body),
        )


def decode_from(pe, rva, max_insns=400):
    code = bytes(pe.mem[rva:rva + 2048])
    out = []
    for insn in MD.disasm(code, pe.image_base + rva):
        out.append(insn)
        if len(out) >= max_insns:
            break
        if insn.mnemonic in TERMINAL:
            break
    return out


def classify_original(pe, rva):
    insns = decode_from(pe, rva)
    n = len(insns)
    if n == 0:
        return dict(real=False, n=0, length=0, first="<undecodable>", text="")
    first = insns[0]
    end = max(x.address + x.size for x in insns)
    length = end - (pe.image_base + rva)
    trivial = (n == 1 and first.mnemonic in ("ret", "retf", "int3"))
    if n == 2 and insns[0].mnemonic == "nop" and insns[1].mnemonic == "ret":
        trivial = True
    return dict(
        real=not trivial, n=n, length=length, first=first.mnemonic,
        text="; ".join("%s %s" % (x.mnemonic, x.op_str) for x in insns[:8])[:160],
    )


def analyse(entry, case_set):
    pref = entry["prefix"]
    if pref is None or entry["guest"] is None:
        entry["category"] = "unknown"
        return entry
    rel, port_base = MODULE_BY_PREFIX[pref]
    pe = module_pe(rel)
    rva = entry["guest"] - port_base
    entry["module"] = rel
    entry["rva"] = rva
    if rva < 0 or rva >= len(pe.mem):
        entry["category"] = "out-of-image"
        return entry
    orig = classify_original(pe, rva)
    entry["orig"] = orig

    if entry["stub"]:
        cat = "stub-trap"
    elif entry["actions"] == ["SREC_RET(cpu);"]:
        cat = "bare-ret"
    elif not entry["actions"]:
        cat = "empty"
    else:
        cat = "body"

    emitted = set(entry["emitted_insns"])
    entry["mid_traps"] = [
        a for a in entry["actions"]
        if a.startswith("SREC_TRAP(cpu, 0x") and a.rsplit("0x", 1)[1].rstrip(");") !=
        ("%x" % entry["guest"])]
    if cat == "body" and entry["actions"] and \
            entry["actions"][0].startswith("SREC_TRAP(cpu, 0x") and \
            "%x" % entry["guest"] in entry["actions"][0]:
        cat = "entry-trap"
    elif cat == "body" and len(entry["actions"]) == 1 and \
            entry["actions"][0].startswith("SREC_TRAP(cpu, 0x"):
        cat = "trap-only"

    missing = []
    if cat == "body" and emitted:
        for x in decode_from(pe, rva):
            if x.address in emitted:
                if x.mnemonic in TERMINAL:
                    break
                continue
            # not in this body: fine only if it is a dispatched block start
            port_va = x.address - pe.image_base + port_base
            if port_va not in case_set:
                missing.append(x.address)
            break
    entry["missing"] = missing
    if cat == "body" and missing:
        cat = "truncated"
    entry["category"] = cat
    return entry


def main():
    dirs = [os.path.join(SREC, "out_arm64"), os.path.join(SREC, "out_host")]
    files = []
    for d in dirs:
        for p in sorted(glob.glob(os.path.join(d, "*.c"))):
            if os.path.basename(p) == "func_table.c":
                continue
            files.append(p)
    case_set = set()
    for p in files:
        t = io.open(p, encoding="utf-8", errors="replace").read()
        case_set.update(int(x, 16) for x in CASE_RE.findall(t))
    print("dispatched blocks:", len(case_set), flush=True)
    rows = []
    for p in files:
        for e in emitted_functions(p, case_set):
            rows.append(analyse(e, case_set))
    # dedupe the same function emitted in out_arm64 and out_host
    uniq = {}
    for r in rows:
        k = (r.get("module"), r["guest"], r["name"])
        uniq.setdefault(k, r)
    rows = list(uniq.values())
    cats = {}
    for r in rows:
        cats[r["category"]] = cats.get(r["category"], 0) + 1
    print("functions:", len(rows))
    print("categories:", json.dumps(cats, indent=1, sort_keys=True))

    def show(title, sel):
        sel = sorted(sel, key=lambda x: (x.get("module") or "", x["guest"] or 0))
        print("\n=== %s (%d) ===" % (title, len(sel)))
        for r in sel:
            o = r["orig"]
            print("%08X %-22s %-9s body=%4dB emit=%3d orig=%3dB/%2d  %s"
                  % (r["guest"], r["module"], r["category"], r["body_chars"],
                     len(r["emitted_insns"]), o["length"], o["n"], r["name"]))
        return sel

    real = [r for r in rows if r.get("orig", {}).get("real")]
    show("stub-trap with real original code",
         [r for r in rows if r["category"] == "stub-trap" and r.get("orig", {}).get("real")])
    show("stub-trap on genuinely trivial original",
         [r for r in rows if r["category"] == "stub-trap" and not r.get("orig", {}).get("real")])
    show("bare-ret with real original code",
         [r for r in rows if r["category"] == "bare-ret" and r.get("orig", {}).get("real")])
    show("entry-trap (decode failed at the entry block)",
         [r for r in rows if r["category"] == "entry-trap"])
    show("trap-only bodies",
         [r for r in rows if r["category"] == "trap-only"])
    show("truncated bodies", [r for r in rows if r["category"] == "truncated"])
    show("empty bodies", [r for r in rows if r["category"] == "empty"])
    print("\nbare-ret genuinely trivial:", sum(1 for r in rows if r["category"] == "bare-ret"))

    # ---- dispatch-table consistency: every entry must be a `case` in its function
    table = os.path.join(SREC, "out_arm64", "func_table.c")
    if os.path.exists(table):
        t = io.open(table, encoding="utf-8", errors="replace").read()
        entry_re = re.compile(r"\{\s*0x([0-9A-Fa-f]+)u,\s*(f_[A-Za-z0-9_]+)\s*\}")
        cases = {}
        for p in glob.glob(os.path.join(SREC, "out_arm64", "*.c")):
            if os.path.basename(p) == "func_table.c":
                continue
            text = io.open(p, encoding="utf-8", errors="replace").read()
            for m in DEF_RE.finditer(text):
                gp = text.find("{", m.end())
                if gp < 0:
                    continue
                body = body_of(text, gp)
                cases.setdefault(m.group(1), set()).update(
                    int(x, 16) for x in CASE_RE.findall(body))
        bad = []
        for m in entry_re.finditer(t):
            addr, name = int(m.group(1), 16), m.group(2)
            if addr not in cases.get(name, ()):
                bad.append((addr, name))
        print("func_table entries checked:", len(entry_re.findall(t)),
              "missing case bodies:", len(bad))
        for addr, name in bad[:20]:
            print("  TABLE-ONLY 0x%08X %s" % (addr, name))
        if bad:
            print("  (a dispatch to a table entry without a case traps: loud, not silent)")

    out_json = os.path.join(PORT, "work", "stub_audit.json")
    json.dump(rows, open(out_json, "w"), indent=1)
    print("wrote", out_json)


if __name__ == "__main__":
    main()
