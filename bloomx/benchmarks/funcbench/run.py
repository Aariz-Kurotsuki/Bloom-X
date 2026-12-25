#!/usr/bin/env python3
"""
run.py — JIT item 9c function-body benchmarks: BloomX (JIT fast path on),
BloomX with the JIT fast path compiled out (pure bytecode VM, optional),
C -O2 and Rust -O.

One program per benchmark, same algorithm in each language; the printed
checksum must agree across all engines.  Sources:
  bx/<name>.bx   bloomx/
  c/<name>.c     gcc -O2
  rs/<name>.rs   rustc -O

Benchmarks:
  helper_call  M1: leaf helper called from a loop the loop JIT declines
               (try/catch in the loop body) — OP_CALL hook cost
  fib          M2: fib(32) direct recursion, entered from a native loop
  evenodd      M2: mutual recursion ev/od (forward declaration), 2000 x 60
  sum          M2: two-argument recursion sum(4000, 0), 200 times
  gcall        M2: native loop calling f(i), f calls g (callee of a callee)
  nest         M2: native loop calling outer(i), which nests inc/dbl calls
               inside noinline4's argument list
  sum_to       M3: function with an inner `cycle while` loop in its native
               body, called 100000 times from a bytecode loop
  listcap      M4: function with a list parameter (`cycle each i, x` over it)
               and a captured scalar in its native body, called 20000 times

Note: the C and Rust programs are pure computations, so the optimisers may
evaluate / inline a whole benchmark at compile time; their times are then
essentially process start-up (~0.5–1 ms), i.e. a lower bound.  BloomX
times include process start, the loop entry and (once) the call-graph build.

Engines are interleaved: every rep runs every engine once, rotating the order
each rep, so host-speed drift over a session hits all engines equally.  The
median, min-max range and CV (stdev / mean) of the reps are printed; on a
shared host even a pure C loop of ~40 ms varies by ~5-10% CV between runs, so
differences below that are noise, not code changes.

Usage:
    python3 benchmarks/funcbench/run.py
    python3 benchmarks/funcbench/run.py --reps 15 --vm-bin /path/to/bloomx-vmonly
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
BENCHES = [
    ("helper_call", "M1 leaf helper behind a try/catch loop (OP_CALL hook)"),
    ("fib",         "M2 fib(32) direct recursion"),
    ("evenodd",     "M2 mutual recursion ev/od, 2000 x 60"),
    ("sum",         "M2 recursion sum(4000, 0), 200 times"),
    ("gcall",       "M2 native loop calling f(i), f calls g, n=400000"),
    ("nest",        "M2 native loop calling outer(i) (nested args), n=200000"),
    ("sum_to",      "M3 sum_to(1000) with an inner native loop, 100000 calls"),
    ("listcap",     "M4 list parameter + captured scalar, 20000 calls"),
]


def rustc_bin():
    r = shutil.which("rustc")
    if r:
        return r
    cand = os.path.expanduser("~/.cargo/bin/rustc")
    return cand if os.path.isfile(cand) and os.access(cand, os.X_OK) else None


def build(tmp, rustc):
    out = {}
    for name, _ in BENCHES:
        cbin = os.path.join(tmp, name + "_c")
        subprocess.run(["gcc", "-O2", "-std=c99", "-o", cbin,
                        os.path.join(HERE, "c", name + ".c")], check=True)
        out.setdefault("C -O2", {})[name] = [cbin]
    rc = rustc or rustc_bin()
    if rc:
        for name, _ in BENCHES:
            rbin = os.path.join(tmp, name + "_rs")
            subprocess.run([rc, "-O", "-o", rbin,
                            os.path.join(HERE, "rs", name + ".rs")], check=True)
            out.setdefault("Rust -O", {})[name] = [rbin]
    else:
        print("rustc not found: Rust column skipped", file=sys.stderr)
    return out


def run_once(cmd, timeout=300):
    t = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    dt = time.perf_counter() - t
    if r.returncode != 0:
        raise RuntimeError("%s failed: %s" % (cmd[0], r.stderr.strip()[:200]))
    return dt, r.stdout.strip()


def same_output(a, b):
    if a == b:
        return True
    try:
        return float(a) == float(b)
    except ValueError:
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reps", type=int, default=9)
    ap.add_argument("--bx-bin", default=os.path.join(ROOT, "bloomx"))
    ap.add_argument("--vm-bin", default="",
                    help="a BloomX build with -DBLOOMX_JIT_FASTPATH=0 "
                         "(optional; pure bytecode VM column)")
    ap.add_argument("--rustc", default="",
                    help="path to rustc (default: PATH or ~/.cargo/bin)")
    ap.add_argument("--only", default="",
                    help="comma-separated benchmark names to run (default: all)")
    args = ap.parse_args()
    only = set(x for x in args.only.split(",") if x)

    engines = []
    if args.bx_bin and os.access(args.bx_bin, os.X_OK):
        engines.append(("BloomX JIT", os.path.abspath(args.bx_bin)))
    if args.vm_bin and os.access(args.vm_bin, os.X_OK):
        engines.append(("BloomX VM-only", os.path.abspath(args.vm_bin)))
    tmp = tempfile.mkdtemp(prefix="bx_funcbench_")
    try:
        for ename, table in build(tmp, args.rustc).items():
            engines.append((ename, table))
        if len(engines) < 2:
            print("need bloomx (built in the repo) and gcc/rustc", file=sys.stderr)
            return 2

        print("JIT item 9c function-body benchmarks (median of %d interleaved "
              "runs, ms, whole process)" % args.reps)
        print("engines: " + ", ".join(e[0] for e in engines))
        print()
        names = [e[0] for e in engines]
        print("%-12s " % "benchmark" + "".join("%15s" % n for n in names) +
              "  output")
        print("-" * (13 + 15 * len(names) + 18))
        ok_all = True
        for name, desc in BENCHES:
            if only and name not in only:
                continue
            print("# %s  (%s)" % (name, desc))
            cmds = {}
            for ename, e in engines:
                if isinstance(e, dict):
                    cmds[ename] = e[name]
                else:
                    cmds[ename] = [e, os.path.join(HERE, "bx", name + ".bx")]
            for ename in names:
                run_once(cmds[ename])                       # warmup
            ts = {ename: [] for ename in names}
            outs = {}
            for rep in range(args.reps):
                # rotate the engine order every rep so drifting host speed and
                # cache/order effects hit all engines equally
                k = rep % len(names)
                for ename in names[k:] + names[:k]:
                    dt, out = run_once(cmds[ename])
                    ts[ename].append(dt * 1000.0)
                    if ename not in outs:
                        outs[ename] = out
                    elif out != outs[ename]:
                        ok_all = False
                        print("  OUTPUT UNSTABLE: %s rep %d: %s vs %s"
                              % (ename, rep + 1, outs[ename], out))
            stats = {}
            for ename in names:
                v = ts[ename]
                med = statistics.median(v)
                sd = statistics.pstdev(v) if len(v) > 1 else 0.0
                mean = statistics.mean(v)
                stats[ename] = (med, min(v), max(v),
                                (sd / mean * 100.0) if mean else 0.0)
            ref = outs[names[0]]
            for ename in names[1:]:
                if not same_output(ref, outs[ename]):
                    ok_all = False
                    print("  OUTPUT MISMATCH: %s %s vs %s %s"
                          % (names[0], ref, ename, outs[ename]))
            print("%-12s " % name +
                  "".join("%15.2f" % stats[ename][0] for ename in names) +
                  "  " + ref)
            print("  range, CV: " + " | ".join(
                "%s %.2f-%.2f (%.1f%%)"
                % (ename, stats[ename][1], stats[ename][2], stats[ename][3])
                for ename in names))
            print()
        print("C and Rust are compiled with gcc -O2 / rustc -O; the pure "
              "programs may be folded at compile time, so their figures are "
              "effectively a process-start lower bound.")
        print("Range is min-max of the reps, CV is stdev/mean.  On a shared "
              "host long CPU-bound runs vary by ~5-10% CV even in pure C; "
              "re-run with --reps 15 or more before trusting small deltas.")
        return 0 if ok_all else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
