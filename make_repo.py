#!/usr/bin/env python3
"""Preflight checks and one-command local repository setup for the public release.

The package in this directory is ready to become a git repository.  Nothing here
pushes anything unless you explicitly pass --push (and you have credentials).

    python make_repo.py                   # preflight check + git init/add/commit (local only)
    python make_repo.py --check           # preflight check only (no git changes)
    python make_repo.py --remote https://github.com/<USER>/EnclaveRecomp.git
                                          # + add/set the 'origin' remote
    python make_repo.py --remote ... --push
                                          # + git push -u origin main (explicit, needs auth)

The preflight refuses game files, generated code, binaries, oversized files and
common secret/personal-path patterns, so that a mistyped `git add -A` cannot
publish the wrong thing.  It never deletes anything.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

# Console output: UTF-8 with replacement, so the (Russian/English) messages
# print cleanly on a Russian Windows code page too.
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass

ROOT = Path(__file__).resolve().parent
SELF = Path(__file__).resolve()
MAX_TOTAL_BYTES = 60 * 1024 * 1024          # package ceiling (source + docs only)
MAX_FILE_BYTES = 8 * 1024 * 1024            # no single file above this
BANNED_EXT = {
    # game executables/libraries/data
    ".exe", ".dll", ".ocx", ".ax", ".cab", ".msi", ".iso", ".bin",
    ".xtc", ".xwc", ".xrg", ".xmd", ".xw", ".xsu", ".xsa", ".xtx", ".xfc",
    ".xdf", ".mpp", ".cfg", ".pak", ".dat", ".bik", ".bkv", ".wav", ".mp3",
    ".ogg", ".mp4", ".avi", ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp",
    # generated / build output / binaries
    ".apk", ".aab", ".dex", ".class", ".obj", ".o", ".a", ".so", ".lib",
    ".pdb", ".keystore", ".jks", ".pyc", ".log", ".zip", ".7z", ".rar",
    ".tar", ".gz", ".xz", ".zst",
}
BANNED_DIR_PARTS = {
    "out_host", "out_arm64", "out_gen", "out", "toolchain", "apk_backups",
    "devshots", "screenshots", "media", "work", "build", "__pycache__",
    "ffmpeg", ".git", ".idea", ".vscode",
}
REQUIRED = [
    "README.md", "LICENSE", "LICENSE-GPL-3.0.txt", "NOTICE",
    "ARCHITECTURE.md", "BUILD.md", "STATUS.md", "ROADMAP.md", "CREDITS.md",
    "THIRD_PARTY_NOTICES.md", ".gitignore", "PUBLISH_INSTRUCTIONS.md",
    "make_repo.py",
]
# Common secret / personal-data patterns.  (make_repo.py itself is skipped.)
SECRET_PATTERNS = [
    (r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----", "private key block"),
    (r"\bghp_[A-Za-z0-9]{30,}", "GitHub personal access token"),
    (r"\bgithub_pat_[A-Za-z0-9_]{30,}", "GitHub fine-grained token"),
    (r"\bAKIA[0-9A-Z]{16}\b", "AWS access key id"),
    (r"\bsk-[A-Za-z0-9]{24,}\b", "API secret key"),
    (r"\bxox[baprs]-[A-Za-z0-9-]{10,}", "Slack token"),
    (r"(?i)\b(?:password|passwd|pwd)\s*[:=]\s*['\"][^'\"\s]{4,}['\"]", "hard-coded password"),
    (r"(?i)\b(?:api[_-]?key|secret[_-]?key|access[_-]?token)\s*[:=]\s*['\"][^'\"\s]{8,}['\"]", "hard-coded secret/token"),
    (r"D:\\Games\\Enclave", "author's local game path"),
    (r"C:\\Users\\[A-Za-z0-9_.-]+", "local Windows user path"),
    (r"/home/[A-Za-z0-9_.-]+/", "local POSIX user path"),
    (r"\b\d{8}[A-Z]{2}\d{6}\b", "device-serial-like string"),
]
TEXT_EXT = {
    ".md", ".txt", ".py", ".c", ".h", ".cpp", ".hpp", ".java", ".xml",
    ".cmake", ".json", ".S", ".cmd", ".bat", ".gitignore", ".gitattributes",
    ".xml", ".yml", ".yaml", ".toml", ".sh", "",
}
GITIGNORE_MUST = ["Enclave.exe", "*.dll", "Sbz1/", "*.bik", "*.bkv", "*.xtc", "out_host/", "out_arm64/"]


def run(cmd, cwd=None, check=False):
    p = subprocess.run(cmd, cwd=str(cwd or ROOT), text=True, capture_output=True)
    if check and p.returncode != 0:
        raise SystemExit("command failed: %s\n%s\n%s" % (" ".join(cmd), p.stdout, p.stderr))
    return p


def walk_files():
    out = []
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in (".git",)]
        for name in filenames:
            out.append(Path(dirpath) / name)
    return sorted(out)


def preflight(quiet=False):
    errors = []
    warnings = []
    files = walk_files()
    total = 0
    ext_counts = {}
    largest = []
    for f in files:
        rel = f.relative_to(ROOT)
        rel_posix = rel.as_posix()
        total += f.stat().st_size
        largest.append((f.stat().st_size, rel_posix))
        ext = f.suffix.lower()
        ext_counts[ext or "(none)"] = ext_counts.get(ext or "(none)", 0) + 1
        parts = rel.parts
        if rel_posix.startswith("port/srec/out") or any(p in BANNED_DIR_PARTS for p in parts):
            errors.append("%s: banned directory/file name in package (%s)" % (rel_posix, "banned path"))
        if ext in BANNED_EXT:
            errors.append("%s: banned extension %r (game data/binary/generated output)" % (rel_posix, ext))
        if f.stat().st_size > MAX_FILE_BYTES:
            errors.append("%s: %.1f MB > per-file limit (%.0f MB)" % (rel_posix, f.stat().st_size / 1e6, MAX_FILE_BYTES / 1e6))
        if f.is_symlink():
            errors.append("%s: symlinks are not expected in the package" % rel_posix)
        # binary sniff + text checks
        try:
            data = f.read_bytes()
        except OSError as e:
            errors.append("%s: unreadable (%s)" % (rel_posix, e))
            continue
        if b"\x00" in data[:8192]:
            errors.append("%s: looks binary (NUL bytes) — should not be in the public package" % rel_posix)
            continue
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            if ext in TEXT_EXT:
                errors.append("%s: not valid UTF-8" % rel_posix)
            continue
        if f.resolve() != SELF:
            for pat, what in SECRET_PATTERNS:
                m = re.search(pat, text)
                if m:
                    # allow the harmless phrase in docs that explains what is NOT present
                    errors.append("%s: possible %s: %r" % (rel_posix, what, m.group(0)[:60]))
        if ext not in (".c", ".h", ".cpp", ".hpp", ".py", ".java", ".md", ".txt", ".json", ".cmake", ".xml", ".s", ".cmd", ".bat", "", ".gitignore", ".gitattributes"):
            warnings.append("%s: unexpected file type" % rel_posix)

    if total > MAX_TOTAL_BYTES:
        errors.append("total package size %.1f MB > limit %.0f MB" % (total / 1e6, MAX_TOTAL_BYTES / 1e6))
    for req in REQUIRED:
        if not (ROOT / req).is_file():
            errors.append("missing required file: %s" % req)
    readme = (ROOT / "README.md").read_text(encoding="utf-8") if (ROOT / "README.md").is_file() else ""
    if "NOT PLAYABLE" not in readme or "НЕ ИГРАБЕЛЕН" not in readme:
        errors.append("README.md: the bilingual NOT PLAYABLE / НЕ ИГРАБЕЛЕН warning is missing")
    if "no game code or assets" not in readme.lower():
        errors.append("README.md: the 'no game code or assets' notice is missing")
    status = (ROOT / "STATUS.md").read_text(encoding="utf-8") if (ROOT / "STATUS.md").is_file() else ""
    if "NOT yet playable" not in status:
        errors.append("STATUS.md: 'Known issues — NOT yet playable' section is missing")
    lic = (ROOT / "LICENSE").read_text(encoding="utf-8") if (ROOT / "LICENSE").is_file() else ""
    if not lic.lstrip().startswith("MIT License"):
        errors.append("LICENSE does not look like the MIT license (if you switched to GPL-3.0, update this check/message)")
    gi = (ROOT / ".gitignore").read_text(encoding="utf-8") if (ROOT / ".gitignore").is_file() else ""
    for token in GITIGNORE_MUST:
        if token not in gi:
            errors.append(".gitignore does not cover %r" % token)
    if (ROOT / "docs" / "media").exists() or any(f.suffix.lower() in (".png", ".jpg", ".jpeg", ".gif") for f in files):
        errors.append("screenshots/images found — publication is configured without screenshots; remove docs/media and image files (or update make_repo.py and README)")

    if not quiet:
        print("=" * 72)
        print("Preflight — public_release package")
        print("=" * 72)
        print("location   : %s" % ROOT)
        print("files      : %d" % len(files))
        print("total size : %.2f MB (%d bytes)" % (total / 1e6, total))
        print("types      : %s" % ", ".join("%s=%d" % (k, v) for k, v in sorted(ext_counts.items(), key=lambda kv: (-kv[1], kv[0]))))
        print("largest    :")
        for size, rel in sorted(largest, reverse=True)[:8]:
            print("   %7.1f KB  %s" % (size / 1024, rel))
        print("required   : OK" if not any("missing required" in e for e in errors) else "required   : MISSING FILES")
        print("warnings   : %d" % len(warnings))
        for w in warnings[:10]:
            print("   ! " + w)
        if errors:
            print("\nERRORS (%d):" % len(errors))
            for e in errors:
                print("   FAIL " + e)
        else:
            print("\nRESULT: PASS — no game data/binaries/oversized files/secrets detected")
    return errors, warnings, total, len(files)


def git_version():
    if not shutil.which("git"):
        return None
    p = run(["git", "--version"])
    return p.stdout.strip() if p.returncode == 0 else None


def git_repo_state():
    if not (ROOT / ".git").exists():
        return "no-git"
    p = run(["git", "rev-parse", "--is-inside-work-tree"])
    return "git" if p.returncode == 0 and p.stdout.strip() == "true" else "no-git"


def main():
    ap = argparse.ArgumentParser(description="Preflight + local git repo setup for the public release.")
    ap.add_argument("--check", action="store_true", help="only run the preflight checks; do not touch git")
    ap.add_argument("--remote", metavar="URL", help="add/set the 'origin' remote (e.g. https://github.com/<USER>/EnclaveRecomp.git)")
    ap.add_argument("--push", action="store_true", help="push to origin after committing (explicit; requires credentials)")
    ap.add_argument("--name", default="EnclaveRecomp", help="repository name suggested in messages (default: EnclaveRecomp)")
    ap.add_argument("--message", default="Initial public release: Enclave static-recompilation experiment (WIP, not playable)", help="commit message")
    a = ap.parse_args()

    errors, warnings, total, nfiles = preflight()
    if errors:
        print("\nPreflight failed. Fix the errors above before creating/pushing the repository.")
        return 1
    if a.check:
        print("\nPreflight OK (--check: no git changes made).")
        return 0

    gv = git_version()
    print("\ngit: %s" % (gv or "NOT FOUND"))
    if not gv:
        print("Install git (https://git-scm.com/) and re-run. Nothing was changed.")
        return 1

    state = git_repo_state()
    if state == "no-git":
        r = run(["git", "init", "-b", "main"])
        if r.returncode != 0:
            r = run(["git", "init"])
            run(["git", "checkout", "-b", "main"])
        print("initialised git repository (branch main)")
    else:
        print("git repository already initialised")

    run(["git", "add", "-A"], check=False)
    # Re-check the staged set: ignore rules could be bypassed by an earlier force-add.
    ls = run(["git", "ls-files", "-z"])
    staged = [x for x in ls.stdout.split("\0") if x]
    banned = [p for p in staged if Path(p).suffix.lower() in BANNED_EXT
              or p.startswith("port/srec/out") or any(part in BANNED_DIR_PARTS for part in Path(p).parts)]
    if banned:
        print("REFUSING to commit: staged files look banned/generated:")
        for b in banned[:20]:
            print("   " + b)
        print("Run `git rm --cached <file>` for them and fix .gitignore; nothing was committed.")
        return 1
    print("staged files: %d (total %.2f MB)" % (len(staged), total / 1e6))

    diff = run(["git", "diff", "--cached", "--quiet"])
    if diff.returncode == 0:
        print("nothing to commit (working tree matches HEAD)")
    else:
        r = run(["git", "commit", "-m", a.message])
        if r.returncode != 0:
            print("git commit failed:\n" + (r.stdout + r.stderr).strip())
            print("\nSet your identity once and re-run:\n  git config user.name \"Your Name\"\n  git config user.email \"you@example.com\"")
            return 1
        print("committed: %s" % a.message)

    if a.remote:
        cur = run(["git", "remote", "get-url", "origin"])
        if cur.returncode == 0:
            run(["git", "remote", "set-url", "origin", a.remote], check=True)
            print("origin updated: %s" % a.remote)
        else:
            run(["git", "remote", "add", "origin", a.remote], check=True)
            print("origin added: %s" % a.remote)

    have_remote = run(["git", "remote", "get-url", "origin"]).returncode == 0
    if a.push:
        if not have_remote:
            print("--push given but no 'origin' remote: pass --remote URL first.")
            return 1
        r = run(["git", "push", "-u", "origin", "main"])
        if r.returncode != 0:
            print("git push failed (auth/network/remote?):\n" + (r.stdout + r.stderr).strip())
            return 1
        print("pushed to origin main")
    else:
        print("\nNext steps (nothing was pushed):")
        print("  1. create an EMPTY repository on GitHub (no README/license/.gitignore), e.g.:")
        print("       name: %s" % a.name)
        print("       description: Unofficial static recompilation/Android port experiment of Enclave (2002) — WIP, not yet playable")
        if not have_remote:
            print("  2. add the remote and push:")
            print("       git remote add origin https://github.com/<USER>/%s.git" % a.name)
            print("       git push -u origin main")
        else:
            print("  2. push:")
            print("       git push -u origin main")
        print("  (or re-run: python make_repo.py --remote https://github.com/<USER>/%s.git --push)" % a.name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
