"""Build, sign and verify enclave-port-debug.apk with the local toolchain.

No Gradle, no network, no Android Studio: the whole pipeline is aapt2 + javac +
d8 + zipalign + apksigner driven from this script, against the JDK/SDK/NDK that
live in port/toolchain.

    python port/apk/tools/build_apk.py                 # full build
    python port/apk/tools/build_apk.py --skip-gen      # reuse out_arm64 as is
    python port/apk/tools/build_apk.py --check         # verify the built APK
    python port/apk/tools/build_apk.py --clean         # drop build/ and out/
    python port/apk/tools/build_apk.py --check --apk path/to.apk

Pipeline
    1. gen_arm64.py            -> port/srec/out_arm64/*.c + srec_all.h + func_table.c
    2. cmake (NDK toolchain)   -> build/native/libenclave_port.so   (arm64-v8a)
    3. javac                   -> build/classes/**.class
    4. d8                      -> build/dex/classes.dex
    5. aapt2 compile + link    -> build/unsigned.apk (manifest + resources)
       + zip-add of classes.dex and lib/arm64-v8a/libenclave_port.so
    6. zipalign -p 4           -> build/aligned.apk
    7. apksigner sign          -> out/enclave-port-debug.apk
    8. verification            -> apksigner verify, aapt2 dump badging,
                                  ELF header + DT_NEEDED of the packaged .so
"""
import argparse
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import zipfile

# --- layout -----------------------------------------------------------------
HERE = os.path.dirname(os.path.abspath(__file__))       # port/apk/tools
APK = os.path.dirname(HERE)                             # port/apk
PORT = os.path.dirname(APK)                             # port

# Tool output (keytool, javac, ninja) can contain bytes outside the console code
# page -- on a Russian Windows the default is cp1251, and a single U+FFFD from a
# subprocess is enough to abort the build with UnicodeEncodeError.  Report
# everything as UTF-8 and never fail while printing.
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
BUILD = os.path.join(APK, "build")
OUT = os.path.join(APK, "out")
JAVA_SRC = os.path.join(APK, "java")
JNI_DIR = os.path.join(APK, "jni")
RES_DIR = os.path.join(APK, "res")
MANIFEST = os.path.join(APK, "AndroidManifest.xml")
# JDK / Android SDK / NDK are looked up in port/toolchain by default; set
# ENCLAVE_TOOLCHAIN to point at another directory (see BUILD.md).
TOOLCHAIN = os.environ.get("ENCLAVE_TOOLCHAIN") or os.path.join(PORT, "toolchain")

ABI = "arm64-v8a"
MIN_SDK = 26
TARGET_SDK = 35
PACKAGE = "org.enclave.port"
APK_NAME = "enclave-port-debug.apk"

# Android system libraries a ported .so may legitimately depend on.  Anything
# else means we accidentally linked a host library or a stray copy of libc++.
ALLOWED_NEEDED = {
    "libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so",
    "libEGL.so", "libGLESv2.so", "libGLESv3.so", "libjnigraphics.so",
    "libz.so", "libstdc++.so", "libc++_shared.so", "libOpenSLES.so",
    "libaaudio.so", "libnativewindow.so", "libvulkan.so", "libsync.so",
    "libnativehelper.so", "libhidapi.so",
}

# How many lines of a command's output to show; None = everything (--verbose).
VERBOSE_LINES = 24


class BuildError(SystemExit):
    pass


def say(msg=""):
    print(msg, flush=True)


def step(msg):
    print("\n==> %s" % msg, flush=True)


# --- tool discovery ---------------------------------------------------------

def _first(paths, what):
    for p in paths:
        if p and os.path.exists(p):
            return p
    raise BuildError(
        "cannot find %s. Looked for:\n    %s\n"
        "Set the matching environment variable or install it in port/toolchain."
        % (what, "\n    ".join(str(p) for p in paths)))


def find_sdk():
    sdk = os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME")
    cands = [sdk, os.path.join(TOOLCHAIN, "sdk")]
    for c in cands:
        if c and os.path.isdir(os.path.join(c, "build-tools")):
            return c
    raise BuildError("Android SDK not found (no build-tools/ in %r)" % (cands,))


