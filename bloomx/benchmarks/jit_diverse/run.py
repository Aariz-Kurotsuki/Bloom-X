#!/usr/bin/env python3
"""
run.py — run the "diverse instructions" program against two BloomX binaries
(or one binary with the JIT enabled and disabled) and compare wall time and
peak RSS.

Each compiled site in the generated program executes only a few iterations,
so this measures per-site JIT setup cost and memory rather than hot-loop
speed.  Checksums must match across all runs.

Usage:
    python3 run.py --a /path/to/before/bloomx --b /path/to/after/bloomx
    python3 run.py --a ./bloomx --b ./bloomx --b-vm       # same binary, JIT off for B
"""
import argparse
import os
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen as genmod  # noqa: E402


def run_measured(cmd, env):
    """Run cmd, return (wall_seconds, max_rss_kb, stdout)."""
    t0 = time.perf_counter()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         env=env)
    out = p.stdout.read()
    err = p.stderr.read()
    _, status, ru = os.wait4(p.pid, 0)
    dt = time.perf_counter() - t0
    p.stdout.close()
    p.stderr.close()
    if status != 0:
        raise RuntimeError("%s failed (status %d): %s" %
                           (cmd[0], status, err.decode()[:300]))
    return dt, ru.ru_maxrss, out.decode().strip()


def bench(name, cmd, env, reps):
    times, rss = [], []
    checksum = None
    for _ in range(reps):
        dt, r, out = run_measured(cmd, env)
        times.append(dt)
        rss.append(r)
        if checksum is None:
            checksum = out
        elif checksum != out:
            raise RuntimeError("%s: checksum mismatch %r vs %r" %
                               (name, checksum, out))
    return statistics.median(times), statistics.median(rss), checksum


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--a", required=True, help="binary A (e.g. before B)")
    ap.add_argument("--b", required=True, help="binary B (e.g. after B)")
    ap.add_argument("--reps", type=int, default=9)
    ap.add_argument("--loops", type=int, default=240)
    ap.add_argument("--exprs", type=int, default=120)
    ap.add_argument("--iters", type=int, default=3)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--b-vm", action="store_true",
                    help="run B with BLOOMX_JIT_FASTPATH=0")
    ap.add_argument("--a-vm", action="store_true",
                    help="run A with BLOOMX_JIT_FASTPATH=0")
    ap.add_argument("--save", help="write the generated program here")
    args = ap.parse_args()

    src = genmod.gen(args.loops, args.exprs, args.iters, args.seed)
    fd, path = tempfile.mkstemp(suffix=".bx", prefix="bx_diverse_")
    with os.fdopen(fd, "w") as f:
        f.write(src)
    if args.save:
        with open(args.save, "w") as f:
            f.write(src)

    base_env = dict(os.environ)
    env_a = dict(base_env)
    env_b = dict(base_env)
    env_a.pop("BLOOMX_JIT_FASTPATH", None)
    env_b.pop("BLOOMX_JIT_FASTPATH", None)
    if args.a_vm:
        env_a["BLOOMX_JIT_FASTPATH"] = "0"
    if args.b_vm:
        env_b["BLOOMX_JIT_FASTPATH"] = "0"

    try:
        ta, ra, ca = bench("A", [args.a, path], env_a, args.reps)
        tb, rb, cb = bench("B", [args.b, path], env_b, args.reps)
        # warm-up excluded from stats is unnecessary here: JIT compiles at
        # first loop entry inside each process, and every rep is a fresh
        # process, so each rep includes the full site-build/codegen cost.

        # Reference VM run (JIT off) in the B binary, for context.
        env_ref = dict(base_env)
        env_ref["BLOOMX_JIT_FASTPATH"] = "0"
        tref, rref, cref = bench("VM", [args.b, path], env_ref, min(args.reps, 5))
    finally:
        os.unlink(path)

    if not (ca == cb == cref):
        print("CHECKSUM MISMATCH: A=%r B=%r VM=%r" % (ca, cb, cref))
        return 1

    print("program: %d loops x %d iters, %d expression sites, %d statements"
          % (args.loops, args.iters, args.exprs, src.count("\n")))
    print("checksum: %s (identical in all runs)" % ca)
    print()
    print("%-22s %12s %12s %10s" % ("", "median s", "peak RSS", "vs A"))
    print("%-22s %12.4f %9d KB %10s" % ("A (before)", ta, ra, "-"))
    print("%-22s %12.4f %9d KB %9.2fx" % ("B (after)", tb, rb, ta / tb))
    print("%-22s %12.4f %9d KB %9.2fx" % ("VM (JIT off, B)", tref, rref,
                                          ta / tref))
    return 0


if __name__ == "__main__":
    sys.exit(main())
