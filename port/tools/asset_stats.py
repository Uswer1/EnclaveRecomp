#!/usr/bin/env python3
"""Per-folder asset histogram for the extracted Enclave payload."""
import os
import sys


def main(root):
    total = 0
    for dirpath, dirnames, filenames in os.walk(root):
        rel = os.path.relpath(dirpath, root)
        ex = {}
        size = 0
        for f in filenames:
            e = os.path.splitext(f)[1].lower()
            ex[e] = ex.get(e, 0) + 1
            try:
                size += os.path.getsize(os.path.join(dirpath, f))
            except OSError:
                pass
        total += size
        if len(filenames) > 6:
            print("%-34s %5d files %8.1f MB  %s" % (rel, len(filenames), size / 1048576.0, ex))
    print("TOTAL %.1f MB" % (total / 1048576.0))


if __name__ == "__main__":
    main(sys.argv[1])