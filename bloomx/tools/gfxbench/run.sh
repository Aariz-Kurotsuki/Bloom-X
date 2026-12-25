#!/usr/bin/env bash
# tools/gfxbench/run.sh — graphics shim benchmark: BloomX FFI vs C direct vs
# Python ctypes vs Bun bun:ffi, all calling the same shim/libbxgfx.so functions.
#
# Usage: bash tools/gfxbench/run.sh [reps]
#   reps default 3 (best run kept)
# Workloads: fill_rect, pixel, present, get_pixel
# Uses SDL_VIDEODRIVER=dummy so timings are deterministic and headless.
# Checksums must match across every driver that ran.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
SHIM="${BXGFX_LIB:-$ROOT/shim/libbxgfx.so}"
REPS="${1:-3}"
export SDL_VIDEODRIVER=dummy

if [ ! -f "$SHIM" ]; then
    echo "graphics shim not built at $SHIM — run: make -C shim" >&2
    exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_gfxbench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

if command -v gcc >/dev/null 2>&1; then
    gcc -O2 -o "$WORK/bench_gfx_c" "$HERE/bench_gfx_c.c" \
        -L"$(dirname "$SHIM")" -lbxgfx -Wl,-rpath,"$(dirname "$SHIM")" 2>/dev/null \
        || rm -f "$WORK/bench_gfx_c"
fi

run_driver() { # lang workload n -> prints "<label> <wl> <n> <sec> <checksum>"
    case "$1" in
        bloomx) (cd "$ROOT" && "$BIN" "$HERE/bench_gfx.bx" "$2" "$3") ;;
        c)      "$WORK/bench_gfx_c" "$2" "$3" ;;
        python) python3 "$HERE/bench_gfx.py" "$SHIM" "$2" "$3" ;;
        bun)    bun "$HERE/bench_gfx.js" "$SHIM" "$2" "$3" ;;
    esac
}

N_fill=200000
N_pixel=200000
N_present=500
N_get=200000

echo "Graphics shim benchmark (SDL dummy driver), best of $REPS"
printf "%-11s %14s %12s %14s %14s   %s\n" "workload" "bloomx_ns/op" "c_ns/op" "python_ns/op" "bun_ns/op" "parity"
printf "%-11s %14s %12s %14s %14s   %s\n" "-----------" "-------------" "--------" "-------------" "----------" "------"

for spec in "fill_rect $N_fill" "pixel $N_pixel" "present $N_present" "get_pixel $N_get"; do
    wl="${spec% *}"; n="${spec#* }"
    declare -A best_ns best_cs
    langs=""
    for lang in bloomx c python bun; do
        [ "$lang" = "bloomx" ] && [ ! -x "$BIN" ] && continue
        [ "$lang" = "c" ] && [ ! -x "$WORK/bench_gfx_c" ] && continue
        [ "$lang" = "python" ] && ! command -v python3 >/dev/null 2>&1 && continue
        [ "$lang" = "bun" ] && ! command -v bun >/dev/null 2>&1 && continue
        ok=0
        for _ in $(seq 1 "$REPS"); do
            line="$(run_driver "$lang" "$wl" "$n" 2>/dev/null | tail -1)"
            [ -z "$line" ] && continue
            sec="$(echo "$line" | awk '{print $4}')"
            cs="$(echo "$line" | awk '{print $5}')"
            ns="$(awk -v s="$sec" -v c="$n" 'BEGIN{ if (c > 0) printf "%d", (s*1e9/c+0.5); else print 0 }')"
            if [ "$ok" -eq 0 ] || [ "$ns" -lt "${best_ns[$lang]}" ]; then
                best_ns[$lang]="$ns"
                best_cs[$lang]="$cs"
                ok=1
            fi
        done
        [ "$ok" -eq 1 ] && langs="$langs $lang"
    done
    parity=""
    ref=""
    status=0
    for lang in $langs; do
        if [ -z "$ref" ]; then ref="${best_cs[$lang]}"; else
            [ "${best_cs[$lang]}" = "$ref" ] || status=1
        fi
        parity="$parity $lang:${best_cs[$lang]}"
    done
    p_ok="ok"
    [ "$status" -ne 0 ] && p_ok="MISMATCH"
    printf "%-11s %14s %12s %14s %14s   %s\n" "$wl" \
        "${best_ns[bloomx]:-n/a}" "${best_ns[c]:-n/a}" "${best_ns[python]:-n/a}" \
        "${best_ns[bun]:-n/a}" "$p_ok"
    if [ "$status" -ne 0 ]; then
        echo "  checksum mismatch:$parity" >&2
        exit 1
    fi
done

echo "Checksums agree across all drivers on every workload."
echo "Note: bloomx hot-loop calls with plain handle arguments run in the native"
echo "JIT; out/consumes/str+handle calls stay in the VM; c links the shim directly (lower bound)."
