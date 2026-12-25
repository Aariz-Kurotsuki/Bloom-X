#!/usr/bin/env python3
"""tools/procbench/bench_proc.py — Python driver for the subprocess benchmark.

Usage: bench_proc.py <iters> <cat_iters> <bigfile> <bigfile_bytes>
Prints: SPAWN <n> <seconds> / ECHO <n> <seconds> / CAT <n> <bytes> <seconds>
"""
import subprocess
import sys
import time


def main():
    if len(sys.argv) != 5:
        print("usage: bench_proc.py <iters> <cat_iters> <bigfile> <bigfile_bytes>", file=sys.stderr)
        return 2
    iters, citers = int(sys.argv[1]), int(sys.argv[2])
    big, want = sys.argv[3], int(sys.argv[4])

    def run(cmd):
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE)

    # Warm-up (not timed).
    if run(["/bin/true"]).returncode != 0:
        return 5
    if run(["/bin/echo", "hello"]).stdout != b"hello\n":
        return 5
    if len(run(["/bin/cat", big]).stdout) != want:
        return 5

    t0 = time.perf_counter()
    for _ in range(iters):
        r = run(["/bin/true"])
        if r.returncode != 0 or r.stdout or r.stderr:
            return 2
    t = time.perf_counter() - t0
    print(f"SPAWN {iters} {t:.6f}", flush=True)

    t0 = time.perf_counter()
    for _ in range(iters):
        r = run(["/bin/echo", "hello"])
        if r.returncode != 0 or r.stdout != b"hello\n" or r.stderr:
            return 3
    t = time.perf_counter() - t0
    print(f"ECHO {iters} {t:.6f}", flush=True)

    t0 = time.perf_counter()
    for _ in range(citers):
        r = run(["/bin/cat", big])
        if r.returncode != 0 or len(r.stdout) != want or r.stderr:
            return 4
    t = time.perf_counter() - t0
    print(f"CAT {citers} {want} {t:.6f}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
