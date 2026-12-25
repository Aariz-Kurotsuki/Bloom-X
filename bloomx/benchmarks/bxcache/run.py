#!/usr/bin/env python3
"""bxcache/run.py — benchmark the compiled-program cache (.bxc).

Usage: python3 benchmarks/bxcache/run.py [--bin ./bloomx] [--reps 5]

For each generated/selected program, measures median wall time of the whole
process in three modes:
  nocache  ./bloomx --no-cache script.bx       (lex + parse + compile + run)
  miss     ./bloomx script.bx, empty cache dir (lex + parse + save + compile + run)
  hit      ./bloomx script.bx, warm cache dir  (load + validate + compile + run)

Outputs are checked to be identical across modes and the cache hit is verified
via BLOOMX_CACHE_DEBUG=1.  Prints a markdown table.

Workloads:
  funcs_<N>    N generated functions + trivial main (parse-heavy: parser cost
               grows super-linearly with function count; capped near the
               256-name-per-chunk bytecode limit)
  stmts_<N>    N generated `acc = acc + 1` statements (long flat program)
  import_str   main script resonating repeat/pad_left from stdlib/str.bx
               (main + module cached separately)
  hello        tiny script (measures fixed cache overhead)
"""
import argparse
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def make_funcs(n):
    parts = []
    for i in range(n):
        parts.append("func fn%d(x: int) -> int: [ <~ x * %d + %d ]\n"
                     % (i, (i % 7) + 2, i))
    parts.append("write(fn%d(10))\n" % (n - 1))
    return "".join(parts)


def make_stmts(n):
    return "letx acc: 0\n" + "acc = acc + 1\n" * n + "write(acc)\n"


IMPORT_STR = (
    'resonate repeat, pad_left from "stdlib/str.bx"\n'
    'write(pad_left(repeat("x", 3), 5, "."))\n'
)

HELLO = 'write("hi")\n'


