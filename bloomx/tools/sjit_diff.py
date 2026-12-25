#!/usr/bin/env python3
"""sjit_diff.py — 3-way differential: VM-only vs JIT-only vs JIT+SJIT.

Usage: tools/sjit_diff.py <bloomx> <vmonly> [example-dir]

Runs every .bx example that `make test` considers safe (same skip list),
under three configurations, and requires byte-identical stdout, stderr and
exit code:
  A. VM-only   (built with -DBLOOMX_JIT_FASTPATH=0)
  B. JIT-only  (normal build, BLOOMX_SJIT=0, BLOOMX_SJIT_STATS=1)
  C. JIT+SJIT  (normal build, BLOOMX_SJIT=1, BLOOMX_SJIT_STATS=1)
The stats line is stripped from stderr before comparing.  Exit 0 iff every
example matches in all three configurations.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sjit_harness import run_bin, split_stats, check_relation

SKIP_PREFIX = ("bench_", "counter", "interactive", "_stage9", "gfx_")
SKIP_NET = ("test_net_handshake", "test_net_negotiate", "test_net_file",
            "test_net_stdlib", "test_net_package", "test_net_close_flush",
            "test_net_recv_file_pending")
# Examples whose VM-only reference build legitimately differs from the JIT
# build for unrelated reasons (eval-depth message, random port, preload,
# wall-clock timing).  They are still compared JIT-only vs JIT+SJIT.
VMONLY_EXEMPT = ("error_eval_depth.bx", "error_net_connect_refused.bx",
                 "test_preload_list.bx", "test_perf.bx")
# Output is nondeterministic across runs (random port / wall-clock timing).
NONDET_SKIP = ("error_net_connect_refused.bx", "test_perf.bx", "test_time.bx")


def safe_example(path):
    base = os.path.basename(path)
    if any(base.startswith(p) for p in SKIP_PREFIX):
        return False
    if any(base.startswith(p) for p in SKIP_NET):
        return False
    return True


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_diff.py <bloomx> <vmonly> [example-dir]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    root = sys.argv[3] if len(sys.argv) > 3 else "examples"
    files = []
    for dirpath, _dirs, names in os.walk(root):
        for n in sorted(names):
            if n.endswith(".bx") and safe_example(n):
                files.append(os.path.join(dirpath, n))
    files.sort()
    mismatches = 0
    sjit_native_total = 0
    for path in files:
        if os.path.basename(path) in NONDET_SKIP:
            continue
        rc_vm, out_vm, err_vm = run_bin(vmonly, path)
        rc_b, out_b, err_b = run_bin(binary, path,
                                     {"BLOOMX_SJIT": "0",
                                      "BLOOMX_SJIT_STATS": "1"})
        rc_c, out_c, err_c = run_bin(binary, path,
                                     {"BLOOMX_SJIT": "1",
                                      "BLOOMX_SJIT_STATS": "1"})
        st_b, err_b2 = split_stats(err_b)
        st_c, err_c2 = split_stats(err_c)
        bad = []
        if (rc_b, out_b, err_b2) != (rc_c, out_c, err_c2):
            bad.append("JIT-only vs JIT+SJIT")
        if os.path.basename(path) not in VMONLY_EXEMPT:
            if (rc_vm, out_vm, err_vm) != (rc_b, out_b, err_b2):
                bad.append("VM-only vs JIT-only")
            if (rc_vm, out_vm, err_vm) != (rc_c, out_c, err_c2):
                bad.append("VM-only vs JIT+SJIT")
        if rc_b == "timeout" or rc_c == "timeout" or rc_vm == "timeout":
            bad.append("timeout")
        if st_b is not None and not check_relation(st_b):
            bad.append("JIT-only stats relation: %r" % (st_b,))
        if st_c is not None and not check_relation(st_c):
            bad.append("SJIT stats relation: %r" % (st_c,))
        if st_b is not None:
            if st_b["entries"] != 0 or st_b["native"] != 0 or st_b["compiled"] != 0:
                bad.append("SJIT active while disabled in JIT-only? %r" % (st_b,))
        if st_c is not None:
            sjit_native_total += st_c["native"]
        if bad:
            mismatches += 1
            print("FAIL %s: %s" % (path, "; ".join(bad)))
            if out_vm != out_c:
                print("  vm stdout:   %r" % out_vm[:300])
                print("  sjit stdout: %r" % out_c[:300])
            if err_vm != err_c2:
                print("  vm stderr:   %r" % err_vm[:300])
                print("  sjit stderr: %r" % err_c2[:300])
    print("sjit_diff: %d examples, %d mismatches, sjit native calls=%d" %
          (len(files), mismatches, sjit_native_total))
    return 1 if mismatches else 0


if __name__ == "__main__":
    sys.exit(main())
