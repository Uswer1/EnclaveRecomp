"""Incremental build: reuse generated translation units and object files.

Translation of the whole game takes ~10 minutes and only changes when the
translator changes; compilation of a single 50 MB generated .c file takes
minutes too.  This wrapper skips both when their inputs are unchanged, which
turns a runtime/shims-only iteration into seconds.

    python build_fast.py              # translate if needed, then compile+link
    python build_fast.py --regen      # force re-translation
    python build_fast.py --clean      # drop objects and the exe
"""
import glob
import hashlib
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
import srec  # noqa: E402
from pe import PE  # noqa: E402
from modules_info import BASES, MODULES  # noqa: E402

PORT = os.path.dirname(HERE)
GAME = os.path.dirname(PORT)
OUT = os.path.join(HERE, "out_host")
GEN = os.path.join(HERE, "out_gen")
RT = os.path.join(HERE, "runtime")
WIN32 = os.path.join(PORT, "win32")
# The host harness is compiled with the NDK's clang/lld (x86_64-pc-windows-msvc
# target) and linked against the Windows SDK import libraries.  Override either
# path with ENCLAVE_NDK_BIN / ENCLAVE_SDK_LIB if your toolchain is elsewhere.
NDK_BIN = os.environ.get("ENCLAVE_NDK_BIN") or os.path.join(
    PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
    "android-ndk-r28c", "toolchains", "llvm", "prebuilt",
    "windows-x86_64", "bin")
CLANG = os.path.join(NDK_BIN, "clang.exe")
JOBS = int(os.environ.get("BUILD_JOBS", "6"))

