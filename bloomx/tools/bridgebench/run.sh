#!/usr/bin/env bash
# tools/bridgebench/run.sh — FFI bridge stress test driver.
#
# Builds bridgelib.so + the C reference driver, runs bridge_stress.bx (release
# BloomX) against the C reference, compares every phase checksum, and prints a
# throughput table.  With --asan it also runs a short lane under ASan/UBSan
# with leak detection, using an ASan/UBSan VM-only BloomX and ASan builds of
# bridgelib and the graphics shim.
#
# Usage: bash tools/bridgebench/run.sh [--asan] [--pct N] [--reps N]
# Environment:
#   BLOOMX_BIN   BloomX binary (default ../../bloomx)
#   BRIDGE_PCT   phase scale percent (default 100; --pct overrides)
#   REPS         best-of count for timings (default 1; --reps overrides)
#   ASAN_BLOOMX  ASan/UBSan VM-only BloomX (default /tmp/bx_gfx_asan/bloomx)
#   ASAN_SHIM    ASan/UBSan libbxgfx.so (default /tmp/bx_gfx_asan/libbxgfx.so;
#                rebuilt into the temp dir if absent and pkg-config exists)
#   ASAN_PCT     scale percent for the ASan lane (default 2)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
PCT="${BRIDGE_PCT:-100}"
REPS="${REPS:-1}"
DO_ASAN=0
while [ $# -gt 0 ]; do
    case "$1" in
        --asan) DO_ASAN=1 ;;
        --pct) shift; PCT="${1:-100}" ;;
        --reps) shift; REPS="${1:-1}" ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

