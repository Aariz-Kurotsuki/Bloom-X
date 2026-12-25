#!/usr/bin/env bash
# tools/bench_all.sh — run every BloomX benchmark suite in one pass.
#
# Usage: bash tools/bench_all.sh [suite ...]
# Suites (default: all): core cross kernels funcbench jitloops jitdiverse
#                        bxcache ffi gate2 gfx net
#
# Each suite prints its own comparison table.  Suites that need an optional
# tool/librar (SDL shim, Bun, Go, Perl, ...) skip the missing engines or the
# whole suite with a note.  Exit status is non-zero if any suite failed.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
export BLOOMX_BIN="$BIN"
cd "$ROOT" || exit 1

SUITES="${*:-core cross kernels funcbench jitloops jitdiverse bxcache ffi gate2 gfx net}"
overall=0

run_suite() {
    local name="$1"; shift
    echo
    echo "======================================================================"
    echo "=== suite: $name"
    echo "======================================================================"
    "$@"
    local rc=$?
    echo "--- suite $name rc=$rc"
    [ "$rc" -ne 0 ] && overall=1
    return 0
}

for s in $SUITES; do
    case "$s" in
        core)
            run_suite core "$BIN" examples/04-bench/bench_all.bx ;;
        cross)
            run_suite cross python3 benchmarks/run.py ;;
        kernels)
            run_suite kernels python3 benchmarks/items.py ;;
        funcbench)
            run_suite funcbench python3 benchmarks/funcbench/run.py ;;
        jitloops)
            run_suite jitloops python3 benchmarks/jit_loops/run.py ;;
        jitdiverse)
            run_suite jitdiverse python3 benchmarks/jit_diverse/run.py ;;
        bxcache)
            run_suite bxcache python3 benchmarks/bxcache/run.py --bin "$BIN" ;;
        ffi)
            run_suite ffi bash tools/ffibench/run.sh "${ITER:-2000000}" "${REPS:-3}" ;;
        gate2)
            run_suite gate2 bash tools/gate2bench/run.sh ;;
        gfx)
            if [ -f "$ROOT/shim/libbxgfx.so" ]; then
                run_suite gfx bash tools/gfxbench/run.sh "${REPS:-3}"
            else
                echo
                echo "=== suite: gfx — skipped (shim/libbxgfx.so not built; run: make shim)"
            fi ;;
        net)
            if [ -f "$ROOT/tools/netbench/run.sh" ]; then
                run_suite net bash tools/netbench/run.sh "${BYTES:-33554432}" "${ROUNDS:-2000}"
            fi ;;
        *)
            echo "unknown suite: $s" >&2
            overall=1 ;;
    esac
done

echo
if [ "$overall" -eq 0 ]; then
    echo "All requested benchmark suites completed."
else
    echo "One or more benchmark suites failed (see rc lines above)." >&2
fi
exit "$overall"
