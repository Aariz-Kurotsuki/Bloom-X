#!/usr/bin/env python3
"""
run.py — JIT loop benchmarks: BloomX (JIT fast path on), BloomX with the JIT
fast path compiled out (pure bytecode VM), C -O3 and Rust (opt-level 3).

Each loop is 2,000,000 iterations.  The four programs are the same algorithm
in each language; checksums must agree.

Usage:
    python3 benchmarks/jit_loops/run.py
    python3 benchmarks/jit_loops/run.py --reps 5 --vm-bin /path/to/bloomx-vmonly
"""
import argparse
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))          # bloomx/
LOOPS = [
    ("int_loop",   "int:   s = s + i * 3 + 7"),
    ("float_loop", "float: s = s + i * 0.5 + 7.0"),
    ("int_cmp",    "int:   if i * 3 + 7 > 1500000: n = n + 1"),
    ("float_cmp",  "mixed: if i * 0.5 + 1.0 >= 500000.0: s = s + i * 0.5 + 1.0"),
]
N = 2_000_000


def rustc_bin():
    r = shutil.which("rustc")
    if r:
        return r
    cand = os.path.expanduser("~/.cargo/bin/rustc")
    return cand if os.path.isfile(cand) and os.access(cand, os.X_OK) else None


def build(tmp):
    """Compile the C and Rust programs into tmp; return dict of paths."""
    out = {}
    cbin = os.path.join(tmp, "loops_c")
    subprocess.run(["gcc", "-O3", "-std=c99", "-o", cbin,
                    os.path.join(HERE, "c", "loops.c")], check=True)
    out["C -O3"] = [cbin]
    rc = rustc_bin()
    if rc:
        rbin = os.path.join(tmp, "loops_rs")
        subprocess.run([rc, "-C", "opt-level=3", "-o", rbin,
                        os.path.join(HERE, "rs", "loops.rs")], check=True)
        out["Rust -O3"] = [rbin]
    else:
        print("rustc not found: Rust column skipped", file=sys.stderr)
    return out


def run_once(cmd, timeout=120):
    t = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    dt = time.perf_counter() - t
    if r.returncode != 0:
        raise RuntimeError("%s failed: %s" % (cmd[0], r.stderr.strip()[:200]))
    return dt, r.stdout.strip()


def same_checksum(a, b):
    if a == b:
        return True
    try:                                   # "1000013500000" vs "1000013500000.0"
        return float(a) == float(b)
    except ValueError:
        return False