[ -x "$BIN" ] || { echo "bloomx binary not found at $BIN (run make first)" >&2; exit 1; }
[ -f "$ROOT/shim/libbxgfx.so" ] || { echo "shim/libbxgfx.so not built (run: make -C shim)" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_bridge.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

echo "Building bridgelib.so and C reference..."
gcc -O2 -Wall -Wextra -std=c99 -shared -fPIC -o "$WORK/bridgelib.so" \
    "$HERE/bridgelib.c" || exit 1
gcc -O2 -Wall -Wextra -std=c99 -ffp-contract=off -D_POSIX_C_SOURCE=200809L \
    -I"$ROOT/shim" -o "$WORK/bridge_ref" "$HERE/bridge_ref.c" "$HERE/bridgelib.c" \
    -L"$ROOT/shim" -lbxgfx -Wl,-rpath,"$ROOT/shim" -lm || exit 1
cp "$HERE/bridge_stress.bx" "$WORK/"
ln -s "$ROOT/shim" "$WORK/shim"

run_bx() { # outfile pct -> exit status
    (cd "$WORK" && SDL_VIDEODRIVER=dummy "$BIN" bridge_stress.bx "$1" > "$2" 2> "$2.err")
}
run_c() {
    (cd "$WORK" && SDL_VIDEODRIVER=dummy "$WORK/bridge_ref" "$1" > "$2" 2> "$2.err")
}

echo "Running BloomX bridge_stress (scale ${PCT}%, best of ${REPS})..."
for r in $(seq 1 "$REPS"); do
    if ! run_bx "$PCT" "$WORK/bx.$r"; then
        echo "BloomX run failed:" >&2
        cat "$WORK/bx.$r.err" >&2
        exit 1
    fi
done

echo "Running C reference..."
for r in $(seq 1 "$REPS"); do
    if ! run_c "$PCT" "$WORK/c.$r"; then
        echo "C reference run failed:" >&2
        cat "$WORK/c.$r.err" >&2
        exit 1
    fi
done

python3 - "$WORK" "$REPS" "$PCT" <<'PY' || exit 1
import glob, sys
work, reps, pct = sys.argv[1], int(sys.argv[2]), sys.argv[3]

def load(prefix):
    best = {}
    order = []
    for r in range(1, reps + 1):
        for line in open("%s/%s.%d" % (work, prefix, r)):
            parts = line.split()
            if len(parts) < 5:
                continue
            label, phase, n, sec, chk = parts[0], parts[1], int(parts[2]), float(parts[3]), parts[4]
            if phase not in best:
                best[phase] = (n, sec, chk)
                order.append(phase)
            else:
                n0, s0, c0 = best[phase]
                if c0 != chk:
                    print("ERROR: %s checksum unstable for %s" % (prefix, phase))
                    sys.exit(1)
                if sec < s0:
                    best[phase] = (n0, sec, chk)
    return best, order

bx, border = load("bx")
cr, corder = load("c")
if border != corder:
    print("ERROR: phase order differs between BloomX and C")
    print("bloomx:", border)
    print("c     :", corder)
    sys.exit(1)

print()
print("Bridge stress: scale=%s%%, best of %d, SDL dummy driver" % (pct, reps))
print("%-22s %10s %11s %10s %10s   %s" % ("phase", "n", "bloomx_ms", "c_ms", "bx_ns/call", "parity"))
print("%-22s %10s %11s %10s %10s   %s" % ("-" * 22, "-" * 10, "-" * 11, "-" * 10, "-" * 10, "-" * 6))
ok = True
for phase in border:
    bn, bsec, bchk = bx[phase]
    cn, csec, cchk = cr[phase]
    good = (bn == cn and bchk == cchk)
    ok = ok and good
    print("%-22s %10d %11.2f %10.2f %10.0f   %s" %
          (phase, bn, bsec * 1000.0, csec * 1000.0, bsec * 1e9 / max(bn, 1),
           "ok" if good else "MISMATCH (%s vs %s)" % (bchk, cchk)))
if not ok:
    print("\nFAIL: checksum mismatch")
    sys.exit(1)
print("\nAll %d phase checksums agree between BloomX and the C reference." % len(border))
PY

if [ "$DO_ASAN" = 1 ]; then
    ASAN_BIN="${ASAN_BLOOMX:-/tmp/bx_gfx_asan/bloomx}"
    ASAN_SHIM="${ASAN_SHIM:-/tmp/bx_gfx_asan/libbxgfx.so}"
    ASAN_PCT="${ASAN_PCT:-2}"
    if [ ! -x "$ASAN_BIN" ]; then
        echo "ASan lane skipped: ASan/UBSan BloomX not found at $ASAN_BIN" >&2
        echo "  (build it with 'make test-ffi-gfx', or set ASAN_BLOOMX)" >&2
        exit 1
    fi
    mkdir -p "$WORK/asan/shim"
    gcc -O1 -g -Wall -Wextra -std=c99 -fsanitize=address,undefined \
        -fno-omit-frame-pointer -shared -fPIC \
        -o "$WORK/asan/bridgelib.so" "$HERE/bridgelib.c" || exit 1
    if [ ! -f "$ASAN_SHIM" ]; then
        SDL_CFLAGS="$(pkg-config --cflags sdl2 2>/dev/null)"
        SDL_LIBS="$(pkg-config --libs sdl2 2>/dev/null)"
        if [ -z "$SDL_LIBS" ]; then
            echo "ASan lane skipped: no ASan shim at $ASAN_SHIM and pkg-config sdl2 missing" >&2
            exit 1
        fi
        gcc -O1 -g -Wall -Wextra -std=c99 -fsanitize=address,undefined \
            -fno-omit-frame-pointer -fPIC -shared $SDL_CFLAGS $SDL_LIBS \
            -o "$WORK/asan/libbxgfx_asan.so" "$ROOT/shim/bxgfx.c" || exit 1
        ASAN_SHIM="$WORK/asan/libbxgfx_asan.so"
    fi
    ln -sf "$ASAN_SHIM" "$WORK/asan/shim/libbxgfx.so"
    cp "$HERE/bridge_stress.bx" "$WORK/asan/"

    echo
    echo "ASan/UBSan lane (scale ${ASAN_PCT}%, VM-only BloomX, instrumented bridgelib + shim)..."
    if ! (cd "$WORK/asan" && SDL_VIDEODRIVER=dummy "$ASAN_BIN" bridge_stress.bx "$ASAN_PCT" \
            > bx_asan.out 2> bx_asan.err); then
        echo "ASan BloomX run failed:" >&2
        cat "$WORK/asan/bx_asan.err" >&2
        exit 1
    fi
    if [ -s "$WORK/asan/bx_asan.err" ]; then
        echo "ASan/UBSan diagnostics:" >&2
        cat "$WORK/asan/bx_asan.err" >&2
        exit 1
    fi
    if ! (cd "$WORK" && SDL_VIDEODRIVER=dummy "$WORK/bridge_ref" "$ASAN_PCT" \
            > c_asan_pct.out 2> c_asan_pct.err); then
        echo "C reference run at ASan scale failed:" >&2
        cat "$WORK/c_asan_pct.err" >&2
        exit 1
    fi
    python3 - "$WORK" <<'PY'
import sys
work = sys.argv[1]
def load(path):
    d = {}
    for line in open(path):
        p = line.split()
        if len(p) >= 5:
            d[p[1]] = p[4]
    return d
a = load(work + "/asan/bx_asan.out")
c = load(work + "/c_asan_pct.out")
if list(a) != list(c):
    print("ERROR: ASan phase order differs"); sys.exit(1)
for k in a:
    if a[k] != c[k]:
        print("MISMATCH in ASan lane: %s (%s vs %s)" % (k, a[k], c[k])); sys.exit(1)
print("ASan/UBSan lane: %d/%d phase checksums match the C reference, zero sanitizer diagnostics, zero leaks."
      % (len(a), len(c)))
PY
fi