def find_java_home():
    # The bundled JDK 17 wins over an ambient JAVA_HOME: a newer JDK on the
    # developer's PATH (e.g. 21/27) may reject -source 17 and would make the
    # build depend on the machine instead of on port/toolchain.
    for h in sorted(glob.glob(os.path.join(TOOLCHAIN, "jdk*")), reverse=True):
        if os.path.exists(os.path.join(h, "bin", "javac.exe")):
            return h
    jh = os.environ.get("JAVA_HOME")
    if jh and os.path.exists(os.path.join(jh, "bin", "javac.exe")):
        return jh
    raise BuildError("JDK not found under %s" % TOOLCHAIN)


def find_android_jar(sdk):
    """android.jar moved between SDK layouts; accept both."""
    cands = [
        os.path.join(sdk, "platforms", "android-%d" % TARGET_SDK, "android.jar"),
        os.path.join(sdk, "platforms", "android-%d" % TARGET_SDK,
                     "data", "android.jar"),
        os.path.join(sdk, "android-%d" % TARGET_SDK, "android.jar"),
    ]
    cands += sorted(glob.glob(os.path.join(sdk, "platforms", "*", "android.jar")),
                    reverse=True)
    cands += sorted(glob.glob(os.path.join(sdk, "android-*", "android.jar")),
                    reverse=True)
    return _first(cands, "android.jar (platform %d)" % TARGET_SDK)


def find_ndk(sdk):
    ndk_root = os.environ.get("ANDROID_NDK_HOME")
    cands = []
    if ndk_root:
        cands.append(ndk_root)
    ndk_dir = os.path.join(sdk, "ndk")
    if os.path.isdir(ndk_dir):
        # version dirs first (r23+ layout), then the legacy nested layout
        for v in sorted(os.listdir(ndk_dir), reverse=True):
            p = os.path.join(ndk_dir, v)
            if os.path.isdir(os.path.join(p, "build", "cmake")):
                cands.append(p)
            inner = os.path.join(p, "android-ndk-r28c")
            if os.path.isdir(os.path.join(inner, "build", "cmake")):
                cands.append(inner)
    for c in cands:
        if os.path.exists(os.path.join(c, "build", "cmake",
                                       "android.toolchain.cmake")):
            return c
    raise BuildError("Android NDK not found under %s" % ndk_dir)


def find_cmake(sdk, ndk):
    base = os.path.join(sdk, "cmake")
    cands = []
    if os.path.isdir(base):
        for v in sorted(os.listdir(base), reverse=True):
            cands.append(os.path.join(base, v, "bin", "cmake.exe"))
    cands += [os.path.join(ndk, "build", "cmake", "bin", "cmake.exe")]
    return _first(cands, "cmake.exe (sdk/cmake or the NDK's bundled copy)")


def find_build_tools(sdk):
    dirs = sorted(glob.glob(os.path.join(sdk, "build-tools", "*")), reverse=True)
    for d in dirs:
        if os.path.exists(os.path.join(d, "aapt2.exe")):
            return d
    raise BuildError("aapt2.exe not found under %s/build-tools" % sdk)


class Tools(object):
    def __init__(self):
        self.sdk = find_sdk()
        self.java_home = find_java_home()
        self.android_jar = find_android_jar(self.sdk)
        self.ndk = find_ndk(self.sdk)
        self.cmake = find_cmake(self.sdk, self.ndk)
        self.bt = find_build_tools(self.sdk)
        self.javac = os.path.join(self.java_home, "bin", "javac.exe")
        self.keytool = os.path.join(self.java_home, "bin", "keytool.exe")
        self.aapt2 = os.path.join(self.bt, "aapt2.exe")
        self.zipalign = os.path.join(self.bt, "zipalign.exe")
        self.apksigner = os.path.join(self.bt, "apksigner.bat")
        self.d8 = os.path.join(self.bt, "d8.bat")
        self.toolchain = os.path.join(self.ndk, "build", "cmake",
                                      "android.toolchain.cmake")
        self.ninja = os.path.join(os.path.dirname(self.cmake), "ninja.exe")
        self.readelf = None
        re_c = os.path.join(self.ndk, "toolchains", "llvm", "prebuilt",
                            "windows-x86_64", "bin", "llvm-readelf.exe")
        if os.path.exists(re_c):
            self.readelf = re_c
        self.env = dict(os.environ)
        self.env["JAVA_HOME"] = self.java_home
        self.env["PATH"] = (os.path.join(self.java_home, "bin") + os.pathsep
                            + self.bt + os.pathsep + self.env.get("PATH", ""))
        self.env["ANDROID_HOME"] = self.sdk
        self.env["ANDROID_SDK_ROOT"] = self.sdk

    def describe(self):
        say("  java        : %s" % self.java_home)
        say("  android.jar : %s" % self.android_jar)
        say("  build-tools : %s" % self.bt)
        say("  ndk         : %s" % self.ndk)
        say("  cmake       : %s" % self.cmake)


