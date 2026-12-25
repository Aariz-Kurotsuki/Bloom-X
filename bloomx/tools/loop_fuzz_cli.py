#!/usr/bin/env python3
"""
tools/loop_fuzz_cli.py — process-level differential check for the B2 loop JIT.

Generates random `cycle while` programs with `./jit_loop_fuzz --print <i>
<seed>` and runs each through two real binaries:

    fast     — normal build (OP_JIT_LOOP / loop JIT active)
    vmonly   — build with -DBLOOMX_JIT_FASTPATH=0 (pure bytecode VM)

For every program the exit status, stdout and stderr must match byte for
byte.  Programs that contain try/catch print caught errors as values; the
rest exercise the uncaught error path (message, source line, exit code).

A second set of programs (JIT loop-body item 5: `exit` in the native loop) is
generated with `--print-exit <i> <seed>`.  Those loops really call exit(),
so they can only be compared at the process level: the same exit-status,
stdout and stderr equality is required.  The same applies to the item 9c
(M3) loop-in-function programs: `--print-func-loop` (no reachable exit) and
`--print-func-loop-exit` (a reachable `exit(code)` inside a function's loop).
The general `--print` stream also carries item 9c (M4) programs with captured
scalars and list parameters (see tools/func_depth_cli.py for --print-m4).
A2 (B3) adds `--print-block`: random top-level if/elif/else programs.
A3 (B7) adds `--print-block-exit`: top-level if blocks containing exit.

Usage:
    loop_fuzz_cli.py <loop_fuzz_bin> <fast_bin> <vmonly_bin> [count] [seed]
"""
import subprocess
import sys


def run(binary, path, timeout=10):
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
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 250
    seed = int(sys.argv[5]) if len(sys.argv) > 5 else 1
    exit_count = max(20, count // 5)

    tmp = "/tmp/loop_fuzz_cli_%d.bx" % __import__("os").getpid()
    fails = 0
    total = 0
    ok = 0
    non_zero = 0
    exit_progs = 0
    exit_codes = 0

    func_loop_count = max(20, count // 8)
    loop_exit_count = max(20, count // 10)
    block_count = max(20, count // 4)
    block_exit_count = max(20, count // 8)
    for flag, n in (("--print", count), ("--print-exit", exit_count),
                    ("--print-func-loop", func_loop_count),
                    ("--print-func-loop-exit", loop_exit_count),
                    ("--print-block", block_count),
                    ("--print-block-exit", block_exit_count)):
        for i in range(n):
            total += 1
            gen = subprocess.run([fuzz_bin, flag, str(i), str(seed)],
                                 capture_output=True, timeout=10)
            if gen.returncode != 0 or not gen.stdout:
                print("loop_fuzz_cli: generator failed at index %d (%s)" %
                      (i, flag), file=sys.stderr)
                fails += 1
                continue
            src = gen.stdout
            with open(tmp, "wb") as f:
                f.write(src)
            rc_a, out_a, err_a = run(fast_bin, tmp)
            rc_b, out_b, err_b = run(vmonly_bin, tmp)
            if rc_b != 0:
                non_zero += 1
            if flag in ("--print-exit", "--print-func-loop-exit",
                        "--print-block-exit"):
                exit_progs += 1
                if isinstance(rc_a, int) and rc_a not in (0, 1):
                    exit_codes += 1
            if rc_a == rc_b and out_a == out_b and err_a == err_b:
                ok += 1
                continue
            fails += 1
            if fails <= 5:
                print("loop_fuzz_cli: MISMATCH idx=%d seed=%d %s rc=%s/%s" %
                      (i, seed, flag, rc_a, rc_b))
                if out_a != out_b:
                    print("  stdout fast : %r" % out_a[:300])
                    print("  stdout vmonly: %r" % out_b[:300])
                if err_a != err_b:
                    print("  stderr fast : %r" % err_a[:400])
                    print("  stderr vmonly: %r" % err_b[:400])
                print("  program:\n%s" % src.decode("utf-8", "replace"))
    print("loop_fuzz_cli: %d programs (seed=%d), %d identical, %d programs "
          "exited non-zero, %d mismatches" % (total, seed, ok, non_zero, fails))
    print("loop_fuzz_cli: exit programs: %d generated, %d exited with a "
          "non-error status (native exit path)" % (exit_progs, exit_codes))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
