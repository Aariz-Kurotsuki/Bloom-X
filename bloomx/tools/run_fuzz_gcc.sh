#!/usr/bin/env bash
# tools/run_fuzz_gcc.sh — run the three fuzz harnesses without clang.
# Builds each harness with GCC + ASan/UBSan and a small mutation driver
# (tools/fuzz_driver.c), then feeds it seeded inputs.
# Usage: tools/run_fuzz_gcc.sh [iterations=20000] [seed=1]
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
ITERS="${1:-20000}"
SEED="${2:-1}"
CC="${CC:-gcc}"
SAN="-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/lex" "$TMP/json"
for f in examples/01-basic/*.bx examples/02-data/*.bx examples/05-torture/*.bx; do
    [ -f "$f" ] && [ "$(stat -c%s "$f")" -le 16384 ] && cp "$f" "$TMP/lex/"
done
printf '{"a":1,"b":[true,false,null],"c":"x\\u00e9\\n"}' > "$TMP/json/1"
printf '[1,2.5,-3e-4,1e20]' > "$TMP/json/2"
printf '{"dup":1,"dup":2}' > "$TMP/json/3"
printf '"\\ud83d\\ude00"' > "$TMP/json/4"
printf '{"a":' > "$TMP/json/5"
printf '"\\uD800"' > "$TMP/json/6"
printf '  { "k" : [ ] }  ' > "$TMP/json/7"
cat > "$TMP/ffi_stub.c" <<'STUB'
#include "value.h"
int ffi_is_foreign(const BloomValue *v) { (void)v; return 0; }
void ffi_func_retain(void *p) { (void)p; }
void ffi_func_release(void *p) { (void)p; }
STUB
FAIL=0
run_one() {
    name="$1"; shift
    out="$("$@" 2>&1)"; rc=$?
    printf '  %-6s rc=%d  %s\n' "$name" "$rc" "$(printf '%s\n' "$out" | grep -v '^$' | tail -1 | cut -c1-120)"
    if [ "$rc" -ne 0 ] || printf '%s' "$out" | grep -qE "AddressSanitizer|LeakSanitizer|runtime error:|ABORT"; then FAIL=1; fi
}
"$CC" $SAN -w -Isrc -o "$TMP/fz_lex" tools/fuzz_driver.c tools/fuzz_lexer_parser.c src/lexer.c src/parser.c || exit 1
"$CC" $SAN -w -Isrc -o "$TMP/fz_json" tools/fuzz_driver.c "$TMP/ffi_stub.c" tools/fuzz_json.c src/json.c src/value.c src/env.c src/error.c src/lexer.c || exit 1
"$CC" $SAN -w -Isrc -o "$TMP/fz_net" tools/fuzz_driver.c tools/fuzz_net.c src/net.c || exit 1
export ASAN_OPTIONS="detect_leaks=0:abort_on_error=0" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
run_one lex  timeout 60 "$TMP/fz_lex"  "$ITERS" "$SEED" "$TMP/lex"
run_one json timeout 60 "$TMP/fz_json" "$ITERS" "$((SEED + 1))" "$TMP/json"
run_one net  timeout 60 "$TMP/fz_net"  "$ITERS" "$((SEED + 2))"
if [ "$FAIL" -eq 0 ]; then echo "gcc fuzz lane: clean"; else echo "gcc fuzz lane: FAILURES"; fi
exit "$FAIL"