# --- process helpers --------------------------------------------------------

def run(cmd, cwd=None, tools=None, quiet=False, max_lines=None):
    pretty = " ".join('"%s"' % c if " " in str(c) else str(c) for c in cmd)
    if not quiet:
        say("  $ " + pretty)
    env = tools.env if tools else None
    p = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        say(p.stdout)
        raise BuildError("command failed (%d): %s" % (p.returncode, pretty))
    if p.stdout and not quiet:
        lines = p.stdout.rstrip().splitlines()
        # A full build emits ~200 benign clang warnings from the generated
        # translation units; keep the log readable but never hide a failure
        # (the head and the tail carry the interesting lines).
        if max_lines and len(lines) > max_lines:
            head, tail = max_lines // 2, max_lines - max_lines // 2
            for line in lines[:head]:
                say("    " + line)
            say("    ... %d lines omitted (rerun with --verbose to see them) ..."
                % (len(lines) - max_lines))
            for line in lines[-tail:]:
                say("    " + line)
        else:
            for line in lines:
                say("    " + line)
    return p.stdout or ""


def run_bat(bat, args, tools, quiet=False, max_lines=None):
    """.bat launchers (d8, apksigner) cannot be exec'd directly by CreateProcess."""
    return run(["cmd", "/c", bat] + list(args), tools=tools, quiet=quiet,
               max_lines=max_lines)


# --- ELF inspection ---------------------------------------------------------

def parse_elf64(data):
    """Minimal ELF64 reader: header facts + DT_NEEDED names."""
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise BuildError("packaged .so is not an ELF file")
    ei_class, ei_data = data[4], data[5]
    (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
     e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum,
     e_shstrndx) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)

    phdrs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        (p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz,
         p_align) = struct.unpack_from("<IIQQQQQQ", data, off)
        phdrs.append({"type": p_type, "flags": p_flags, "offset": p_offset,
                      "vaddr": p_vaddr, "filesz": p_filesz, "memsz": p_memsz})

    def vaddr_to_offset(v):
        for ph in phdrs:
            if ph["type"] == 1 and ph["vaddr"] <= v < ph["vaddr"] + ph["filesz"]:
                return ph["offset"] + (v - ph["vaddr"])
        return None

    dyn = [ph for ph in phdrs if ph["type"] == 2]           # PT_DYNAMIC
    needed, soname, strtab_off = [], None, None
    if dyn:
        d = dyn[0]
        count = d["filesz"] // 16
        tags = [struct.unpack_from("<qQ", data, d["offset"] + i * 16)
                for i in range(count)]
        for tag, val in tags:
            if tag == 5:                                    # DT_STRTAB
                strtab_off = vaddr_to_offset(val)
        for tag, val in tags:
            if tag in (1, 14) and strtab_off is not None:   # NEEDED, SONAME
                end = data.index(b"\x00", strtab_off + val)
                name = data[strtab_off + val:end].decode("utf-8", "replace")
                if tag == 1:
                    needed.append(name)
                else:
                    soname = name
    return {
        "ei_class": ei_class, "ei_data": ei_data, "e_type": e_type,
        "e_machine": e_machine, "e_entry": e_entry, "e_flags": e_flags,
        "needed": needed, "soname": soname, "phnum": e_phnum,
    }


