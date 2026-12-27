#!/usr/bin/env bash
# tools/run_fuzz_net.sh — build and run the BloomX packet-parser libFuzzer harness.
#
# Usage:
#   tools/run_fuzz_net.sh [seconds] [corpus_dir]
# Env:
#   FUZZ_BIN    output binary path (default: /tmp/opencode/bloomx_fuzz_net)
#   FUZZ_CORPUS corpus directory (default: /tmp/opencode/bloomx_fuzz_net_corpus)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SECONDS_TO_RUN="${1:-${FUZZ_SECONDS:-60}}"
OUT="${FUZZ_BIN:-/tmp/opencode/bloomx_fuzz_net}"
CORPUS="${2:-${FUZZ_CORPUS:-/tmp/opencode/bloomx_fuzz_net_corpus}}"
ARTIFACT_DIR="${FUZZ_ARTIFACTS:-/tmp/opencode/bloomx_fuzz_net_artifacts}"
CC_FUZZ="${CLANG:-clang}"
if ! command -v "$CC_FUZZ" >/dev/null 2>&1; then
    echo "run_fuzz_net: '$CC_FUZZ' not found; libFuzzer needs clang (set CLANG=...)" >&2
    exit 1
fi

mkdir -p "$CORPUS" "$ARTIFACT_DIR"
# Seeds: a valid legacy DATA frame (type 5, tag 1, next_tag 2, length 4,
# payload "abcd"), the exact-ceiling and over-ceiling length headers, a CONNECT
# payload, a truncated header, and one well-formed frame of each Package ACK
# type (14 PACKAGE with "hi", 15 PACKAGE_LIST with ids 0..1, 16 MISSING_LIST
# with id 1, 17 DONE SINGLE, 18 TRANSFER_OK, 19 PKG_ACK).
printf '\x05\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x04abcd' > "$CORPUS/seed_data_frame"
printf '\x05\x00\x00\x00\x01\x00\x00\x00\x02\x00\x01\x00\x00'      > "$CORPUS/seed_over_ceiling"
printf '\x05\x00\x00\x00\x01\x00\x00\x00\x02\x00\x01\x00\x00'      > "$CORPUS/seed_ceiling_65536"
printf '\x63\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x00'      > "$CORPUS/seed_unknown_type"
printf '\x01\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x16\x00\x05\x00\x00\x02\x00\x00\x00\x00\x04\x00\x00\x10\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00' > "$CORPUS/seed_connect"
printf '\x05\x00\x00'                                              > "$CORPUS/seed_short"
printf '\x0e\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x0bP\x00\x00\x00\x01\x00\x00\x00\x00hi' > "$CORPUS/seed_package"
printf '\x0f\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x17L\x00\x00\x00\x01\x00\x00\x00\x01\x00\x00\x00\x02\x00\x02\x00\x00\x00\x00\x00\x00\x00\x01' > "$CORPUS/seed_package_list"
printf '\x10\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x0fM\x00\x00\x00\x01\x00\x00\x00\x01\x00\x01\x00\x00\x00\x01' > "$CORPUS/seed_missing_list"
printf '\x11\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x09\x01\x00\x00\x00\x01\x00\x00\x00\x01' > "$CORPUS/seed_done"
printf '\x12\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x08\x00\x00\x00\x01\x00\x00\x00\x01' > "$CORPUS/seed_transfer_ok"
printf '\x13\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x08\x00\x00\x00\x01\x00\x00\x00\x00' > "$CORPUS/seed_pkg_ack"

"$CC_FUZZ" -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
    -Wall -Wextra -Isrc -o "$OUT" \
    tools/fuzz_net.c src/net.c

ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:quarantine_size_mb=16:malloc_context_size=5 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
"$OUT" "$CORPUS" \
    -max_total_time="$SECONDS_TO_RUN" \
    -max_len=4096 \
    -timeout=5 \
    -artifact_prefix="$ARTIFACT_DIR/" \
    -print_final_stats=1
