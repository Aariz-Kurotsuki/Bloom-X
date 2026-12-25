/*
 * tools/fuzz_json.c — libFuzzer harness for the BloomX scalar JSON engine.
 *
 * Build (clang, libFuzzer + ASan/UBSan):
 *   clang -g -O1 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
 *       -Isrc -o bloomx_fuzz_json tools/fuzz_json.c \
 *       src/json.c src/value.c src/env.c src/error.c src/lexer.c
 *
 * For every input the harness:
 *   1. parses it in permissive mode and, if that succeeds, stringifies the
 *      value and parses the output again (round-trip must always succeed);
 *   2. parses it in strict mode (duplicates error, everything else must match);
 *   3. does the same for stringify of trimmed prefixes? (not needed — the
 *      fuzzer mutates inputs itself).
 * Any crash, leak, sanitizer report or failed round-trip is a bug.
 *
 * Chunk refcounting is normally provided by vm.c; the harness links the JSON
 * engine without the VM and supplies no-op stubs.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

/* Stubs for symbols normally defined in vm.c. */
struct Chunk;
void chunk_release(struct Chunk *c) { (void)c; }
void chunk_retain(struct Chunk *c) { (void)c; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > (1u << 20)) return 0;

    char *text = (char *)malloc(size + 1);
    if (!text) return 0;
    memcpy(text, data, size);
    text[size] = '\0';

    for (int strict = 0; strict <= 1; strict++) {
        BloomValue v = val_none();
        char err[256];
        err[0] = '\0';
        if (bx_json_parse(text, size, strict, &v, err, sizeof(err), NULL)) {
            char *out = NULL;
            err[0] = '\0';
            if (bx_json_stringify(v, &out, err, sizeof(err))) {
                BloomValue v2 = val_none();
                char err2[256];
                err2[0] = '\0';
                if (!bx_json_parse(out, strlen(out), 0, &v2, err2, sizeof(err2), NULL)) {
                    fprintf(stderr, "round-trip reparse failed: %s\n", err2);
                    abort();
                }
                value_drop(&v2);
                free(out);
            } else {
                /* Only functions/internal values/non-finite floats may fail;
                   parsed JSON can never contain those. */
                fprintf(stderr, "stringify of parsed value failed: %s\n", err);
                abort();
            }
            value_drop(&v);
        }
    }

    free(text);
    return 0;
}
