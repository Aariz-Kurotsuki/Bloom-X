#!/usr/bin/env bash
# tools/gfxbench/run_aurora.sh — AURORA sky+water frame benchmark across
# languages, all calling the same shim/libbxgfx.so on the same 640x400 window.
#
# Each driver ports the exact build_rows / build_ridge / build_columns /
# draw_sky / draw_water functions from examples/06-ffi/gfx_aurora.bx and
# renders 20 full-detail frames (16,000 fill_rect calls per frame, t = 2.4 +
# 0.016*i) under SDL_VIDEODRIVER=dummy; the final framebuffer checksum must
# agree across every driver that ran.
#
# Usage: bash tools/gfxbench/run_aurora.sh [reps]
#   reps default 3 (best run kept)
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

python3 "$HERE/check_aurora_parity.py" "$ROOT" >/dev/null || {
    echo "AURORA scene copies drifted (run: python3 tools/gfxbench/check_aurora_parity.py)" >&2
    exit 1
}

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_aurorabench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

if command -v gcc >/dev/null 2>&1; then
    gcc -O2 -ffp-contract=off -o "$WORK/bench_aurora_c" "$HERE/bench_aurora.c" \
        -L"$(dirname "$SHIM")" -lbxgfx -Wl,-rpath,"$(dirname "$SHIM")" -lm 2>/dev/null \
        || rm -f "$WORK/bench_aurora_c"
fi

run_driver() { # lang -> prints "<label> aurora 20 <sec> <checksum>"
    case "$1" in
        bloomx) (cd "$ROOT" && "$BIN" tools/gfxbench/bench_aurora.bx bloomx) ;;
        c)      "$WORK/bench_aurora_c" c ;;
        python) python3 "$HERE/bench_aurora.py" "$SHIM" python ;;
        bun)    bun "$HERE/bench_aurora.js" "$SHIM" bun ;;
    esac
}

declare -A best_s best_cs best_hash
langs=""
for lang in c bun python bloomx; do
    case "$lang" in
        bloomx) [ ! -x "$BIN" ] && continue ;;
        c)      [ ! -x "$WORK/bench_aurora_c" ] && continue ;;
        python) command -v python3 >/dev/null 2>&1 || continue ;;
        bun)    command -v bun >/dev/null 2>&1 || continue ;;
    esac
    ok=0
    for _ in $(seq 1 "$REPS"); do
        line="$(run_driver "$lang" 2>/dev/null | tail -1)"
        [ -z "$line" ] && continue
        sec="$(echo "$line" | awk '{print $4}')"
        cs="$(echo "$line" | awk '{print $5}')"
        hash="$(echo "$line" | awk '{print $6}')"
        if [ -z "$hash" ]; then
            echo "$lang driver did not report a full-framebuffer hash" >&2
            status=1
            continue
        fi
        if [ "$ok" -eq 0 ] || awk -v a="$sec" -v b="${best_s[$lang]}" 'BEGIN{ exit !(a < b) }'; then
            best_s[$lang]="$sec"
            best_cs[$lang]="$cs"
            best_hash[$lang]="$hash"
            ok=1
        fi
    done
    [ "$ok" -eq 1 ] && langs="$langs $lang"
done

if [ -z "$langs" ]; then
    echo "no AURORA benchmark driver could run" >&2
    exit 1
fi

echo "AURORA sky+water benchmark (full detail, 20 frames, SDL dummy), best of $REPS"
printf "%-10s %-22s %10s %8s %8s\n" "driver" "binding" "ms/frame" "FPS" "vs C"
printf "%-10s %-22s %10s %8s %8s\n" "--------" "--------------------" "--------" "------" "------"
ref="${best_s[c]:-}"
parity=""
hash_parity=""
status="${status:-0}"
for lang in $langs; do
    sec="${best_s[$lang]}"
    cs="${best_cs[$lang]}"
    hash="${best_hash[$lang]}"
    case "$lang" in
        bloomx) binding="foreign FFI (native JIT)" ;;
        c)      binding="direct link" ;;
        python) binding="ctypes" ;;
        bun)    binding="bun:ffi" ;;
    esac
    rel="n/a"
    if [ -n "$ref" ]; then
        rel="$(awk -v s="$sec" -v r="$ref" 'BEGIN{ if (r > 0) printf "%.1fx", s/r; else print "n/a" }')"
    fi
    awk -v lang="$lang" -v binding="$binding" -v s="$sec" -v rel="$rel" \
        'BEGIN{ ms = s*1000/20; fps = (ms > 0) ? 1000/ms : 0;
               printf "%-10s %-22s %10.2f %8.0f %8s\n", lang, binding, ms, fps, rel }'
    if [ -z "$parity" ]; then
        parity="$cs"
    elif [ "$cs" != "$parity" ]; then
        status=1
    fi
    if [ -z "$hash_parity" ]; then
        hash_parity="$hash"
    elif [ "$hash" != "$hash_parity" ]; then
        status=1
    fi
done
if [ "$status" -ne 0 ]; then
    echo "checksum/hash mismatch across drivers" >&2
    exit 1
fi
echo "Checksums agree across all drivers: $parity"
echo "Full-framebuffer rolling hash agrees across all drivers: $hash_parity"
echo "This measures the AURORA sky+water hot path (16,000 fill_rect calls/frame)."
echo "The full AURORA demo frame also draws moon, stars, boat, fireflies,"
echo "ripples, title and HUD and polls events — see GFX_LIMITS.md."
