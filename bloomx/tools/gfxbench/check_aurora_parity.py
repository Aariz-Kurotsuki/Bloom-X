#!/usr/bin/env python3
"""check_aurora_parity.py — keep the AURORA benchmark scene in sync.

tools/gfxbench/bench_aurora.bx is a hand-copied port of the hot-path scene
functions from examples/06-ffi/gfx_aurora.bx.  A comment cannot stop the two
copies drifting apart, so this test extracts every top-level `func NAME ... ]`
block (up to the closing `]` in column 0) from the demo and requires every
function the benchmark defines to be textually identical in the demo.

Usage: python3 tools/gfxbench/check_aurora_parity.py [repo_root]
Exit status 0 when identical, 1 on drift or a missing function.
"""
import os
import sys

SHARED = [
    "pack_rgb", "palette_weights", "build_rows", "build_ridge",
    "build_columns", "draw_sky", "draw_water",
]


def funcs(path):
    with open(path, "r", encoding="utf-8") as fh:
        lines = fh.read().splitlines()
    out = {}
    i = 0
    while i < len(lines):
        line = lines[i]
        if line.startswith("func "):
            name = line[5:].split("(", 1)[0].strip()
            j = i + 1
            while j < len(lines) and lines[j] != "]":
                j += 1
            if j >= len(lines):
                raise SystemExit("%s: function %s has no closing ]" % (path, name))
            out[name] = lines[i:j + 1]
            i = j + 1
        else:
            i += 1
    return out


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.path.abspath(
        os.path.join(os.path.dirname(__file__), "..", ".."))
    demo_path = os.path.join(root, "examples", "06-ffi", "gfx_aurora.bx")
    bench_path = os.path.join(root, "tools", "gfxbench", "bench_aurora.bx")
    demo = funcs(demo_path)
    bench = funcs(bench_path)
    bad = 0
    for name in SHARED:
        if name not in bench:
            print("FAIL: bench_aurora.bx is missing shared function %s" % name)
            bad += 1
            continue
        if name not in demo:
            print("FAIL: gfx_aurora.bx is missing shared function %s" % name)
            bad += 1
            continue
        if demo[name] != bench[name]:
            print("FAIL: %s drifted between gfx_aurora.bx and bench_aurora.bx" % name)
            bad += 1
            continue
        print("ok: %s (%d lines identical)" % (name, len(bench[name])))
    extra = sorted(set(bench) - set(SHARED))
    if extra:
        print("note: bench-only functions not checked: %s" % ", ".join(extra))
    if bad:
        return 1
    print("AURORA scene copies agree (%d shared functions)" % len(SHARED))
    return 0


if __name__ == "__main__":
    sys.exit(main())