ELF_TYPE = {0: "NONE", 1: "REL", 2: "EXEC", 3: "DYN (shared object)"}
ELF_MACHINE = {40: "ARM", 183: "AArch64", 62: "x86-64", 3: "Intel 80386"}


def elf_report(so_path, data, tools):
    """Assert arm64 + Android-only NEEDED, and return quotable strings."""
    m = parse_elf64(data)
    problems = []
    if m["ei_class"] != 2:
        problems.append("not ELF64 (class=%d)" % m["ei_class"])
    if m["ei_data"] != 1:
        problems.append("not little endian (data=%d)" % m["ei_data"])
    if m["e_machine"] != 183:
        problems.append("machine is %s, expected AArch64"
                        % ELF_MACHINE.get(m["e_machine"], m["e_machine"]))
    if m["e_type"] != 3:
        problems.append("type is %s, expected DYN"
                        % ELF_TYPE.get(m["e_type"], m["e_type"]))
    foreign = [n for n in m["needed"] if n not in ALLOWED_NEEDED]
    if foreign:
        problems.append("non-Android NEEDED entries: %s" % ", ".join(foreign))

    header_line = ("ELF 64-bit LSB %s, %s, version 1 (SYSV)"
                   % ("shared object" if m["e_type"] == 3 else "executable",
                      ELF_MACHINE.get(m["e_machine"], str(m["e_machine"]))))
    quote = []
    quote.append("  packaged lib    : lib/%s/libenclave_port.so (%d bytes)"
                 % (ABI, len(data)))
    quote.append("  ELF header line : %s" % header_line)
    quote.append("  raw header      : e_ident[EI_CLASS]=%d ELFCLASS64, "
                 "EI_DATA=%d ELFDATA2LSB, e_type=%d (%s), e_machine=%d (%s), "
                 "e_flags=0x%x, e_phnum=%d"
                 % (m["ei_class"], m["ei_data"], m["e_type"],
                    ELF_TYPE.get(m["e_type"], "?"), m["e_machine"],
                    ELF_MACHINE.get(m["e_machine"], "?"), m["e_flags"],
                    m["phnum"]))
    quote.append("  DT_NEEDED       : %s"
                 % (", ".join(m["needed"]) if m["needed"] else "(none)"))

    if tools is not None and tools.readelf:
        tmp = os.path.join(BUILD, "elfcheck.so")
        os.makedirs(BUILD, exist_ok=True)
        with open(tmp, "wb") as f:
            f.write(data)
        try:
            txt = run([tools.readelf, "-h", tmp], tools=tools, quiet=True)
            for key in ("Class:", "Data:", "Type:", "Machine:", "Flags:"):
                for line in txt.splitlines():
                    if line.strip().startswith(key):
                        quote.append("  readelf %-8s %s"
                                     % (key, line.split(key, 1)[1].strip()))
                        break
            txt = run([tools.readelf, "-d", tmp], tools=tools, quiet=True)
            for line in txt.splitlines():
                if "(NEEDED)" in line:
                    quote.append("  readelf  %s" % line.strip())
        except BuildError:
            quote.append("  readelf        : unavailable (python parser used)")

    for p in problems:
        quote.append("  PROBLEM         : %s" % p)
    return problems, quote


# --- pipeline stages --------------------------------------------------------

def stage_gen(tools, force):
    step("1/8 generate arm64 translation units (port/srec/out_arm64)")
    gen = os.path.join(HERE, "gen_arm64.py")
    cmd = [sys.executable, gen]
    if force:
        cmd.append("--force")
    p = subprocess.run(cmd, cwd=PORT, text=True, encoding="utf-8",
                       errors="replace")
    if p.returncode != 0:
        raise BuildError(
            "gen_arm64.py failed. It is resumable: re-run it, or translate one "
            "module at a time with --module <name>.")
    for f in ("srec_all.h", "func_table.c"):
        p = os.path.join(PORT, "srec", "out_arm64", f)
        if not os.path.exists(p):
            raise BuildError("gen_arm64.py did not produce %s" % p)