def run_once(binp, script, cache_dir, no_cache, cwd):
    env = dict(os.environ)
    env.pop("BLOOMX_NO_CACHE", None)
    env.pop("BLOOMX_CACHE_DEBUG", None)
    env["BLOOMX_CACHE_DIR"] = cache_dir
    args = [binp, "--no-cache", script] if no_cache else [binp, script]
    t0 = time.perf_counter()
    p = subprocess.run(args, env=env, cwd=cwd, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    dt = time.perf_counter() - t0
    if p.returncode != 0:
        raise RuntimeError("run failed (%s): %s" %
                           (" ".join(args), p.stderr.decode("utf-8", "replace")))
    return dt, p.stdout.decode("utf-8", "replace")


def debug_hits(binp, script, cache_dir, cwd):
    env = dict(os.environ)
    env.pop("BLOOMX_NO_CACHE", None)
    env["BLOOMX_CACHE_DIR"] = cache_dir
    env["BLOOMX_CACHE_DEBUG"] = "1"
    p = subprocess.run([binp, script], env=env, cwd=cwd,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    lines = [l for l in p.stderr.decode("utf-8", "replace").splitlines()
             if l.startswith("bxcache:")]
    return lines


def bench(binp, name, src, cwd, reps, warm_marker, args):
    work = tempfile.mkdtemp(prefix="bxc_bench_%s_" % name)
    try:
        script = os.path.join(work, "prog.bx")
        with open(script, "w") as f:
            f.write(src)
        src_size = len(src.encode("utf-8"))

        warm_dir = os.path.join(work, "cache_warm")
        os.makedirs(warm_dir)
        # Prime the warm cache and verify it hits.
        rc_out, out_warm = run_once(binp, script, warm_dir, False, cwd)
        lines = debug_hits(binp, script, warm_dir, cwd)
        hits = sum(1 for l in lines if l.startswith("bxcache: hit"))
        if hits != warm_marker:
            raise RuntimeError("%s: expected %d hits, got %r" %
                               (name, warm_marker, lines))
        cache_files = [os.path.join(warm_dir, f)
                       for f in os.listdir(warm_dir) if f.endswith(".bxc")]
        cache_size = sum(os.path.getsize(f) for f in cache_files)

        # No-cache output (reference).
        _, out_nc = run_once(binp, script, warm_dir, True, cwd)
        if out_nc != out_warm:
            raise RuntimeError("%s: output mismatch nocache vs hit" % name)

        t_nc, t_miss, t_hit = [], [], []
        for _ in range(reps):
            # warm up page cache / CPU a little, then time
            dt, out = run_once(binp, script, warm_dir, True, cwd)
            t_nc.append(dt)
            assert out == out_nc

            miss_dir = os.path.join(work, "cache_miss")
            shutil.rmtree(miss_dir, ignore_errors=True)
            os.makedirs(miss_dir)
            dt, out = run_once(binp, script, miss_dir, False, cwd)
            t_miss.append(dt)
            assert out == out_nc

            dt, out = run_once(binp, script, warm_dir, False, cwd)
            t_hit.append(dt)
            assert out == out_nc
            shutil.rmtree(miss_dir, ignore_errors=True)

        med = lambda xs: statistics.median(xs)
        return {
            "name": name, "lines": src.count("\n"),
            "src_bytes": src_size, "cache_bytes": cache_size,
            "nocache_ms": med(t_nc) * 1000.0,
            "miss_ms": med(t_miss) * 1000.0,
            "hit_ms": med(t_hit) * 1000.0,
        }
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./bloomx")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--func-sizes", default="50,100,150,200,250")
    ap.add_argument("--stmt-sizes", default="2000,5000,10000")
    ap.add_argument("--only", default=None)
    args = ap.parse_args()

    binp = os.path.abspath(args.bin)
    repo = os.path.dirname(os.path.dirname(HERE))  # bloomx/
    if not os.path.exists(os.path.join(repo, "stdlib", "str.bx")):
        repo = os.getcwd()

    workloads = []
    if args.only in (None, "funcs"):
        for n in [int(x) for x in args.func_sizes.split(",") if x]:
            workloads.append(("funcs_%d" % n, make_funcs(n), 1))
    if args.only in (None, "stmts"):
        for n in [int(x) for x in args.stmt_sizes.split(",") if x]:
            workloads.append(("stmts_%d" % n, make_stmts(n), 1))
    if args.only in (None, "import"):
        workloads.append(("import_str", IMPORT_STR, 2))
    if args.only in (None, "hello"):
        workloads.append(("hello", HELLO, 1))

    print("bloomx bxcache benchmark")
    print("binary: %s" % binp)
    print("reps: %d (median wall time of full process)" % args.reps)
    print("host: %s | %s | python %s" %
          (platform.system(), platform.machine(), platform.python_version()))
    print()
    print("| workload | lines | src bytes | cache bytes | no-cache ms | miss ms | hit ms | speedup (no-cache/hit) | saved |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|")
    rows = []
    for name, src, hits in workloads:
        r = bench(binp, name, src, repo, args.reps, hits, args)
        rows.append(r)
        speed = r["nocache_ms"] / r["hit_ms"] if r["hit_ms"] > 0 else 0.0
        saved = r["nocache_ms"] - r["hit_ms"]
        print("| %s | %d | %d | %d | %.2f | %.2f | %.2f | %.2fx | %+.2f ms |" %
              (r["name"], r["lines"], r["src_bytes"], r["cache_bytes"],
               r["nocache_ms"], r["miss_ms"], r["hit_ms"], speed, saved))
    print()
    print("Notes: 'miss' includes serializing and writing the .bxc entry;")
    print("'hit' includes loading/validating the cached AST and re-compiling it")
    print("(the AST cache never bypasses compilation, so JIT runners and")
    print("bytecode are rebuilt identically).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
