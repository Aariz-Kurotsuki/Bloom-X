#!/usr/bin/env bash
# tools/run_fuzz.sh — build and run the lexer/parser libFuzzer harness.
#
# Usage:
#   tools/run_fuzz.sh [seconds] [corpus_dir]
# Env:
#   FUZZ_BIN    output binary path (default: /tmp/opencode/bloomx_fuzz_lexer_parser)
#   FUZZ_CORPUS corpus directory (default: /tmp/opencode/bloomx_fuzz_corpus)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SECONDS_TO_RUN="${1:-${FUZZ_SECONDS:-60}}"
OUT="${FUZZ_BIN:-/tmp/opencode/bloomx_fuzz_lexer_parser}"
CORPUS="${2:-${FUZZ_CORPUS:-/tmp/opencode/bloomx_fuzz_corpus}}"
ARTIFACT_DIR="${FUZZ_ARTIFACTS:-/tmp/opencode/bloomx_fuzz_artifacts}"

mkdir -p "$CORPUS" "$ARTIFACT_DIR"
# Seed from small examples + torture corpus (skip huge/boundary scripts).
for f in examples/01-basic/*.bx examples/02-data/*.bx examples/03-stdlib/*.bx examples/05-torture/*.bx; do
    [ -f "$f" ] || continue
    [ "$(stat -c%s "$f")" -le 16384 ] || continue
    cp "$f" "$CORPUS/$(basename "$f")"
done

clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra -Isrc -o "$OUT" \
    tools/fuzz_lexer_parser.c src/lexer.c src/parser.c

ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:quarantine_size_mb=16:malloc_context_size=5 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
"$OUT" "$CORPUS" \
    -max_total_time="$SECONDS_TO_RUN" \
    -max_len=4096 \
    -timeout=5 \
    -artifact_prefix="$ARTIFACT_DIR/" \
    -print_final_stats=1
