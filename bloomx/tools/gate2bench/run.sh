#!/usr/bin/env bash
# tools/gate2bench/run.sh — Gate 2 FFI benchmark + visual report.
#
# Measures every Gate 2 path (str copy-out returns, NULL -> none, pointer into
# a str argument, none returns, ffi.errno(), int/float native JIT reference,
# int64/float edge numbers) against a C direct-call baseline AND the Python
# ctypes and Bun bun:ffi bridges, verifies that checksums agree across
# languages, records whether the JIT ran natively or fell back to the VM for
# each workload, runs the full stress benchmark, and renders a self-contained
# HTML report with SVG charts.
#
# Environment:
#   BLOOMX_BIN   path to the bloomx binary (default: ../../bloomx)
#   G2_N         iterations per Gate 2 workload (default: 500000)
#   REPS         best-of count for Gate 2 workloads (default: 5)
#   STRESS_REPS  best-of count for the stress benchmark (default: 5)
#   SKIP_STRESS  1 to skip the full stress benchmark scan
#   OUT_HTML     report path (default: <repo>/docs/archive/ffi/GATE2_BENCH_REPORT.html)
#   OUT_JSON     raw results (default: <repo>/docs/archive/ffi/gate2_bench_results.json)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
G2_N="${G2_N:-500000}"
REPS="${REPS:-5}"
STRESS_REPS="${STRESS_REPS:-5}"
OUT_HTML="${OUT_HTML:-$ROOT/../docs/archive/ffi/GATE2_BENCH_REPORT.html}"
OUT_JSON="${OUT_JSON:-$ROOT/../docs/archive/ffi/gate2_bench_results.json}"

WORKLOADS="str_arg str_return_static str_return_offset str_return_null none_return errno_set errno_clean native_int3 native_float edge_i64 edge_f64"

[ -x "$BIN" ] || { echo "bloomx binary not found at $BIN (run make first)" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_g2bench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

gcc -shared -fPIC -O2 -o "$WORK/g2lib.so" "$HERE/g2lib.c" || exit 1
gcc -O2 -ffp-contract=off -o "$WORK/bench_g2_c" "$HERE/bench_g2_c.c" "$HERE/g2lib.c" || exit 1
cp "$HERE/bench_g2.bx" "$HERE/bench_g2.py" "$HERE/bench_g2_bun.js" "$WORK/"

HAVE_PY=0; command -v python3 >/dev/null 2>&1 && HAVE_PY=1
HAVE_BUN=0; command -v bun >/dev/null 2>&1 && HAVE_BUN=1

# Best-of-REPS line from one driver for one workload; empty when unavailable.
best_line() { # driver workload
    local drv="$1" wl="$2" best="" bestsec="" line sec i
    for i in $(seq 1 "$REPS"); do
        case "$drv" in
            bloomx) line="$(cd "$WORK" && "$BIN" "$WORK/bench_g2.bx" "$wl" "$G2_N" 2>/dev/null | head -1)" ;;
            c)      line="$(cd "$WORK" && "$WORK/bench_g2_c" "$wl" "$G2_N" 2>/dev/null | head -1)" ;;
            python) line="$(cd "$WORK" && python3 "$WORK/bench_g2.py" "$wl" "$G2_N" 2>/dev/null | head -1)" ;;
            bun)    line="$(cd "$WORK" && bun "$WORK/bench_g2_bun.js" "$wl" "$G2_N" 2>/dev/null | head -1)" ;;
        esac
        [ -n "$line" ] || return 1
        sec="$(printf '%s\n' "$line" | awk '{print $4}')"
        case "$sec" in ''|*[!0-9.eE+-]*) return 1 ;; esac
        if [ -z "$bestsec" ] || awk -v a="$sec" -v b="$bestsec" 'BEGIN{exit !(a<b)}'; then
            bestsec="$sec"
            best="$line"
        fi
    done
    printf '%s\n' "$best"
}

ck_of() { printf '%s\n' "$1" | awk '{for(i=5;i<=NF;i++) printf "%s%s", $i, (i<NF?" ":"")}'; }
sec_of() { printf '%s\n' "$1" | awk '{print $4}'; }
ns_of() { awk -v s="$1" -v n="$2" 'BEGIN{printf "%.2f", s/n*1e9}'; }

# JIT classification for a workload: run once at n=1000 with stats enabled and
# sum loop-jit + func-jit lines.  Prints "<state> entries=.. native=.. fallback=..".
jit_state() { # workload
    local wl="$1" out loop func native fb entries
    out="$(cd "$WORK" && BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 \
           "$BIN" "$WORK/bench_g2.bx" "$wl" 1000 2>&1)"
    loop="$(printf '%s\n' "$out" | grep '^loop-jit:' | tail -1)"
    func="$(printf '%s\n' "$out" | grep '^func-jit:' | tail -1)"
    native="$(printf '%s\n%s\n' "$loop" "$func" | sed -n 's/.* native=\([0-9]*\).*/\1/p' | awk '{s+=$1} END{print s+0}')"
    fb="$(printf '%s\n%s\n' "$loop" "$func" | sed -n 's/.* fallback=\([0-9]*\).*/\1/p' | awk '{s+=$1} END{print s+0}')"
    entries="$(printf '%s\n%s\n' "$loop" "$func" | sed -n 's/.* entries=\([0-9]*\).*/\1/p' | awk '{s+=$1} END{print s+0}')"
    if [ "${native:-0}" -ge 1 ]; then
        printf 'native entries=%s native=%s fallback=%s\n' "$entries" "$native" "$fb"
    else
        printf 'vm entries=%s native=0 fallback=%s\n' "$entries" "$fb"
    fi
}

