#!/usr/bin/env bash
# tools/jithandlebench/run.sh — Gate 3a handle-argument JIT micro-benchmark.
#
# Measures a tight loop in a natively compiled function calling a foreign
# function with a `handle` argument (the bx_jit_ffi_handle_arg path), next to
# the same loop calling an i32 foreign function and a no-call baseline loop.
# Each workload runs in its own process; the in-script timer wraps only the
# loop.  Every rep must show loop JIT compilation (entries=1 native=1
# compiled=1 fallback=0) and the exact expected checksum, otherwise the
# runner exits non-zero.
#
# Usage: tools/jithandlebench/run.sh [iterations] [reps]
# Env:   BLOOMX_BIN (default <repo>/bloomx)
#        BLOOMX_VM_BIN (optional -DBLOOMX_JIT_FASTPATH=0 binary, printed as a
#                       VM-path reference lane)
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
N="${1:-${BENCH_N:-5000000}}"
REPS="${2:-${REPS:-5}}"
VM_BIN="${BLOOMX_VM_BIN:-}"

[ -x "$BIN" ] || { echo "bloomx binary not found at $BIN (run make first)" >&2; exit 1; }
WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_jithandlebench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

gcc -shared -fPIC -O2 -o "$WORK/handlebenchlib.so" "$HERE/handlebenchlib.c" || exit 1
cp "$HERE/bench_handle.bx" "$WORK/"

python3 - "$BIN" "$VM_BIN" "$WORK" "$N" "$REPS" <<'PY'
import os, re, subprocess, sys

BIN, VM_BIN, WORK, N, REPS = sys.argv[1:6]
N = int(N); REPS = int(REPS)
MOD = 1000000007
WORKLOADS = ["handle", "i32", "plain"]
# Expected checksums (iterative mod is identical to the closed form mod MOD):
#   handle: acc += 105 (use_handle returns 5 + 100)
#   i32:    acc += i + 1
#   plain:  acc += i
def expected(wl):
    if wl == "handle":
        return (105 * N) % MOD
    if wl == "i32":
        return (N * (N + 1) // 2) % MOD
    return (N * (N - 1) // 2) % MOD

STATS_RE = re.compile(r"loop-jit: entries=(\d+) native=(\d+) errors=(\d+) "
                      r"fallback=(\d+) compiled=(\d+)")

def run_one(bin_path, wl, need_jit):
    env = dict(os.environ, BLOOMX_NO_CACHE="1")
    if need_jit:
        env["BLOOMX_JIT_LOOP_STATS"] = "1"
    best = None
    stats = None
    for _ in range(REPS):
        p = subprocess.run([bin_path, "bench_handle.bx", wl, str(N)], cwd=WORK,
                           env=env, capture_output=True, text=True, timeout=300)
        if p.returncode != 0:
            raise RuntimeError("workload %s failed (rc=%d)\n%s\n%s" %
                               (wl, p.returncode, p.stdout, p.stderr))
        line = p.stdout.strip().splitlines()[-1].split()
        if len(line) != 5 or line[0] != "bloomx" or line[1] != wl or int(line[2]) != N:
            raise RuntimeError("unexpected output for %s: %r" % (wl, p.stdout))
        sec = float(line[3]); chk = int(line[4])
        if chk != expected(wl):
            raise RuntimeError("checksum mismatch for %s: got %d expected %d" %
                               (wl, chk, expected(wl)))
        if need_jit:
            m = STATS_RE.search(p.stderr)
            if not m:
                raise RuntimeError("no loop-jit stats line for %s:\n%s" % (wl, p.stderr))
            entries, native, errors, fallback, compiled = (int(x) for x in m.groups())
            stats = (entries, native, errors, fallback, compiled)
            if not (entries == 1 and native == 1 and compiled == 1 and
                    errors == 0 and fallback == 0):
                raise RuntimeError(
                    "%s did not run on the native loop JIT: entries=%d native=%d "
                    "errors=%d fallback=%d compiled=%d\n%s" %
                    ((wl,) + stats + (p.stderr,)))
        if best is None or sec < best:
            best = sec
    return best, stats

failed = False
try:
    lane = {}
    for wl in WORKLOADS:
        sec, stats = run_one(BIN, wl, True)
        lane[wl] = sec
except RuntimeError as e:
    print("FAIL  %s" % e, file=sys.stderr)
    sys.exit(1)

vm = None
if VM_BIN and os.access(VM_BIN, os.X_OK):
    vm = {}
    for wl in WORKLOADS:
        try:
            vm[wl], _ = run_one(VM_BIN, wl, False)
        except RuntimeError as e:
            print("FAIL  VM lane: %s" % e, file=sys.stderr)
            sys.exit(1)

print()
print("Handle-argument JIT micro-benchmark: N=%d iterations, best of %d runs" % (N, REPS))
print("Shared 2-core box: timings drift run to run; read the deltas, not the last digit.")
print()
hdr = "%-8s %10s %9s %12s %8s" % ("workload", "ns/iter", "checksum", "loop-jit", "runs")
print(hdr)
print("-" * len(hdr))
for wl in WORKLOADS:
    ns = lane[wl] / N * 1e9
    print("%-8s %10.2f %9d %12s %8d" % (wl, ns, expected(wl), "native", REPS))
if vm is not None:
    print()
    print("%-8s %10s %9s %12s %8s" % ("workload", "ns/iter", "checksum", "loop-jit", "runs"))
    print("%-8s %10s %9s %12s %8s" % ("(VM ref)", "ns/iter", "checksum", "path", "runs"))
    print("-" * len(hdr))
    for wl in WORKLOADS:
        ns = vm[wl] / N * 1e9
        print("%-8s %10.2f %9d %12s %8d" % (wl, ns, expected(wl), "vm", REPS))

def nsi(d): return d / N * 1e9
print()
print("handle - i32   (per-call handle-argument cost, JIT): %+6.2f ns" %
      (nsi(lane["handle"] - lane["i32"])))
print("i32 - plain    (per-call non-handle FFI cost, JIT): %+6.2f ns" %
      (nsi(lane["i32"] - lane["plain"])))
if vm is not None:
    print("VM handle      (per-call handle-argument cost, VM): %+6.2f ns" %
          (nsi(vm["handle"] - vm["i32"])))
    print("JIT handle loop vs VM handle loop: %+6.2f ns/iter" %
          (nsi(lane["handle"] - vm["handle"])))
PY
