#!/usr/bin/env bash
# tools/stressbench/run.sh — multi-workload stress benchmark.
#
# Usage: tools/stressbench/run.sh [workload ...]
#   workloads: ffi_libm ffi_mixed float_kernel int_kernel calls rec_fib
#              errors list_mem   (default: all)
# Environment:
#   BLOOMX_BIN  path to the bloomx binary (default: ../../bloomx)
#   REPS        best-of count (default 3)
#   STRESS_N    override the iteration count for every workload (optional)
#
# Every driver times only the measured region with its own monotonic clock, so
# process startup is excluded.  C and Bun are skipped when unavailable; the two
# BloomX-only workloads (errors, list_mem) run for bloomx alone.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
REPS="${REPS:-3}"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_stress.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

# Build the helper library, the C baseline and copy drivers into the work dir
# (the foreign paths are relative to the process cwd).
gcc -shared -fPIC -O2 -o "$WORK/stresslib.so" "$HERE/stresslib.c" || exit 1
gcc -O2 -o "$WORK/bench_stress_c" "$HERE/bench_stress.c" "$HERE/stresslib.c" -lm || exit 1
cp "$HERE/bench_stress.bx" "$HERE/bench_stress_bun.js" "$WORK/"

HAVE_BUN=0
command -v bun >/dev/null 2>&1 && HAVE_BUN=1

# Workload -> iteration count (chosen so each measured run takes a fraction of
# a second on a small VM while still doing heavy work).
n_for() {
    if [ -n "${STRESS_N:-}" ]; then echo "$STRESS_N"; return; fi
    case "$1" in
        ffi_libm)     echo 2000000 ;;
        ffi_mixed)    echo 2000000 ;;
        float_kernel) echo 20000000 ;;
        int_kernel)   echo 20000000 ;;
        calls)        echo 5000000 ;;
        rec_fib)      echo 34 ;;
        errors)       echo 1000000 ;;
        list_mem)     echo 300000 ;;
    esac
}

run_one() { # driver workload n -> "<seconds>" on stdout (best of REPS), or empty
    local drv="$1" wl="$2" n="$3" cmd best="" out sec
    case "$drv" in
        bloomx) cmd=("$BIN" "$WORK/bench_stress.bx" "$wl" "$n") ;;
        c)      cmd=("$WORK/bench_stress_c" "$wl" "$n") ;;
        bun)    cmd=(bun "$WORK/bench_stress_bun.js" "$wl" "$n") ;;
    esac
    local i
    for i in $(seq 1 "$REPS"); do
        out="$(cd "$WORK" && "${cmd[@]}" 2>/dev/null | head -1)" || return 1
        # Field 3 is the elapsed seconds for every driver.
        sec="$(printf '%s\n' "$out" | awk '{print $3}')"
        case "$sec" in ''|*[!0-9.eE+-]*) return 1 ;; esac
        if [ -z "$best" ] || awk -v a="$sec" -v b="$best" 'BEGIN{exit !(a<b)}'; then
            best="$sec"
        fi
    done
    printf '%s\n' "$best"
}

check_ok() { # driver workload n -> 0 when the checksum is sane (non-empty line)
    local drv="$1" wl="$2" n="$3" out
    case "$drv" in
        bloomx) out="$(cd "$WORK" && "$BIN" "$WORK/bench_stress.bx" "$wl" "$n" 2>/dev/null | head -1)" ;;
        c)      out="$(cd "$WORK" && "$WORK/bench_stress_c" "$wl" "$n" 2>/dev/null | head -1)" ;;
        bun)    out="$(cd "$WORK" && bun "$WORK/bench_stress_bun.js" "$wl" "$n" 2>/dev/null | head -1)" ;;
    esac
    [ -n "$out" ]
}

LANGS="${*:-ffi_libm ffi_mixed float_kernel int_kernel calls rec_fib errors list_mem}"

echo
echo "Stress benchmark: best of $REPS runs, C and Bun baselines where comparable"
printf '%-14s %12s %11s %11s %11s %12s\n' "workload" "N" "bloomx ns/i" "C ns/i" "Bun ns/i" "bloomx vs C"
printf '%-14s %12s %11s %11s %11s %12s\n' "--------------" "------------" "-----------" "-----------" "-----------" "------------"

for wl in $LANGS; do
    n="$(n_for "$wl")"
    bs="$(run_one bloomx "$wl" "$n")" || { echo "FAIL bloomx $wl"; continue; }
    cs="" ; us=""
    if [ "$wl" != "errors" ] && [ "$wl" != "list_mem" ]; then
        cs="$(run_one c "$wl" "$n")" || cs=""
    fi
    if [ "$HAVE_BUN" = 1 ] && [ "$wl" != "errors" ] && [ "$wl" != "list_mem" ]; then
        us="$(run_one bun "$wl" "$n")" || us=""
    fi
    awk -v wl="$wl" -v n="$n" -v bs="$bs" -v cs="$cs" -v us="$us" '
        function ns(s) { return (s == "") ? "n/a" : sprintf("%.1f", s * 1e9 / n) }
        function ratio(s) {
            if (s == "" || bs == "") return ""
            return sprintf("%.2fx", bs / s)
        }
        BEGIN { printf "%-14s %12s %11s %11s %11s %12s\n", wl, n, ns(bs), ns(cs), ns(us), ratio(cs) }'
done
echo
echo "ns/i = nanoseconds per iteration.  C and Bun are n/a for errors/list_mem."
echo "ffi_mixed calls the same stresslib.so functions in all three drivers."
