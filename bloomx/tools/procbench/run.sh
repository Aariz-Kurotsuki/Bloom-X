#!/usr/bin/env bash
# tools/procbench/run.sh — cross-language subprocess benchmark.
#
# Every language runs the same three workloads through its own "run a program
# and capture its output" API, inside one process, timing only the calls:
#   SPAWN  /bin/true                  launch + reap, no output
#   ECHO   /bin/echo hello            launch + stdout capture (result checked)
#   CAT    /bin/cat <1 MiB file>      launch + 1 MiB capture (result checked)
#
# BloomX uses proc.run().  The other drivers use their standard library
# equivalents with stdout/stderr piped and stdin from /dev/null.  The C driver
# is a hand-written posix_spawnp/poll/waitpid loop — the "as fast as a
# subprocess gets" baseline.  No shell is involved in any workload.
#
# Usage: tools/procbench/run.sh [iters] [cat_iters] [lang ...]
#   iters default 300, cat_iters default 30
#   langs: bloomx c python node bun   (default: all available)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
ITERS="${1:-300}"
CATITERS="${2:-30}"
shift 2 2>/dev/null || shift $# 2>/dev/null
LANGS=("$@")
[ ${#LANGS[@]} -eq 0 ] && LANGS=(bloomx c python node bun)

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_procbench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

WANT=1048576
BIG="$WORK/big.bin"
head -c "$WANT" /dev/zero | tr '\0' 'x' > "$BIG"

# Build the C baseline once.
gcc -O2 -o "$WORK/bench_c" "$HERE/bench_proc.c" 2>/dev/null || rm -f "$WORK/bench_c"

echo "subprocess benchmark: $ITERS spawns of /bin/true, $ITERS captures of echo, $CATITERS captures of a 1 MiB file"
echo "--------------------------------------------------------------------------------------------"
printf "%-10s %12s %14s %13s %11s\n" "lang" "spawn us/op" "echo us/op" "cat ms/op" "cat MB/s"

row() { # label log
    awk -v label="$1" '
        /^SPAWN/ { n = $2; t = $3 }
        /^ECHO/  { ne = $2; te = $3 }
        /^CAT/   { nc = $2; b = $3; tc = $4 }
        END {
            if (n == "" || ne == "" || tc == "" || tc == 0) exit 1
            printf "%-10s %12.1f %14.1f %13.2f %11.0f\n", label, t * 1e6 / n, te * 1e6 / ne, tc * 1e3 / nc, (b * nc / 1048576.0) / tc
        }' "$2"
}

for lang in "${LANGS[@]}"; do
    log="$WORK/$lang.log"
    case "$lang" in
        bloomx)
            if [ ! -x "$BIN" ]; then echo "bloomx     skipped (interpreter not built)"; continue; fi
            CMD=("$BIN" "$HERE/bench_proc.bx")
            LABEL="bloomx"
            ;;
        c)
            if [ ! -x "$WORK/bench_c" ]; then echo "c          skipped (gcc unavailable)"; continue; fi
            CMD=("$WORK/bench_c")
            LABEL="c"
            ;;
        python)
            command -v python3 >/dev/null 2>&1 || { echo "python     skipped"; continue; }
            CMD=(python3 "$HERE/bench_proc.py")
            LABEL="python"
            ;;
        node)
            command -v node >/dev/null 2>&1 || { echo "node       skipped"; continue; }
            CMD=(node "$HERE/bench_proc.js")
            LABEL="node"
            ;;
        bun)
            command -v bun >/dev/null 2>&1 || { echo "bun        skipped"; continue; }
            CMD=(bun "$HERE/bench_proc_bun.js")
            LABEL="bun"
            ;;
        *)
            echo "unknown language '$lang'"
            continue
            ;;
    esac

    BLOOMX_NO_CACHE=1 "${CMD[@]}" "$ITERS" "$CATITERS" "$BIG" "$WANT" > "$log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ] || ! row "$LABEL" "$log"; then
        printf "%-10s FAILED (exit %s)\n" "$LABEL" "$rc"
        sed -n '1,4p' "$log" | sed 's/^/    /'
    fi
done
echo "--------------------------------------------------------------------------------------------"
