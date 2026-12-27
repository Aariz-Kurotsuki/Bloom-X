#!/usr/bin/env bash
# tools/run_differential.sh — compare two BloomX interpreters on the same scripts.
#
# Phase 0 groundwork for the JIT work (docs/archive/jit/JIT_PLAN.md): a new or
# optimised backend must produce the same observable behaviour as the
# reference interpreter.  For every script both binaries are run and their
# exit status, stdout and stderr must match exactly.
#
# Usage:
#   tools/run_differential.sh <reference-binary> <candidate-binary> [script.bx ...]
#
# With no script arguments, all examples/**/*.bx files are tested except the
# ones that are interactive, long-running benchmarks, timing-sensitive tests
# (test_time.bx, test_perf.bx, error_net_connect_refused.bx), or two-process
# network tests (those need special setup and are covered by
# tools/run_net_tests.sh).
#
# Environment:
#   DIFF_TIMEOUT=30   per-run timeout in seconds (uses coreutils `timeout`)
#
# Exit status: 0 if every script matches, 1 on any difference or setup error.
set -u

if [ $# -lt 2 ]; then
    echo "usage: tools/run_differential.sh <reference-binary> <candidate-binary> [script.bx ...]" >&2
    exit 2
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REF="$1"; shift
CAND="$1"; shift

# A candidate binary built outside this tree (e.g. /tmp/bx_slot_noslot) would
# otherwise look for stdlib/ next to itself and miss lazily preloaded helpers
# such as list.sum.  Point both interpreters at this tree's stdlib.
if [ -z "${BLOOMX_STDLIB:-}" ] && [ -f "$ROOT/stdlib/list.bx" ]; then
    export BLOOMX_STDLIB="$ROOT/stdlib"
fi

for b in "$REF" "$CAND"; do
    if ! command -v "$b" >/dev/null 2>&1 && [ ! -x "$b" ]; then
        echo "run_differential: binary not found or not executable: $b" >&2
        exit 2
    fi
done

TIMEOUT="${DIFF_TIMEOUT:-30}"

if [ $# -gt 0 ]; then
    FILES=("$@")
else
    FILES=()
    while IFS= read -r f; do
        base="$(basename "$f")"
        case "$base" in
            bench_*|counter*|interactive*|_stage9*|test_net_*|test_time*|test_perf*|error_net_connect_refused*) continue ;;
            # Interactive gfx demos never exit on their own and print
            # wall-clock frame counts; they are covered by test-ffi-gfx.
            gfx_aurora*|gfx_paint*|gfx_play*) continue ;;
        esac
        FILES+=("$f")
    done < <(find "$ROOT/examples" -name '*.bx' -type f | sort)
fi

if [ ${#FILES[@]} -eq 0 ]; then
    echo "run_differential: no scripts to test" >&2
    exit 2
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

run_one() {
    local bin="$1" script="$2" tag="$3"
    if command -v timeout >/dev/null 2>&1; then
        timeout "$TIMEOUT" "$bin" "$script" </dev/null >"$TMP/$tag.out" 2>"$TMP/$tag.err"
    else
        "$bin" "$script" </dev/null >"$TMP/$tag.out" 2>"$TMP/$tag.err"
    fi
    echo $? >"$TMP/$tag.rc"
}

PASS=0
DIFF=0
FAILED=()

for f in "${FILES[@]}"; do
    run_one "$REF"  "$f" ref
    run_one "$CAND" "$f" cand

    ref_rc="$(cat "$TMP/ref.rc")"
    cand_rc="$(cat "$TMP/cand.rc")"

    ok=1
    reason=""
    if [ "$ref_rc" != "$cand_rc" ]; then
        ok=0; reason="exit status: ref=$ref_rc cand=$cand_rc"
    elif ! cmp -s "$TMP/ref.out" "$TMP/cand.out"; then
        ok=0; reason="stdout differs"
    elif ! cmp -s "$TMP/ref.err" "$TMP/cand.err"; then
        ok=0; reason="stderr differs"
    fi

    if [ $ok -eq 1 ]; then
        PASS=$((PASS + 1))
        printf "  PASS  %s\n" "${f#"$ROOT"/}"
    else
        DIFF=$((DIFF + 1))
        FAILED+=("$f")
        printf "  DIFF  %s  (%s)\n" "${f#"$ROOT"/}" "$reason"
        if [ "$ref_rc" != "$cand_rc" ]; then
            :
        else
            if ! cmp -s "$TMP/ref.out" "$TMP/cand.out"; then
                diff -u "$TMP/ref.out" "$TMP/cand.out" | head -20 | sed 's/^/        /'
            fi
            if ! cmp -s "$TMP/ref.err" "$TMP/cand.err"; then
                diff -u "$TMP/ref.err" "$TMP/cand.err" | head -20 | sed 's/^/        /'
            fi
        fi
    fi
done

printf "\n  Results: %d matched, %d differed\n" "$PASS" "$DIFF"
if [ $DIFF -ne 0 ]; then
    printf "  Differing scripts:\n"
    for f in "${FAILED[@]}"; do
        printf "    %s\n" "$f"
    done
    exit 1
fi
exit 0