def run_expr_table(reps, tmp):
    """Expression core: JIT core vs C -O3 vs Rust -O3 (same 3 expressions
    and iteration counts as tools/jit_bench.c)."""
    cbin = os.path.join(tmp, "expr_c")
    rbin = os.path.join(tmp, "expr_rs")
    subprocess.run(["gcc", "-O3", "-std=c99", "-o", cbin,
                    os.path.join(HERE, "c", "expr.c")], check=True)
    rc = rustc_bin()
    have_rust = rc is not None
    if have_rust:
        subprocess.run([rc, "-C", "opt-level=3", "-o", rbin,
                        os.path.join(HERE, "rs", "expr.rs")], check=True)

    def med(binary):
        out = None
        for _ in range(reps):
            _, o = run_once([binary])
            out = o if out is None else out
        vals = {}
        for line in out.splitlines():
            p = line.split()
            if len(p) >= 4 and p[3] == "ns/op":
                vals[p[0]] = float(p[2])
        return vals

    c_expr = med(cbin)
    r_expr = med(rbin) if have_rust else {}

    # Fresh JIT numbers from the same moment (builds bloomx/jit_bench).
    r = subprocess.run(["make", "-s", "bench-jit"], cwd=ROOT,
                       capture_output=True, text=True, timeout=180)
    if r.returncode != 0:
        print("make bench-jit failed:\n" + r.stderr[-400:], file=sys.stderr)
        return 2
    jit = {}
    cur = None
    for line in r.stdout.splitlines():
        s = line.strip()
        if s.startswith("[") and "expr]" in s:
            parts = s.split("]")[1].split("(N =")[0].strip()
            cur = parts
            jit[cur] = {}
        elif cur and "ns/op" in s:
            for key in ("JIT core", "JIT runner", "VM expr", "C (-O3)"):
                if s.startswith(key) and key not in jit[cur]:
                    jit[cur][key] = float(s.split("ns/op")[0].split()[-1])
                    break
    keymap = [("a * b + c", "int1", "int"),
              ("a * (b + c) - a / (b + 2) + c % 5", "int2", "int"),
              ("a * b + c * 0.5", "float", "float")]
    print("JIT expression core vs C -O3 vs Rust -O3 "
          "(median of %d runs, ns/op; lower is better)" % reps)
    hdr = ["JIT core", "JIT runner", "VM expr", "C -O3", "Rust -O3"]
    print("%-38s %10s %10s %10s %10s %10s" % tuple(["expression"] + hdr))
    print("-" * 92)
    for expr, ck, _ in keymap:
        j = jit.get(expr, {})
        row = [j.get("JIT core"), j.get("JIT runner"), j.get("VM expr"),
               c_expr.get(ck), r_expr.get(ck)]
        print("%-38s " % expr + " ".join(
            ("%10.2f" % v) if v is not None else "%10s" % "-" for v in row))
    print()
    print("JIT core is the native function alone; JIT runner adds env lookup,")
    print("type checks, specialization lookup and the result wrap; VM expr is")
    print("one vm_run() call per evaluation. C/Rust compile the expression")
    print("to machine code directly, so they are the lower bound for the core.")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--expr", action="store_true",
                    help="compare the JIT expression core against C/Rust "
                         "instead of running the loop benchmarks")
    ap.add_argument("--bx-bin", default=os.path.join(ROOT, "bloomx"))
    ap.add_argument("--vm-bin", default="",
                    help="a BloomX build with -DBLOOMX_JIT_FASTPATH=0 "
                         "(optional; pure bytecode VM column)")
    args = ap.parse_args()

    engines = []
    if args.bx_bin and os.access(args.bx_bin, os.X_OK):
        engines.append(("BloomX JIT", [os.path.abspath(args.bx_bin)]))
    if args.vm_bin and os.access(args.vm_bin, os.X_OK):
        engines.append(("BloomX VM-only", [os.path.abspath(args.vm_bin)]))
    tmp = tempfile.mkdtemp(prefix="bx_jit_loops_")
    try:
        if args.expr:
            return run_expr_table(args.reps, tmp)
        bins = build(tmp)
        engines += list(bins.items())
        if len(engines) < 3:
            print("need bloomx (built in the repo) and gcc/rustc", file=sys.stderr)
            return 2

        print("JIT loop benchmarks (2,000,000 iterations, median of %d runs, "
              "one warmup)" % args.reps)
        print("engines: " + ", ".join(e[0] for e in engines))
        print()
        names = [e[0] for e in engines]
        print("%-10s %-12s " % ("loop", "engine") +
              "".join("%16s" % n for n in names))
        print("-" * (28 + 16 * len(names)))
        ok_all = True
        for loop, desc in LOOPS:
            print("# %s  (%s)" % (loop, desc))
            rows = {}
            checks = {}
            for ename, ecmd in engines:
                if ename.startswith("BloomX"):
                    cmd = ecmd + [os.path.join(HERE, "bx", loop + ".bx")]
                else:
                    cmd = ecmd + [loop]
                run_once(cmd)                               # warmup
                ts = []
                for _ in range(args.reps):
                    dt, out = run_once(cmd)
                    ts.append(dt)
                    checks[ename] = out
                rows[ename] = statistics.median(ts)
            ref = None
            for ename in names:
                if ref is None:
                    ref = checks[ename]
                elif not same_checksum(checks[ename], ref):
                    ok_all = False
                    print("  CHECKSUM MISMATCH %s: %s vs %s" %
                          (ename, checks[ename], ref))
            for ename in names:
                t = rows[ename]
                print("  %-43s %8.2f ms  %8.1f ns/iter  (%s)" %
                      (ename, t * 1000, t * 1e9 / N, checks[ename]))
            print()
        print("checksums: all agree" if ok_all else "checksums: MISMATCH")
        return 0 if ok_all else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
