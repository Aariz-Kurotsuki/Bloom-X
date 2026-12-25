#!/usr/bin/env python3
"""
items.py — stored benchmarks for the JIT loop-body batch items 6, 8a, 8b, 9a
and 9b (the sources were originally kept outside the repo in /tmp/bxprobe).

Each benchmark is a `bench_*.bx` file with the same algorithm in C and Rust
next to it (`bench_*.c`, `bench_*.rs`); the checksum printed by every engine
must be identical.

    swbench/bench_sw.bx         item 6   switch lowered to a compare chain
    cybench/bench_tm.bx         item 8a  cycle N (int count)
    cybench/bench_tm_f.bx       item 8a  cycle N (float count)
    cybench/bench_ea.bx         item 8b  cycle each over int lists
    nbbench/bench_nb.bx         item 9a  numeric builtins in the loop body
    fnbench/bench_inl.bx        item 9b  pure user-function inlining
                                         (resonates stdlib/math.bx; run from
                                         the repo root, as this script does)

C is compiled with `gcc -O2`, Rust with `rustc -O` (as in the original
measurements).  As with funcbench, the C/Rust programs are pure
computations, so an optimiser may fold or inline the whole benchmark at
compile time; their figures are then near the process-start floor and are
a lower bound rather than a like-for-like comparison.

Usage:
    python3 benchmarks/items.py                      # BloomX + C + Rust, 3 reps
    python3 benchmarks/items.py --reps 7
    python3 benchmarks/items.py --vm-bin /path/to/bloomx-vmonly
    python3 benchmarks/items.py --before-bin /path/to/older/bloomx
    python3 benchmarks/items.py --only swbench,fnbench
"""
import argparse
import glob
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)                         # bloomx/
DIRS = ["swbench", "cybench", "nbbench", "fnbench"]
TIMEOUT = 300


def rustc_bin():
    r = shutil.which("rustc")
    if r:
        return r
    cand = os.path.expanduser("~/.cargo/bin/rustc")
    return cand if os.path.isfile(cand) and os.access(cand, os.X_OK) else None


def discover(only):
    out = []
    for d in DIRS:
        if only and d not in only:
            continue
        for bx in sorted(glob.glob(os.path.join(HERE, d, "bench_*.bx"))):
            base = bx[:-3]
            if os.path.isfile(base + ".c") and os.path.isfile(base + ".rs"):
                out.append((d, os.path.basename(base), bx, base + ".c",
                            base + ".rs"))
    return out


def run_once(cmd, cwd):
    t = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=cwd,
                       timeout=TIMEOUT)
    dt = time.perf_counter() - t
    if r.returncode != 0:
        raise RuntimeError("%s failed: %s" % (cmd, r.stderr.strip()[:300]))
    return dt * 1000.0, r.stdout.strip()


def same_output(a, b):
    if a == b:
        return True
    try:
        return float(a) == float(b)
    except ValueError:
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--bx-bin", default=os.path.join(ROOT, "bloomx"))
    ap.add_argument("--vm-bin", default="",
                    help="a BloomX build with -DBLOOMX_JIT_FASTPATH=0")
    ap.add_argument("--before-bin", default="",
                    help="an older BloomX binary (e.g. built from a commit "
                         "before the item)")
    ap.add_argument("--rustc", default="", help="path to rustc")
    ap.add_argument("--only", default="",
                    help="comma-separated subset of %s" % ",".join(DIRS))
    args = ap.parse_args()
    only = [x for x in args.only.split(",") if x]

    benches = discover(only)
    if not benches:
        print("no benchmarks found", file=sys.stderr)
        return 2
    rc = args.rustc or rustc_bin()
    tmp = tempfile.mkdtemp(prefix="bx_items_")
    try:
        engines = [("BloomX JIT", "bx", args.bx_bin)]
        if args.vm_bin and os.access(args.vm_bin, os.X_OK):
            engines.append(("VM-only", "bx", args.vm_bin))
        if args.before_bin and os.access(args.before_bin, os.X_OK):
            engines.append(("before", "bx", args.before_bin))
        c_bins = {}
        r_bins = {}
        for d, name, bx, csrc, rsrc in benches:
            cb = os.path.join(tmp, name + "_c")
            subprocess.run(["gcc", "-O2", "-std=c99", "-o", cb, csrc, "-lm"],
                           check=True)
            c_bins[bx] = cb
            if rc:
                rb = os.path.join(tmp, name + "_rs")
                subprocess.run([rc, "-O", "-o", rb, rsrc], check=True)
                r_bins[bx] = rb
        engines.append(("C -O2", "c", None))
        if rc:
            engines.append(("Rust -O", "rs", None))
        else:
            print("rustc not found: Rust column skipped", file=sys.stderr)

        names = [e[0] for e in engines]
        print("JIT loop-body item benchmarks (median of %d runs, ms, whole "
              "process)" % args.reps)
        print("engines: " + ", ".join(names))
        print()
        print("%-22s " % "benchmark" + "".join("%11s" % n for n in names) +
              "  output")
        print("-" * (23 + 11 * len(names) + 26))
        ok_all = True
        for d, name, bx, csrc, rsrc in benches:
            base = bx[:-3]
            outs = {}
            row = []
            for ename, kind, path in engines:
                if kind == "bx":
                    cmd = [path, bx]
                    cwd = ROOT
                elif kind == "c":
                    cmd = [c_bins[bx]]
                    cwd = None
                else:
                    cmd = [r_bins[bx]]
                    cwd = None
                run_once(cmd, cwd)                       # warmup
                ts = []
                for _ in range(args.reps):
                    dt, out = run_once(cmd, cwd)
                    ts.append(dt)
                    outs[ename] = out
                row.append(statistics.median(ts))
            ref = outs[names[0]]
            for ename in names[1:]:
                if not same_output(ref, outs[ename]):
                    ok_all = False
                    print("  OUTPUT MISMATCH %s: %s=%r vs %s=%r"
                          % (name, names[0], ref, ename, outs[ename]))
            label = d + "/" + name
            print("%-22s " % label + "".join("%11.2f" % v for v in row) +
                  "  " + ref[:24])
        print()
        print("C and Rust are compiled with gcc -O2 / rustc -O; pure programs "
              "may be folded at compile time, so those figures are a "
              "process-start lower bound.")
        return 0 if ok_all else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