# Host-only experiment switch: SREC_NO_BINK_SHIM=1 builds a harness that does NOT
# override the binkw32 imports, so they bind to the recompiled original decoder --
# exactly what the APK does (the APK does not link port/video at all).  The video
# path can then be debugged on the host instead of through adb.  The object file
# and the executable get a distinct name, so both variants coexist.
NOSHIM = os.environ.get("SREC_NO_BINK_SHIM", "") not in ("", "0")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SDK_LIB = os.environ.get(
    "ENCLAVE_SDK_LIB",
    r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64")

TARGET = ["--target=x86_64-pc-windows-msvc", "-O2", "-w", "-fms-extensions",
          "-fno-strict-aliasing",
          # Stack probes MUST stay enabled.  The generated translation units are
          # compiled at -O0 (see compile_all), where every block-scoped temporary
          # gets its own slot: a single generated function can therefore have a
          # 0x6998..0xFFE8-byte native frame.  Windows grows the thread stack
          # lazily one guard page at a time, so a plain `sub rsp, 0x6998` that is
          # not preceded by __chkstk jumps over the committed stack into reserved
          # memory: the first push then faults with 0xC0000005, which the kernel
          # cannot dispatch to the in-process vectored handler (no usable stack),
          # so the process dies with no "*** host exception" line.  That was the
          # harness crash during C++ exception handling (see
          # docs/evidence/host_eh_crash.md).  __chkstk lives in
          # runtime/chkstk_x64.S, which build_fast links.  Do not raise this
          # threshold again without first shrinking the generated frames.
          "-mstack-probe-size=4096"]
# translator sources whose change invalidates the generated code
TRANSLATOR = [os.path.join(HERE, f) for f in
              ("srec.py", "pe.py", "fpu_translate.py", "translate_extra.py",
               "x86_common.py", "modules_info.py")]


# A writable scratch directory: the sandbox blocks the default temp for the
# assembler step, and clang needs one for assembler-with-cpp input.
SCRATCH = os.path.join(PORT, "work", "tmp")
os.makedirs(SCRATCH, exist_ok=True)
os.environ["TMP"] = SCRATCH
os.environ["TEMP"] = SCRATCH
SREC_BUILD_TMP = SCRATCH


def newest(paths):
    t = 0
    for p in paths:
        if os.path.exists(p):
            t = max(t, os.path.getmtime(p))
    return t


def need_translation():
    marker = os.path.join(OUT, "srec_all.h")
    if not os.path.exists(marker):
        return True
    gen_time = os.path.getmtime(marker)
    return newest(TRANSLATOR) > gen_time


CACHE = os.path.join(OUT, ".gencache.json")
TRANSLATOR_FILES = ["srec.py", "pe.py", "fpu_translate.py", "translate_extra.py",
                    "x86_common.py", "modules_info.py"]


def translator_digest():
    h = hashlib.sha256()
    for f in TRANSLATOR_FILES:
        path = os.path.join(HERE, f)
        if os.path.exists(path):
            h.update(open(path, "rb").read())
    return h.hexdigest()


def load_cache():
    try:
        return json.load(open(CACHE))
    except Exception:  # noqa: BLE001
        return {}


def save_cache(c):
    json.dump(c, open(CACHE, "w"))


def purge_old_generated():
    """Drop the pre-chunking single-file outputs so they are not compiled."""
    for name in os.listdir(OUT):
        if not name.endswith(".c"):
            continue
        if name in ("func_table.c", "imports_gen.c", "modules_gen.c",
                    "win32_missing.c"):
            continue
        path = os.path.join(OUT, name)
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                head = f.read(400)
        except OSError:
            continue
        if "guest 0x" in head and "_p0" not in name:
            os.remove(path)



def split_big_files():
    """Cut generated translation units that are too large for clang at function borders."""
    SPLIT_AT = 8 * 1024 * 1024
    PIECE = 5 * 1024 * 1024
    HEADER = ('#include "srec.h"\n#include "mini.h"\n#include "srec_all.h"\n')
    for name in sorted(os.listdir(OUT)):
        if not name.endswith(".c"):
            continue
        path = os.path.join(OUT, name)
        size = os.path.getsize(path)
        if size <= SPLIT_AT:
            continue
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.readlines()
        # group lines into functions, keeping the include header at the front
        header = []
        body = []
        for ln in lines:
            if ln.startswith("/* guest 0x") or ln.startswith("void "):
                body.append([ln])
            elif body:
                body[-1].append(ln)
            else:
                header.append(ln)
        stem = name[:-2]
        piece, piece_bytes, n = [], 0, 0
        written = []
        for fn in body:
            text = "".join(fn)
            piece.append(text)
            piece_bytes += len(text)
            if piece_bytes >= PIECE:
                n += 1
                out = os.path.join(OUT, "%s_s%02d.c" % (stem, n))
                with open(out, "w", encoding="utf-8", newline="\n") as f:
                    f.write("".join(header) or HEADER)
                    f.write("".join(piece))
                written.append(out)
                piece, piece_bytes = [], 0
        if piece:
            n += 1
            out = os.path.join(OUT, "%s_s%02d.c" % (stem, n))
            with open(out, "w", encoding="utf-8", newline="\n") as f:
                f.write("".join(header) or HEADER)
                f.write("".join(piece))
            written.append(out)
        if written:
            os.remove(path)
            print("  split %s (%.1f MB) into %d pieces" % (name, size / 1048576.0, n))


def translate():
    """Generate one C translation unit per module, rotated at CHUNK_BYTES."""
    purge_old_generated()
    CHUNK_BYTES = 4 * 1024 * 1024
    hdr = os.path.join(OUT, "srec_all.h")
    entries = []
    os.makedirs(OUT, exist_ok=True)
    cache = load_cache()
    header = '#include "srec.h"\n#include "mini.h"\n#include "srec_all.h"\n'
    with open(hdr, "w", encoding="utf-8", newline="\n") as h:
        h.write('#include "srec.h"\n#include "mini.h"\n')
        for rel in MODULES:
            pe = PE(os.path.join(GAME, rel))
            short = rel.split("/")[-1].split("\\")[-1]
            base = os.path.splitext(short)[0].lower()
            rc = srec.Recompiler(pe, "f_" + base, base=BASES[short])
            image_base = BASES[short]

            state = {"chunk": 0, "bytes": 0, "f": None}

            def rotate():
                if state["f"] is not None:
                    state["f"].close()
                    state["f"] = None

            def emit(src):
                if state["f"] is None or state["bytes"] >= CHUNK_BYTES:
                    rotate()
                    state["chunk"] += 1
                    state["bytes"] = 0
                    path = os.path.join(OUT, "%s_p%02d.c" % (base, state["chunk"]))
                    state["f"] = open(path, "w", encoding="utf-8", newline="\n")
                    state["f"].write(header)
                state["f"].write(src + "\n\n")
                state["bytes"] += len(src)

            per = rc.MAX_BLOCKS_PER_FUNCTION or (1 << 30)
            for fs in rc.func_starts:
                blocks = rc.function_blocks(fs)
                nparts = rc.function_part_count(fs)
                for k in range(nparts):
                    name, src, _ = rc.gen_function_part(fs, k)
                    emit(src)
                    h.write("void %s(cpu_t *cpu);\n" % name)
                    for bb in blocks[k * per:(k + 1) * per]:
                        if bb in rc.cfg.blocks:
                            entries.append((image_base + bb, name))
            rotate()
            print("  %-20s funcs=%5d chunks=%d insns=%6d unsupported=%4d" % (
                short, len(rc.func_starts), state["chunk"], rc.stats["insns"],
                sum(v["count"] for v in rc.stats["unsupported"].values())))
    save_cache(cache)
    entries.sort()
    table = os.path.join(OUT, "func_table.c")
    with open(table, "w", encoding="utf-8", newline="\n") as t:
        t.write('#include "srec.h"\n#include "srec_all.h"\n')
        t.write("const srec_fn_entry g_funcs[] = {\n")
        for addr, name in entries:
            t.write("  {0x%xu, %s},\n" % (addr, name))
        t.write("};\nconst unsigned g_func_count = %d;\n" % len(entries))
    print("  total functions: %d" % len(entries))


def sources():
    srcs = [os.path.join(RT, f) for f in (
        "host_main.c", "srec_core.c", "mini.c", "fpu.c", "fpu_sse.c", "com_hook.c",
        "fpu_ext.c", "loader.c", "perf.c")]
    srcs += [os.path.join(GEN, f) for f in ("imports_gen.c", "modules_gen.c",
                                            "win32_missing.c")]
    srcs += sorted(f for f in glob.glob(os.path.join(WIN32, "src", "*.c"))
                   if not os.path.basename(f).startswith("test_"))
    # optional layers: audio, COM device shims, GL->GLES translator
    for layer, sub in (("audio", "src"), ("com", "src"), ("gles", "src"),
                       ("seh", "src"), ("extthunk", "src")):
        d = os.path.join(PORT, layer, sub)
        if not os.path.isdir(d):
            continue
        for f in sorted(glob.glob(os.path.join(d, "*.c"))):
            name = os.path.basename(f)
            if name.startswith("test_"):
                continue
            # device-only backends need EGL/GLES/AAudio headers; the host
            # harness runs headless, so they are skipped here and built by the
            # NDK for the APK.
            try:
                head = open(f, encoding="utf-8", errors="ignore").read()
            except OSError:
                continue
            needs_device_headers = ("<EGL/" in head or "<GLES" in head
                                    or "<aaudio/" in head)
            has_host_branch = "#else" in head
            if needs_device_headers and not has_host_branch:
                continue
            # DirectSound is provided by port/com (guest COM objects with a
            # playback backend hook); skip the audio layer's duplicate
            if (name == "win_dsound.c"
                    and os.path.exists(os.path.join(PORT, "com", "src",
                                                    "win_dsound_head.c"))):
                continue
            srcs.append(f)
        tp = os.path.join(d, "third_party")
        if os.path.isdir(tp):
            srcs += sorted(glob.glob(os.path.join(tp, "*.c")))
    srcs += [os.path.join(OUT, "func_table.c")]
    # the audio layer's test CRT defines mainCRTStartup/memcpy and would clash;
    # runtime/host_libc.c provides only the allocator/formatting pieces instead
    host_libc = os.path.join(RT, "host_libc.c")
    if os.path.exists(host_libc):
        srcs.append(host_libc)
    chkstk = os.path.join(RT, "chkstk_x64.S")
    if os.path.exists(chkstk):
        srcs.append(chkstk)
    srcs += sorted(glob.glob(os.path.join(OUT, "*.c")))
    # our own Bink implementation replaces the legacy codec at binding time.
    # bink_player.c/stb_impl.c are the real .bkv decoder (selected at run time by
    # SREC_BINK_DECODE=1); bkv_stub.c is the header-only A/B fallback.  Both
    # provide the bkv_* API family (the stub under a bkv_stub_ prefix), so the
    # shim can dispatch between them.
    for _f in ("win_bink.c", "bkv_stub.c", "bink_player.c", "stb_impl.c"):
        _p = os.path.join(PORT, "video", "src", _f)
        if os.path.exists(_p):
            srcs.append(_p)
    seen, uniq = set(), []
    for s in srcs:
        if s not in seen:
            seen.add(s)
            uniq.append(s)
    return uniq


def headers():
    h = glob.glob(os.path.join(RT, "*.h")) + glob.glob(os.path.join(GEN, "*.h"))
    h += glob.glob(os.path.join(WIN32, "include", "*.h"))
    h += [os.path.join(OUT, "srec_all.h")]
    return h


def compile_all():
    incs = ["-I", RT, "-I", OUT, "-I", GEN,
            "-I", os.path.join(WIN32, "include")]
    for d in (os.path.join(PORT, "video", "include"),
              os.path.join(PORT, "video", "src"),
              os.path.join(PORT, "video", "third_party"),
              os.path.join(PORT, "audio", "include"),
              os.path.join(PORT, "audio", "src"),
              os.path.join(PORT, "audio", "test"),
              os.path.join(PORT, "audio", "test", "host_compat"),
              os.path.join(PORT, "com", "include"),
              os.path.join(PORT, "gles", "include"),
              os.path.join(PORT, "seh", "include"),
              os.path.join(PORT, "extthunk", "include")):
        if os.path.isdir(d):
            incs += ["-I", d]
    hdr_time = newest(headers())
    objs, built = [], 0
    jobs = []
    for src in sources():
        obj = os.path.join(OUT, os.path.basename(src) + ".obj")
        # the no-shim variant differs only in win_bink.c's import override, so a
        # separate object (and exe) is enough; every other unit stays cached
        noshim_src = NOSHIM and src.endswith("win_bink.c")
        if noshim_src:
            obj = os.path.join(OUT, os.path.basename(src) + ".noshim.obj")
        if (os.path.exists(obj) and os.path.getmtime(obj) > os.path.getmtime(src)
                and os.path.getmtime(obj) > hdr_time):
            objs.append(obj)
            continue
        opt = []
        extra = ["-DSREC_EXTERNAL_LIBC"] if src.endswith("mini.c") else []
        # Host-only performance profiler (perf.h/perf.c; SREC_PROF=1 enables).
        # The device build never defines this, so the hooks compile away.
        # SREC_PERF_BUILD=0 builds a clean (no-hook) host binary for final fps
        # measurements; delete the runtime/generated .obj files when switching.
        if os.environ.get("SREC_PERF_BUILD", "1") != "0":
            extra = extra + ["-DSREC_PERF_BUILD"]
        # A/B switch for the inline guest-memory/flag fast paths in srec.h
        # (see docs/evidence/performance_profile.md, 2026-12-16).
        if os.environ.get("SREC_NO_INLINE_FAST") == "1":
            extra = extra + ["-DSREC_NO_INLINE_FAST"]
        # The real Bink decoder is freestanding code: -ffreestanding makes
        # clang's <intrin.h> skip <setjmp.h> (the harness has no CRT headers)
        # and BKV_FREESTANDING_WIN selects its kernel32-only platform layer and
        # the real-heap allocation pair from stb_impl.c.
        if os.path.basename(src) in ("bink_player.c", "stb_impl.c"):
            extra = extra + ["-ffreestanding", "-DBKV_FREESTANDING_WIN=1"]
        if noshim_src:
            extra = extra + ["-DSREC_NO_BINK_SHIM=1"]
        # generated chunks are switch-heavy: -O2 is quadratic there, -O1 is fast.
        # Default -O1 (2026-12-16): after the dispatcher probes are gated the
        # generated code is the host bottleneck; -O1 + the inline srec.h fast
        # paths took Iellon in-game from 22.3 to 33.1 fps and the load from
        # 87 s to 53 s (host_ab_smoke1 vs host_ab_smoke4_O1).  A full -O1 build
        # takes ~4.5 min at 6 jobs; -O0 is ~40 s.  Override with SREC_OPT.
        if "_p" in os.path.basename(src) and src.startswith(OUT):
            opt = [os.environ.get("SREC_OPT", "-O1")]
        # the audio layer selects its freestanding Windows branch explicitly
        if os.sep + "audio" + os.sep in src:
            extra = extra + ["-DENCLAVE_AUDIO_HOST_BUILD"]
        if src.endswith("stb_vorbis.c"):
            # decoded through our own reader, never through FILE*
            extra = extra + ["-DSTB_VORBIS_NO_STDIO"]
        if src.endswith("win_opengl32.c"):
            # the COM layer owns Direct3DCreate8 (real IDirect3D8 object);
            # rename this layer's placeholder so both can coexist
            extra = extra + ["-Dwin_d3d8_Direct3DCreate8=gl_d3d8_placeholder"]
        lang = ["-x", "assembler-with-cpp"] if src.endswith(".S") else []
        jobs.append((src, [CLANG] + TARGET + opt + lang + extra + incs
                           + ["-c", src, "-o", obj]))
        objs.append(obj)
    if jobs:
        from concurrent.futures import ThreadPoolExecutor
        print("compiling %d units with %d jobs" % (len(jobs), JOBS))
        def run(job):
            subprocess.check_call(job[1])
            return job[0]
        with ThreadPoolExecutor(max_workers=JOBS) as pool:
            for done_src in pool.map(run, jobs):
                built += 1
                if built % 8 == 0 or built == len(jobs):
                    print("   %d/%d" % (built, len(jobs)))
    print("compiled %d of %d units" % (built, len(objs)))
    return objs


def link(objs):
    exe = os.path.join(OUT, "enclave_recomp_noshim.exe" if NOSHIM
                       else "enclave_recomp_x64.exe")
    libs = [os.path.join(SDK_LIB, l) for l in (
        "kernel32.Lib", "user32.Lib", "gdi32.Lib", "advapi32.Lib",
        "winmm.Lib", "shell32.Lib")]
    subprocess.check_call([LLD, "-m", "i386pep", "--subsystem=console", "--stack=0x4000000",
                           "--entry=mainCRTStartup",
          "-Map=" + exe + ".map", "-o", exe] + objs + libs)
    print("built %s (%.1f MB)" % (exe, os.path.getsize(exe) / 1048576.0))


def main():
    if "--clean" in sys.argv:
        for f in glob.glob(os.path.join(OUT, "*.obj")):
            os.remove(f)
        exe = os.path.join(OUT, "enclave_recomp_x64.exe")
        if os.path.exists(exe):
            os.remove(exe)
        print("cleaned")
        return
    os.makedirs(OUT, exist_ok=True)
    if "--regen" in sys.argv or need_translation():
        print("translating:")
        translate()
    else:
        print("translation up to date")
    link(compile_all())


if __name__ == "__main__":
    main()