ROWS="$WORK/rows.tsv"
printf 'workload\tn\tbloomx_ns\tc_ns\tpython_ns\tbun_ns\tbloomx_sec\tc_sec\tpython_sec\tbun_sec\tratio_c\tratio_python\tratio_bun\tjit\tjit_detail\tbloomx_checksum\tc_checksum\tparity_c\tparity_python\tparity_bun\n' > "$ROWS"

echo "Gate 2 FFI benchmark: N=$G2_N, best of $REPS (bloomx vs C / Python ctypes / Bun bun:ffi)"
printf '%-18s %11s %11s %11s %11s %-8s %s\n' workload bloomx_ns C_ns python_ns bun_ns jit parity
MISMATCH=0
for wl in $WORKLOADS; do
    bl="$(best_line bloomx "$wl")" || { echo "bloomx failed for $wl" >&2; exit 1; }
    cl="$(best_line c "$wl")" || { echo "C baseline failed for $wl" >&2; exit 1; }
    pl=""; [ "$HAVE_PY" = 1 ] && pl="$(best_line python "$wl" || true)"
    ul=""; [ "$HAVE_BUN" = 1 ] && ul="$(best_line bun "$wl" || true)"

    bck="$(ck_of "$bl")"; cck="$(ck_of "$cl")"
    pck=""; [ -n "$pl" ] && pck="$(ck_of "$pl")"
    uck=""; [ -n "$ul" ] && uck="$(ck_of "$ul")"

    parity_c=ok; [ "$bck" = "$cck" ] || { parity_c=mismatch; MISMATCH=1; }
    parity_py=na
    if [ -n "$pl" ]; then parity_py=ok; [ "$bck" = "$pck" ] || { parity_py=mismatch; MISMATCH=1; }; fi
    parity_bun=na
    if [ -n "$ul" ]; then parity_bun=ok; [ "$bck" = "$uck" ] || { parity_bun=mismatch; MISMATCH=1; }; fi

    jit="$(jit_state "$wl")"
    jstate="${jit%% *}"; jdetail="${jit#* }"

    csec=""; psec=""; usec=""
    [ -n "$cl" ] && csec="$(sec_of "$cl")"
    [ -n "$pl" ] && psec="$(sec_of "$pl")"
    [ -n "$ul" ] && usec="$(sec_of "$ul")"
    bns="$(ns_of "$(sec_of "$bl")" "$G2_N")"
    cns=""; pns=""; uns=""
    [ -n "$csec" ] && cns="$(ns_of "$csec" "$G2_N")"
    [ -n "$psec" ] && pns="$(ns_of "$psec" "$G2_N")"
    [ -n "$usec" ] && uns="$(ns_of "$usec" "$G2_N")"
    ratio_c="$(awk -v a="$bns" -v b="${cns:-0}" 'BEGIN{printf "%.2f", (b>0?a/b:0)}')"
    ratio_py="$(awk -v a="$bns" -v b="${pns:-0}" 'BEGIN{printf "%.2f", (b>0?a/b:0)}')"
    ratio_bn="$(awk -v a="$bns" -v b="${uns:-0}" 'BEGIN{printf "%.2f", (b>0?a/b:0)}')"

    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
        "$wl" "$G2_N" "$bns" "${cns:-}" "${pns:-}" "${uns:-}" \
        "$(sec_of "$bl")" "${csec:-}" "${psec:-}" "${usec:-}" \
        "$ratio_c" "$ratio_py" "$ratio_bn" "$jstate" "$jdetail" \
        "$bck" "$cck" "$parity_c" "$parity_py" "$parity_bun" >> "$ROWS"
    printf '%-18s %11s %11s %11s %11s %-8s C:%s py:%s bun:%s\n' "$wl" "$bns" \
        "${cns:-n/a}" "${pns:-n/a}" "${uns:-n/a}" "$jstate" "$parity_c" "$parity_py" "$parity_bun"
done

STRESS_FILE="$WORK/stress.txt"
if [ "${SKIP_STRESS:-0}" = "1" ]; then
    : > "$STRESS_FILE"
else
    echo "Running full stress benchmark (best of $STRESS_REPS)..."
    BLOOMX_BIN="$BIN" REPS="$STRESS_REPS" "$ROOT/tools/stressbench/run.sh" > "$STRESS_FILE" 2>&1
fi

CPU="$(lscpu 2>/dev/null | sed -n 's/^Model name:[[:space:]]*//p' | head -1)"
CORES="$(nproc 2>/dev/null || echo '?')"
GCCV="$(gcc --version 2>/dev/null | head -1)"
PYV="$(python3 --version 2>&1 | head -1 || true)"
BUNV="$(bun --version 2>&1 | head -1 || true)"
META="$WORK/meta.txt"
{
    echo "date=$(date -u '+%Y-%m-%d %H:%M UTC')"
    echo "cpu=$CPU"
    echo "cores=$CORES"
    echo "compiler=$GCCV"
    echo "python=$PYV"
    echo "bun=$BUNV"
    echo "n=$G2_N"
    echo "reps=$REPS"
    echo "stress_reps=$STRESS_REPS"
    echo "bin=$BIN"
} > "$META"

mkdir -p "$(dirname "$OUT_HTML")" "$(dirname "$OUT_JSON")"
python3 "$HERE/report.py" --rows "$ROWS" --stress "$STRESS_FILE" --meta "$META" \
    --html "$OUT_HTML" --json "$OUT_JSON" || exit 1

echo "Report: $OUT_HTML"
echo "Data:   $OUT_JSON"
[ "$MISMATCH" = 0 ] || { echo "WARNING: checksum mismatch across languages" >&2; exit 1; }