def stage_jni_project():
    """Derive build/jni_src from the frozen port/android/jni (which stays as is).

    port/android/jni/CMakeLists.txt cannot be used where it lives: it computes

        set(SREC ${CMAKE_CURRENT_SOURCE_DIR}/../../../srec)   # -> <game>/srec
        set(WIN32DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../win32) # -> port/win32

    The file sits at port/android/jni, so three levels up is the *game*
    directory, not port/: SREC points at a directory that does not exist and
    configure dies with "Cannot find source file: .../srec/runtime/srec_core.c".
    WIN32DIR is computed with two levels and is correct, so no single location
    makes both resolve: the two paths are mutually inconsistent by one level.

    The port surface is frozen, so instead of editing it this stages a copy in
    build/ and replaces exactly those two set() lines with absolute paths
    (verified by exact string match, so a future edit to the frozen file is
    detected instead of silently ignored), then appends apk/jni/target_extras.cmake.
    """
    src = os.path.join(PORT, "android", "jni")
    dst = os.path.join(BUILD, "jni_src")
    shutil.rmtree(dst, ignore_errors=True)
    os.makedirs(dst)
    for name in ("CMakeLists.txt", "platform_android.c", "render_gles.c"):
        shutil.copyfile(os.path.join(src, name), os.path.join(dst, name))
    for name in ("input_android.c", "input_android.h", "port_fixups.h",
                 "gl_demo.c"):
        path = os.path.join(JNI_DIR, name)
        if os.path.exists(path):
            shutil.copyfile(path, os.path.join(dst, name))

    def posix(p):
        return p.replace("\\", "/")

    subs = [
        ("set(SREC     ${CMAKE_CURRENT_SOURCE_DIR}/../../../srec)",
         'set(SREC     "%s")' % posix(os.path.join(PORT, "srec"))),
        ("set(WIN32DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../win32)",
         'set(WIN32DIR "%s")' % posix(os.path.join(PORT, "win32"))),
    ]
    cmake_path = os.path.join(dst, "CMakeLists.txt")
    with open(cmake_path, "r", encoding="utf-8") as f:
        text = f.read()
    for old, new in subs:
        if old not in text:
            raise BuildError(
                "port/android/jni/CMakeLists.txt no longer contains the line\n"
                "    %s\n"
                "so the path workaround in build_apk.py must be revisited. "
                "The frozen file was probably fixed; drop the corresponding "
                "substitution." % old)
        text = text.replace(old, new)
    extras = os.path.join(JNI_DIR, "target_extras.cmake")
    with open(extras, "r", encoding="utf-8") as f:
        text += ("\n\n# ---- appended by port/apk/tools/build_apk.py from "
                 "port/apk/jni/target_extras.cmake ----\n" + f.read())
    with open(cmake_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    say("  staged %s (frozen CMakeLists + 2 path fixups + input_android.c)"
        % os.path.relpath(dst, PORT))
    return dst


def stage_native(tools, jobs):
    step("2/8 build libenclave_port.so for %s (NDK cmake)" % ABI)
    project = stage_jni_project()
    native = os.path.join(BUILD, "native")
    cache = os.path.join(native, "CMakeCache.txt")
    if os.path.exists(cache):
        # Re-configuring a build tree against a different source dir is refused
        # by CMake; drop the tree when the staged project moved (or on a first
        # run after the workaround above changed the layout).
        with open(cache, "r", encoding="utf-8", errors="replace") as f:
            home = [ln.split("=", 1)[1].strip() for ln in f
                    if ln.startswith("CMAKE_HOME_DIRECTORY:")]
        if home and os.path.normcase(home[0]) != os.path.normcase(
                os.path.abspath(project)):
            say("  native build tree was configured for %s, wiping it" % home[0])
            shutil.rmtree(native, ignore_errors=True)
    os.makedirs(native, exist_ok=True)
    cmd = [tools.cmake, "-G", "Ninja",
           "-S", project, "-B", native,
           "-DCMAKE_TOOLCHAIN_FILE=" + tools.toolchain,
           "-DANDROID_ABI=" + ABI,
           "-DANDROID_PLATFORM=android-%d" % MIN_SDK,
           "-DCMAKE_BUILD_TYPE=Release",
           # The NDK toolchain puts -g in CMAKE_C_FLAGS and -O3 in the Release
           # flags; -g0 (last wins) drops ~270 MB of DWARF from the .so and -O2
           # matches the host build (build_fast.py compiles with -O2).  Nothing
           # here changes code semantics, only debug info and inlining.
           "-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG -g0"]
    if os.path.exists(tools.ninja):
        cmd.append("-DCMAKE_MAKE_PROGRAM=" + tools.ninja)
    run(cmd, tools=tools, max_lines=40)
    run([tools.cmake, "--build", native, "--target", "enclave_port",
         "--", "-j", str(jobs)], tools=tools, max_lines=VERBOSE_LINES)

    hits = glob.glob(os.path.join(native, "**", "libenclave_port.so"),
                     recursive=True)
    if not hits:
        raise BuildError("cmake build produced no libenclave_port.so")
    so = max(hits, key=os.path.getmtime)
    libdir = os.path.join(BUILD, "lib", ABI)
    os.makedirs(libdir, exist_ok=True)
    dst = os.path.join(libdir, "libenclave_port.so")
    shutil.copyfile(so, dst)
    say("  libenclave_port.so: %.1f MB -> %s"
        % (os.path.getsize(dst) / 1048576.0, os.path.relpath(dst, PORT)))
    return dst


def stage_java(tools):
    step("3/8 compile Java sources (javac)")
    classes = os.path.join(BUILD, "classes")
    shutil.rmtree(classes, ignore_errors=True)
    os.makedirs(classes, exist_ok=True)
    srcs = sorted(glob.glob(os.path.join(JAVA_SRC, "**", "*.java"),
                            recursive=True))
    if not srcs:
        raise BuildError("no .java sources under %s" % JAVA_SRC)
    # NOTE: -bootclasspath is rejected by JDK 17 together with -target 17
    # ("option --boot-class-path not allowed with target 17"), so android.jar is
    # supplied on the classpath instead: same API surface, same class file
    # version 61, and no dependency on rt.jar.
    run([tools.javac, "-source", "17", "-target", "17",
         "-encoding", "UTF-8", "-Xlint:-options",
         "-classpath", tools.android_jar, "-d", classes] + srcs,
        tools=tools, max_lines=VERBOSE_LINES)
    n = len(glob.glob(os.path.join(classes, "**", "*.class"), recursive=True))
    say("  %d sources -> %d class files" % (len(srcs), n))
    return classes


def stage_dex(tools, classes):
    step("4/8 dex (d8)")
    dexdir = os.path.join(BUILD, "dex")
    shutil.rmtree(dexdir, ignore_errors=True)
    os.makedirs(dexdir, exist_ok=True)
    cls = sorted(glob.glob(os.path.join(classes, "**", "*.class"), recursive=True))
    run_bat(tools.d8, ["--release", "--lib", tools.android_jar,
                       "--min-api", str(MIN_SDK), "--output", dexdir] + cls,
            tools, max_lines=VERBOSE_LINES)
    dex = os.path.join(dexdir, "classes.dex")
    if not os.path.exists(dex):
        raise BuildError("d8 produced no classes.dex")
    say("  classes.dex: %d bytes" % os.path.getsize(dex))
    return dex


def stage_package(tools, dex, so):
    step("5/8 link resources + package (aapt2)")
    res_out = os.path.join(BUILD, "res")
    shutil.rmtree(res_out, ignore_errors=True)
    os.makedirs(res_out, exist_ok=True)
    flats = []
    if os.path.isdir(RES_DIR):
        run([tools.aapt2, "compile", "--dir", RES_DIR, "-o", res_out],
            tools=tools)
        flats = sorted(glob.glob(os.path.join(res_out, "*.flat")))
        say("  compiled %d resource file(s)" % len(flats))

    unsigned = os.path.join(BUILD, "unsigned.apk")
    if os.path.exists(unsigned):
        os.remove(unsigned)
    run([tools.aapt2, "link", "-o", unsigned,
         "-I", tools.android_jar,
         "--manifest", MANIFEST,
         "--min-sdk-version", str(MIN_SDK),
         "--target-sdk-version", str(TARGET_SDK),
         "--version-code", "1", "--version-name", "1.0"] + flats, tools=tools)

    # aapt2 does not package code or native libraries, so add them to the zip.
    # The .so is STORED (uncompressed) so that zipalign -p can page align it and
    # the loader can map it; classes.dex is compressed as usual.
    with zipfile.ZipFile(unsigned, "a", zipfile.ZIP_DEFLATED) as z:
        z.write(dex, "classes.dex")
    with zipfile.ZipFile(unsigned, "a", zipfile.ZIP_STORED) as z:
        z.write(so, "lib/%s/%s" % (ABI, os.path.basename(so)))
    with zipfile.ZipFile(unsigned) as z:
        names = z.namelist()
    for required in ("AndroidManifest.xml", "classes.dex", "resources.arsc",
                     "lib/%s/libenclave_port.so" % ABI):
        if required not in names:
            raise BuildError("%s missing from %s" % (required, unsigned))
    say("  %s: %d entries, %.1f MB"
        % (os.path.basename(unsigned), len(names),
           os.path.getsize(unsigned) / 1048576.0))
    return unsigned


def stage_align(tools, unsigned):
    step("6/8 zipalign -p 4")
    aligned = os.path.join(BUILD, "aligned.apk")
    if os.path.exists(aligned):
        os.remove(aligned)
    run([tools.zipalign, "-p", "-f", "4", unsigned, aligned], tools=tools,
        max_lines=VERBOSE_LINES)
    say("  aligned.apk: %.1f MB" % (os.path.getsize(aligned) / 1048576.0))
    return aligned


def stage_keystore(tools):
    ks = os.path.join(BUILD, "debug.keystore")
    if os.path.exists(ks):
        return ks
    say("  creating debug keystore (androiddebugkey / android)")
    run([tools.keytool, "-genkeypair", "-keystore", ks,
         "-storetype", "PKCS12", "-storepass", "android", "-keypass", "android",
         "-alias", "androiddebugkey", "-keyalg", "RSA", "-keysize", "2048",
         "-validity", "10000",
         "-dname", "CN=Android Debug,O=Android,C=US"], tools=tools,
        max_lines=VERBOSE_LINES)
    return ks


def stage_sign(tools, aligned, keystore):
    step("7/8 apksigner sign")
    os.makedirs(OUT, exist_ok=True)
    apk = os.path.join(OUT, APK_NAME)
    if os.path.exists(apk):
        os.remove(apk)
    run_bat(tools.apksigner, [
        "sign", "--ks", keystore,
        "--ks-key-alias", "androiddebugkey",
        "--ks-pass", "pass:android", "--key-pass", "pass:android",
        # v4 would leave an extra .idsig file next to the APK; out/ holds one
        # artifact only.  v2+v3 are what an Android 8+ installer needs.
        "--v4-signing-enabled", "false",
        "--out", apk, aligned], tools, max_lines=VERBOSE_LINES)
    say("  %s: %.1f MB (%d bytes)"
        % (os.path.relpath(apk, PORT), os.path.getsize(apk) / 1048576.0,
           os.path.getsize(apk)))
    return apk


def stage_verify(tools, apk, full=True):
    step("8/8 verify")
    ok = True

    say("\n-- file --")
    say("  %s" % apk)
    say("  size: %d bytes (%.1f MB)"
        % (os.path.getsize(apk), os.path.getsize(apk) / 1048576.0))

    say("\n-- apksigner verify --")
    try:
        out = run_bat(tools.apksigner, ["verify", "--verbose", "--print-certs",
                                        apk], tools, quiet=True)
        for line in out.rstrip().splitlines():
            if line.strip():
                say("  " + line.strip())
    except BuildError as e:
        say("  %s" % e)
        ok = False

    say("\n-- aapt2 dump badging --")
    try:
        badging = run([tools.aapt2, "dump", "badging", apk], tools=tools,
                      quiet=True)
        for line in badging.rstrip().splitlines():
            say("  " + line)
        checks = [
            ("package: name='%s'" % PACKAGE, "package name"),
            ("minSdkVersion:'%d'" % MIN_SDK, "minSdkVersion"),
            ("targetSdkVersion:'%d'" % TARGET_SDK, "targetSdkVersion"),
            ("native-code: '%s'" % ABI, "native-code ABI"),
        ]
        say("")
        for needle, what in checks:
            good = needle in badging
            say("  [%s] %s: %s" % ("ok" if good else "FAIL", what, needle))
            ok = ok and good
    except BuildError as e:
        say("  %s" % e)
        ok = False

    say("\n-- packaged entries (unzip -l) --")
    try:
        with zipfile.ZipFile(apk) as z:
            infos = z.infolist()
            for i in infos:
                say("  %10d  %s" % (i.file_size, i.filename))
            names = [i.filename for i in infos]
            so_name = "lib/%s/libenclave_port.so" % ABI
            for required in ("AndroidManifest.xml", "classes.dex",
                             "resources.arsc", so_name):
                good = required in names
                say("  [%s] contains %s" % ("ok" if good else "FAIL", required))
                ok = ok and good
            data = z.read(so_name) if so_name in names else b""
    except BuildError as e:
        say("  %s" % e)
        return False

    say("\n-- packaged .so (ELF) --")
    if not data:
        say("  FAIL: no native library in the APK")
        return False
    problems, quote = elf_report(os.path.join(OUT, APK_NAME), data, tools)
    for line in quote:
        say(line)
    if problems:
        ok = False
        say("  [FAIL] ELF/NEEDED verification")
    else:
        say("  [ok] arm64 ELF shared object, NEEDED are Android system libs only")

    say("\n%s" % ("VERIFICATION PASSED" if ok else "VERIFICATION FAILED"))
    return ok


# --- main -------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Build enclave-port-debug.apk without Gradle.")
    ap.add_argument("--check", action="store_true",
                    help="only verify an existing APK (no build)")
    ap.add_argument("--apk", default=None, help="APK to verify with --check")
    ap.add_argument("--skip-gen", action="store_true",
                    help="do not run gen_arm64.py (reuse out_arm64)")
    ap.add_argument("--force-gen", action="store_true",
                    help="re-translate every module")
    ap.add_argument("--clean", action="store_true",
                    help="remove port/apk/build and port/apk/out, then build")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4)),
                    help="parallel compile jobs for the native build")
    ap.add_argument("--verbose", action="store_true",
                    help="print the full output of every tool (thousands of "
                         "benign x87 pointer-type warnings from the generated C)")
    a = ap.parse_args(argv)

    global VERBOSE_LINES
    if a.verbose:
        VERBOSE_LINES = None

    t0 = time.time()
    tools = Tools()

    if a.check:
        apk = a.apk or os.path.join(OUT, APK_NAME)
        if not os.path.exists(apk):
            raise BuildError("no APK at %s -- build it first" % apk)
        say("Checking %s" % apk)
        tools.describe()
        return 0 if stage_verify(tools, apk) else 1

    if a.clean:
        for d in (BUILD, OUT):
            if os.path.isdir(d):
                shutil.rmtree(d)
                say("removed %s" % os.path.relpath(d, PORT))

    os.makedirs(BUILD, exist_ok=True)
    say("Enclave Android APK build")
    tools.describe()

    if not a.skip_gen:
        stage_gen(tools, a.force_gen)
    else:
        step("1/8 generate arm64 translation units: skipped (--skip-gen)")
        if not os.path.exists(os.path.join(PORT, "srec", "out_arm64",
                                           "func_table.c")):
            raise BuildError("--skip-gen given but out_arm64/func_table.c is "
                             "missing; run gen_arm64.py first")
    so = stage_native(tools, a.jobs)
    classes = stage_java(tools)
    dex = stage_dex(tools, classes)
    unsigned = stage_package(tools, dex, so)
    aligned = stage_align(tools, unsigned)
    keystore = stage_keystore(tools)
    apk = stage_sign(tools, aligned, keystore)

    ok = stage_verify(tools, apk)
    say("\ntotal build time: %.1f s" % (time.time() - t0))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BuildError as e:
        print("\nBUILD FAILED: %s" % e, file=sys.stderr)
        sys.exit(1)
