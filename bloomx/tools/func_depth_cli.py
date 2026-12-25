#!/usr/bin/env python3
"""
tools/func_depth_cli.py — process-level differential for JIT item 9c
(function-body JIT): recursion depth and function-call programs.

Runs programs from `jit_loop_fuzz` through two real binaries:

    fast     — normal build (function-body JIT active)
    vmonly   — build with -DBLOOMX_JIT_FASTPATH=0 (pure bytecode VM)

and requires identical exit status, stdout and stderr for every program:

  --print-depth <levels> <kind>   recursion at the VM's frame limit
                                  (0 direct self-call, 1 mutual recursion,
                                  2 direct recursion with three extra
                                  bytecode frames on the stack, 3 direct
                                  self-call caught by try/catch)
  --print-func <i> <seed>         leaf function body + call sites
  --print-call <i> <seed>         call-site shapes (declines, errors, ...)
  --print-func-exit <i> <seed>    exit() on one path of a function body
  --print-ncall <i> <seed>        native-call-graph shapes (M2: recursion,
                                  mutual recursion, nested calls, callee errors)
  --print-func-loop <i> <seed>    loops inside function bodies (M3: while,
                                  cycle N, nested loops, break/continue,
                                  switch, early returns, caught loop errors)
  --print-func-loop-exit <i> <seed>  the same with a reachable exit(code)
  --print-m4 <i> <seed>           captured scalars and list parameters (M4:
                                  list indexing, cycle each, float lists,
                                  shared capture snapshots, recursion,
                                  retyped captures, mixed / empty / string
                                  lists, assignment to a captured global)

In M1 recursive bodies declined to the VM, so the depth probes pinned that
the decline path left the VM's frame accounting untouched; from M2 the same
probes exercise the native depth guard (`call stack overflow` message, line,
column and exit code byte-identical to the VM-only build).  Depth kinds:
0 direct, 1 mutual, 2 direct below three bytecode frames, 3 direct caught
by try/catch, 4 a native loop calling the recursive function, 5 the same
caught by try/catch.

Usage:
    func_depth_cli.py <fuzz_bin> <fast_bin> <vmonly_bin> [count] [seed]
"""
import os
import subprocess
import sys


def run(binary, path, timeout=20):
    try:
        r = subprocess.run([binary, path], capture_output=True, timeout=timeout)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return "timeout", b"", b""


def main():
    if len(sys.argv) < 4:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    fuzz_bin, fast_bin, vmonly_bin = sys.argv[1:4]
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 80
    seed = int(sys.argv[5]) if len(sys.argv) > 5 else 1

    tmp = "/tmp/func_depth_cli_%d.bx" % os.getpid()
    fails = 0
    total = 0
    ok = 0
    overflow = 0

    def compare(label, args):
        nonlocal fails, total, ok, overflow
        total += 1
        gen = subprocess.run([fuzz_bin] + args, capture_output=True, timeout=10)
        if gen.returncode != 0 or not gen.stdout:
            print("func_depth_cli: generator failed for %s" % " ".join(args),
                  file=sys.stderr)
            fails += 1
            return
        src = gen.stdout
        with open(tmp, "wb") as f:
            f.write(src)
        rc_a, out_a, err_a = run(fast_bin, tmp)
        rc_b, out_b, err_b = run(vmonly_bin, tmp)
        if b"call stack overflow" in err_b:
            overflow += 1
        if rc_a == rc_b and out_a == out_b and err_a == err_b:
            ok += 1
            return
        fails += 1
        if fails <= 5:
            print("func_depth_cli: MISMATCH %s rc=%s/%s" % (label, rc_a, rc_b))
            if out_a != out_b:
                print("  stdout fast : %r" % out_a[:300])
                print("  stdout vmonly: %r" % out_b[:300])
            if err_a != err_b:
                print("  stderr fast : %r" % err_a[:400])
                print("  stderr vmonly: %r" % err_b[:400])
            print("  program:\n%s" % src.decode("utf-8", "replace"))

    # Recursion depth across the VM's frame limit (FRAMES_MAX = 4096; the
    # top-level script frame counts, so 4094 levels succeed and 4095 overflows).
    for kind in range(6):
        for levels in (0, 1, 2, 100, 4090, 4093, 4094, 4095, 4096, 4097):
            compare("--print-depth %d %d" % (levels, kind),
                    ["--print-depth", str(levels), str(kind)])

    # Leaf function bodies + call sites.
    for i in range(count):
        compare("--print-func %d" % i, ["--print-func", str(i), str(seed)])
    for i in range(max(10, count // 2)):
        compare("--print-call %d" % i, ["--print-call", str(i), str(seed)])
    for i in range(6):
        compare("--print-func-exit %d" % i,
                ["--print-func-exit", str(i), str(seed)])
    for i in range(max(10, count // 2)):
        compare("--print-ncall %d" % i, ["--print-ncall", str(i), str(seed)])
    for i in range(max(10, count // 2)):
        compare("--print-func-loop %d" % i,
                ["--print-func-loop", str(i), str(seed)])
    for i in range(6):
        compare("--print-func-loop-exit %d" % i,
                ["--print-func-loop-exit", str(i), str(seed)])
    for i in range(count):
        compare("--print-m4 %d" % i, ["--print-m4", str(i), str(seed)])

    print("func_depth_cli: %d programs (seed=%d), %d identical, %d overflow "
          "probes hit the VM frame limit, %d mismatches"
          % (total, seed, ok, overflow, fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
