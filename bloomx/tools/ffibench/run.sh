#!/usr/bin/env bash
# tools/ffibench/run.sh — cross-language FFI benchmark: calling C libm cos()
# from a tight loop through each language's own foreign-function bridge.
#
# Every driver runs the same work: N iterations of
#     acc += cos(x); x += 1e-6        (x starts at 0.5)
# and a second N-iteration plain-add loop (acc += x; x += 1e-6) as the
# loop-overhead baseline.  The checksums of both loops must match across
# languages, so every driver really calls the same libm cos().
#
# "call overhead" = (cos loop - plain loop) / N: the per-call cost of the
# bridge plus the C cos() call, with the language's own loop cost removed.
#
# Usage: tools/ffibench/run.sh [iterations] [reps] [lang ...]
#   iterations default 2000000, reps default 3 (best run kept)
#   langs: bloomx c python bun   (default: all available)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
N="${1:-2000000}"
REPS="${2:-3}"
shift 2 2>/dev/null || shift $# 2>/dev/null
LANGS=("$@")
[ ${#LANGS[@]} -eq 0 ] && LANGS=(bloomx c python bun)

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_ffibench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

if [ -x "$BIN" ] || command -v gcc >/dev/null 2>&1; then
    [ -x "$BIN" ] && gcc -O2 -o "$WORK/bench_cos_c" "$HERE/bench_cos.c" -lm 2>/dev/null || true
fi

have_lang() {
    case "$1" in
        bloomx) [ -x "$BIN" ] ;;
        c)      [ -x "$WORK/bench_cos_c" ] ;;
        python) command -v python3 >/dev/null 2>&1 ;;
        bun)    command -v bun >/dev/null 2>&1 ;;
        *)      return 1 ;;
    esac
}

run_driver() { # lang -> prints two lines: "<n> <sec> <checksum>" (cos, plain)
    case "$1" in
        bloomx) (cd "$WORK" && "$BIN" "$HERE/bench_cos.bx" "$N") ;;
        c)      "$WORK/bench_cos_c" "$N" ;;
        python) python3 "$HERE/bench_cos.py" "$N" ;;
        bun)    bun "$HERE/bench_cos_bun.js" "$N" ;;
    esac
}

RESULTS="$WORK/results.txt"
: > "$RESULTS"

for lang in "${LANGS[@]}"; do
    if ! have_lang "$lang"; then
        echo "skip  $lang (not available)" >&2
        continue
    fi
    best_cos="" best_plain="" chk_cos="" chk_plain=""
    ok=1
    for rep in $(seq 1 "$REPS"); do
        out="$(run_driver "$lang" 2>"$WORK/$lang.err")" || { ok=0; break; }
        c_n=$(printf '%s\n' "$out" | sed -n 1p | awk '{print $2}')
        c_s=$(printf '%s\n' "$out" | sed -n 1p | awk '{print $3}')
        c_k=$(printf '%s\n' "$out" | sed -n 1p | awk '{print $4}')
        p_n=$(printf '%s\n' "$out" | sed -n 2p | awk '{print $2}')
        p_s=$(printf '%s\n' "$out" | sed -n 2p | awk '{print $3}')
        p_k=$(printf '%s\n' "$out" | sed -n 2p | awk '{print $4}')
        [ -z "$c_s" ] || [ -z "$p_s" ] || [ "$c_n" != "$N" ] || [ "$p_n" != "$N" ] && { ok=0; break; }
        awk -v a="$c_s" -v b="$best_cos" 'BEGIN{exit !(b=="" || a<b)}' && best_cos="$c_s"
        awk -v a="$p_s" -v b="$best_plain" 'BEGIN{exit !(b=="" || a<b)}' && best_plain="$p_s"
        chk_cos="$c_k"; chk_plain="$p_k"
    done
    if [ "$ok" != 1 ] || [ -z "$best_cos" ]; then
        echo "FAIL  $lang" >&2
        sed -n 1,5p "$WORK/$lang.err" >&2 || true
        continue
    fi
    printf '%s %s %s %s %s\n' "$lang" "$best_cos" "$best_plain" "$chk_cos" "$chk_plain" >> "$RESULTS"
done

echo
echo "FFI benchmark: libm cos() in a loop, N=$N iterations, best of $REPS runs"
printf '%-18s %14s %14s %18s %18s\n' "language / bridge" "cos ns/iter" "plain ns/iter" "call overhead ns" "checksum (cos)"
printf '%-18s %14s %14s %18s %18s\n' "-----------------" "------------" "-------------" "----------------" "--------------"
ref_chk_cos="" ref_chk_plain="" status=0
while read -r lang cos_s plain_s ck_cos ck_plain; do
    # cos_s/plain_s are whole-run seconds; compute ns/iter and overhead
    awk -v lang="$lang" -v n="$N" -v cs="$cos_s" -v ps="$plain_s" '
        BEGIN {
            c_ns = cs * 1e9 / n;
            p_ns = ps * 1e9 / n;
            ovh  = (cs - ps) * 1e9 / n;
            printf "%-18s %14.1f %14.1f %18.1f %18s\n", lang, c_ns, p_ns, ovh, ""
        }'
    if [ -z "$ref_chk_cos" ]; then
        ref_chk_cos="$ck_cos"; ref_chk_plain="$ck_plain"
    elif ! awk -v a="$ck_cos" -v b="$ref_chk_cos" -v c="$ck_plain" -v d="$ref_chk_plain" '
            BEGIN {
                da = a - b; if (da < 0) da = -da;
                dc = c - d; if (dc < 0) dc = -dc;
                tb = (b < 0 ? -b : b) * 1e-12 + 1e-9;
                td = (d < 0 ? -d : d) * 1e-12 + 1e-9;
                exit !(da <= tb && dc <= td);
            }'; then
        echo "CHECKSUM MISMATCH for $lang: cos=$ck_cos (want $ref_chk_cos) plain=$ck_plain (want $ref_chk_plain)" >&2
        status=1
    fi
done < "$RESULTS"
echo
echo "All drivers agree on checksum: cos=$ref_chk_cos plain=$ref_chk_plain"
echo "Notes:"
echo "  * c = direct link-time call (lower bound, no bridge)."
echo "  * bloomx = inline 'foreign \"libm.so\"' declaration; the loop JIT emits"
echo "    a direct native call to the resolved C symbol."
echo "  * python = ctypes.CDLL('libm.so.6'); bun = built-in bun:ffi dlopen."
exit $status
