#!/usr/bin/env bash
# tools/run_fuzz_json.sh — build and run the scalar JSON libFuzzer harness.
#
# Usage:
#   tools/run_fuzz_json.sh [seconds] [corpus_dir]
# Env:
#   FUZZ_BIN    output binary path (default: /tmp/opencode/bloomx_fuzz_json)
#   FUZZ_CORPUS corpus directory (default: /tmp/opencode/bloomx_fuzz_json_corpus)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SECONDS_TO_RUN="${1:-${FUZZ_SECONDS:-60}}"
OUT="${FUZZ_BIN:-/tmp/opencode/bloomx_fuzz_json}"
CORPUS="${2:-${FUZZ_CORPUS:-/tmp/opencode/bloomx_fuzz_json_corpus}}"
ARTIFACT_DIR="${FUZZ_ARTIFACTS:-/tmp/opencode/bloomx_fuzz_json_artifacts}"

mkdir -p "$CORPUS" "$ARTIFACT_DIR"
# Seed with small valid/invalid JSON samples.
i=0
for sample in \
    '{"a":1,"b":[true,false,null],"c":"x\\u00e9\\n"}' \
    '[1,2.5,-3e-4,1e20]' \
    '{"dup":1,"dup":2}' \
    '{"~bx_json_dup_2_a":1,"~bx_json_esc_b":2}' \
    '[[[[[[[[[[1]]]]]]]]]]' \
    '"\\ud83d\\ude00"' \
    '{"a":' \
    '01' \
    '"\\uD800"' \
    '  { "k" : [ ] }  '; do
    i=$((i + 1))
    printf '%s' "$sample" > "$CORPUS/seed_$i.json"
done

clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra -Isrc -o "$OUT" \
    tools/fuzz_json.c src/json.c src/value.c src/env.c src/error.c src/lexer.c

ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:quarantine_size_mb=16:malloc_context_size=5 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
"$OUT" "$CORPUS" \
    -max_total_time="$SECONDS_TO_RUN" \
    -max_len=8192 \
    -timeout=5 \
    -artifact_prefix="$ARTIFACT_DIR/" \
    -print_final_stats=1
