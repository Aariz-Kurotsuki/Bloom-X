/*
 * tools/embed_abort_leak_test.c — memory-limit abort cleanup test.
 *
 * Each case drives ONE opcode into its "abort mid-allocation" path: a fresh
 * embedded instance gets a small BxLimits.mem_bytes budget, a script builds
 * its operands and then executes the opcode, whose own allocation (or the
 * string copy right after it) crosses the budget and raises the uncatchable
 * E901 memory-limit error (longjmp straight to the VM's entry guard).
 *
 * The opcode's local ErrorGuard must free its buffer / partial container and
 * drop the popped operands before rethrowing.  A missed cleanup shows up as a
 * LeakSanitizer report when this program is built with ASan/UBSan and run
 * with ASAN_OPTIONS=detect_leaks=1.  Run each case in its own process so a
 * leak is attributed to one opcode:
 *
 *   embed_abort_leak_test str_upper        # one case
 *   embed_abort_leak_test                  # all cases
 *
 * Item F: each case also asserts where the abort landed.  The VM's per-opcode
 * cleanup guards tag the TLS abort site, which the embedding layer exposes as
 * bloomx_last_abort_site(in) (e.g. "OP_STR_UPPER").  A case passes only when
 * the recorded site equals its expected opcode string, so a case that starts
 * aborting somewhere else (operand build-up, another opcode) fails loudly
 * instead of silently testing nothing.
 *
 * Exit status: 0 when every selected case returned BX_ERR_LIMIT with the
 * "memory limit" message at the expected abort site (the leak check is LSan's
 * job at process exit).
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "embed.h"

enum { KIND_PLAIN = 0, KIND_READ_FILE = 1, KIND_IMPORT = 2, KIND_JIT = 3 };

typedef struct {
    const char *name;
    unsigned long long budget;
    int kind;
    const char *site;      /* item F: expected bloomx_last_abort_site() */
    const char *src;
} AbortCase;

/* Budgets/sizes are chosen so that building the operands stays inside the
 * budget while the opcode's own allocation crosses it.  Each budget was
 * verified against a throwaway handler-instrumented build: the abort lands
 * inside that opcode's ErrorGuard handler, not while building operands. */
static const AbortCase CASES[] = {
    { "str_upper", 1048576ULL, KIND_PLAIN, "OP_STR_UPPER",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"a\", 400000)\n"
      "    <~ str.upper(s)\n"
      "]\n" },
    { "str_lower", 1048576ULL, KIND_PLAIN, "OP_STR_LOWER",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"a\", 400000)\n"
      "    <~ str.lower(s)\n"
      "]\n" },
    { "str_split", 1048576ULL, KIND_PLAIN, "OP_STR_SPLIT",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"ab\", 15000)\n"
      "    <~ str.split(s, \"\")\n"
      "]\n" },
    { "str_split_delim", 1048576ULL, KIND_PLAIN, "OP_STR_SPLIT",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"a,\", 40000)\n"
      "    <~ str.split(s, \",\")\n"
      "]\n" },
    { "str_trim", 1048576ULL, KIND_PLAIN, "OP_STR_TRIM",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"a\", 400000)\n"
      "    <~ str.trim(s)\n"
      "]\n" },
    { "str_replace", 1048576ULL, KIND_PLAIN, "OP_STR_REPLACE",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"ab\", 225000)\n"
      "    <~ str.replace(s, \"a\", \"xx\")\n"
      "]\n" },
    { "str_join", 1048576ULL, KIND_PLAIN, "OP_STR_JOIN",
      "func run() -> any: [\n"
      "    letx xs: str.split(str.repeat(\"a\", 100), \"\")\n"
      "    letx sep: str.repeat(\"s\", 7000)\n"
      "    <~ str.join(xs, sep)\n"
      "]\n" },
    { "str_repeat", 1048576ULL, KIND_PLAIN, "OP_STR_REPEAT",
      "func run() -> any: [\n"
      "    letx s: \"abcdefgh\"\n"
      "    <~ str.repeat(s, 200000)\n"
      "]\n" },
    { "str_fmt", 1500000ULL, KIND_PLAIN, "OP_STR_FMT",
      "func run() -> any: [\n"
      "    letx a: str.repeat(\"x\", 400000)\n"
      "    letx args: str.split(a, \"|\")\n"
      "    <~ str.fmt(\"{0}{0}\", args)\n"
      "]\n" },
    { "read_file", 1048576ULL, KIND_READ_FILE, "OP_READ_FILE",
      "letx p: \"\"\n"
      "func run() -> any: [\n"
      "    <~ read_file(p)\n"
      "]\n" },
    { "list_slice", 520000ULL, KIND_PLAIN, "OP_LIST_SLICE",
      "func run() -> any: [\n"
      "    letx xs: /[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    cycle 4: [ xs = list.merge(xs, xs) ]\n"
      "    <~ list.slice(xs, 0, 4000)\n"
      "]\n" },
    { "map_keys", 1250000ULL, KIND_PLAIN, "OP_MAP_KEYS",
      "func run() -> any: [\n"
      "    letx m: #{}\n"
      "    letx i: 0\n"
      "    cycle while i <| 5000: [\n"
      "        m[\"key_\" + str.from(i)] = i\n"
      "        i = i + 1\n"
      "    ]\n"
      "    <~ map.keys(m)\n"
      "]\n" },
    /* String values: map.vals() clones each value, so the opcode allocates
       (list buffer + cloned strings) inside its guarded region.  With int
       values the list allocation alone never crossed the budget after the
       map was built (the map's rehash peak is higher than its steady-state
       size plus a bare value list). */
    { "map_vals", 1550000ULL, KIND_PLAIN, "OP_MAP_VALS",
      "func run() -> any: [\n"
      "    letx m: #{}\n"
      "    letx i: 0\n"
      "    cycle while i <| 5000: [\n"
      "        m[\"key_\" + str.from(i)] = str.repeat(\"v\", 80) + str.from(i)\n"
      "        i = i + 1\n"
      "    ]\n"
      "    <~ map.vals(m)\n"
      "]\n" },
    /* OP_IMPORT (already guarded before this task): compiling a large module
       crosses the budget inside module_get_or_load(). */
    { "import", 1048576ULL, KIND_IMPORT, "OP_IMPORT", NULL },
    /* ---- item E: opcodes that gained an abort guard / abort-site tag ---- */
    /* OP_STR_CONV: str.from(s) builds the display copy with value_to_str(). */
    { "str_conv", 1048576ULL, KIND_PLAIN, "OP_STR_CONV",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"a\", 400000)\n"
      "    <~ str.from(s)\n"
      "]\n" },
    /* OP_MAP_MERGE: map.merge(m, m) builds the result map. */
    { "map_merge", 1250000ULL, KIND_PLAIN, "OP_MAP_MERGE",
      "func run() -> any: [\n"
      "    letx m: #{}\n"
      "    letx i: 0\n"
      "    cycle while i <| 5000: [\n"
      "        m[\"key_\" + str.from(i)] = i\n"
      "        i = i + 1\n"
      "    ]\n"
      "    <~ map.merge(m, m)\n"
      "]\n" },
    /* OP_INDEX_ASSIGN: assigning into a shared list copies it first (COW). */
    { "index_assign", 520000ULL, KIND_PLAIN, "OP_INDEX_ASSIGN",
      "func run() -> any: [\n"
      "    letx xs: /[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    cycle 4: [ xs = list.merge(xs, xs) ]\n"
      "    letx ys: xs\n"
      "    xs[0] = 5\n"
      "    <~ 1\n"
      "]\n" },
    /* OP_INDEX_ASSIGN_PATH: nested target with a variable root; the inner
       shared list is COW-copied by bx_list_cow() after the operands were
       popped from the operand stack. */
    { "index_assign_path", 520000ULL, KIND_PLAIN, "OP_INDEX_ASSIGN_PATH",
      "func run() -> any: [\n"
      "    letx xs: /[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    cycle 4: [ xs = list.merge(xs, xs) ]\n"
      "    letx l: /[xs]\n"
      "    l[0][0] = 5\n"
      "    <~ 1\n"
      "]\n" },
    /* OP_INDEX_ASSIGN_PATH_STACK: computed root (a call result) is popped as
       the base; the guard must also drop that base on abort. */
    { "index_assign_path_stack", 520000ULL, KIND_PLAIN, "OP_INDEX_ASSIGN_PATH_STACK",
      "func get(xs: any) -> any: [ <~ /[xs] ]\n"
      "func run() -> any: [\n"
      "    letx xs: /[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
      "    cycle 4: [ xs = list.merge(xs, xs) ]\n"
      "    get(xs)[0][0] = 5\n"
      "    <~ 1\n"
      "]\n" },
    /* D5: a budget abort inside JIT-compiled native function code.  The
       native frame's own release sweep is skipped by the longjmp, so the
       runner's cleanup list must release the owned string slots.  The JIT
       path has no VM opcode abort site (site is expected empty). */
    { "jit_concat_loop", 120000ULL, KIND_JIT, NULL,
      "func run() -> any: [\n"
      "    letx s: \"\"\n"
      "    letx i: 0\n"
      "    cycle while i <| 20000: [\n"
      "        s = s + \"0123456789abcdef\"\n"
      "        i = i + 1\n"
      "    ]\n"
      "    <~ i\n"
      "]\n" },
    /* ---- R6: OP_JSON_PARSE abort cleanup (R1 registry in json.c) ---- */
    /* Array growth: abort inside bx_list_grow while the partial list and the
       pending child value are live in the parser registry. */
    { "json_array", 520000ULL, KIND_PLAIN, "OP_JSON_PARSE",
      "func run() -> any: [\n"
      "    letx s: \"[\" + str.repeat(\"1,\", 120000) + \"1]\"\n"
      "    <~ json.parse(s)\n"
      "]\n" },
    /* Object growth: abort inside map_resize / key str_new after the map and
       the in-flight plain key buffers exist (exercises map_set_take order). */
    { "json_object", 250000ULL, KIND_PLAIN, "OP_JSON_PARSE",
      "func run() -> any: [\n"
      "    letx s: \"{\"\n"
      "    letx i: 0\n"
      "    cycle while i <| 2000: [\n"
      "        s = s + \"\\\"k\" + str.from(i) + \"\\\":[1,2],\"\n"
      "        i = i + 1\n"
      "    ]\n"
      "    s = s + \"\\\"z\\\":0}\"\n"
      "    <~ json.parse(s)\n"
      "]\n" },
    /* String builder: abort inside jb_reserve while the in-flight buffer sits
       in the parser's bslot registry (string value case). */
    { "json_string", 300000ULL, KIND_PLAIN, "OP_JSON_PARSE",
      "func run() -> any: [\n"
      "    letx s: \"\\\"\" + str.repeat(\"a\", 100000) + \"\\\"\"\n"
      "    <~ json.parse(s)\n"
      "]\n" },
    /* Escaped string: same bslot path but each input byte expands through an
       escape sequence, and the finished plain string goes through val_str_take. */
    { "json_string_escape", 300000ULL, KIND_PLAIN, "OP_JSON_PARSE",
      "func run() -> any: [\n"
      "    letx s: \"\\\"\"\n"
      "    letx i: 0\n"
      "    cycle while i <| 30000: [\n"
      "        s = s + \"\\\\u00e9\"\n"
      "        i = i + 1\n"
      "    ]\n"
      "    s = s + \"\\\"\"\n"
      "    <~ json.parse(s)\n"
      "]\n" },
    /* Nested containers: 40 arrays are registered in vslot while the deepest
       string buffer (bslot) crosses the budget; all must be released. */
    { "json_nested", 60000ULL, KIND_PLAIN, "OP_JSON_PARSE",
      "func run() -> any: [\n"
      "    letx s: str.repeat(\"[\", 40) + str.repeat(\"1,\", 5000) + \"1\" + str.repeat(\"]\", 40)\n"
      "    <~ json.parse(s)\n"
      "]\n" },

    { "jit_doubling_chain", 100000ULL, KIND_JIT, NULL,
      "func run() -> any: [\n"
      "    letx s0: \"0123456789abcdef\"\n"
      "    letx s1: s0 + s0\n"
      "    letx s2: s1 + s1\n"
      "    letx s3: s2 + s2\n"
      "    letx s4: s3 + s3\n"
      "    letx s5: s4 + s4\n"
      "    letx s6: s5 + s5\n"
      "    letx s7: s6 + s6\n"
      "    letx s8: s7 + s7\n"
      "    letx s9: s8 + s8\n"
      "    letx s10: s9 + s9\n"
      "    letx s11: s10 + s10\n"
      "    letx s12: s11 + s11\n"
      "    letx s13: s12 + s12\n"
      "    letx s14: s13 + s13\n"
      "    letx s15: s14 + s14\n"
      "    <~ 0\n"
      "]\n" },

};

static int g_pass = 0, g_fail = 0;

static char *make_module_file(char *path, size_t pathsz, size_t bytes) {
    snprintf(path, pathsz, "/tmp/bx_abort_mod_%ld.bx", (long)getpid());
    FILE *f = fopen(path, "wb");
    if (!f) return NULL;
    fprintf(f, "letx big: \"");
    for (size_t i = 0; i < bytes; i++) fputc('x', f);
    fprintf(f, "\"\n");
    fclose(f);
    return path;
}

static int run_case(const AbortCase *c) {
    int ok = 1;
    char path[128] = "";
    char *src = NULL;
    const char *text = c->src;

    if (c->kind == KIND_READ_FILE) {
        snprintf(path, sizeof path, "/tmp/bx_abort_%ld.dat", (long)getpid());
        FILE *f = fopen(path, "wb");
        if (!f) { printf("FAIL  %s (cannot create %s)\n", c->name, path); g_fail++; return 0; }
        for (size_t i = 0; i < 600000; i++) fputc('x', f);
        fclose(f);
    } else if (c->kind == KIND_IMPORT) {
        char mpath[128];
        if (!make_module_file(mpath, sizeof mpath, 600000)) {
            printf("FAIL  %s (cannot create module)\n", c->name);
            g_fail++; return 0;
        }
        snprintf(path, sizeof path, "%s", mpath);
        size_t n = strlen(mpath) + 80;
        src = (char *)malloc(n);
        if (!src) { remove(mpath); g_fail++; return 0; }
        snprintf(src, n, "resonate \"%s\" as bigmod\nfunc run() -> any: [ <~ 1 ]\n", mpath);
        text = src;
    }

    /* bloomx_last_abort_site() returns a pointer into the instance, so copy it
       before bloomx_destroy(): the PASS/FAIL line below prints it afterwards. */
    char site_copy[48];
    const char *site = "";
    site_copy[0] = '\0';
    BloomXInstance *in = bloomx_create(NULL);
    if (!in) { ok = 0; }
    /* D1: the cases use io.read_file (IO) and resonate (IMPORT); a fresh
       instance starts with no capabilities. */
    if (ok && bloomx_set_capabilities(in, BX_CAP_ALL) != BX_OK) {
        printf("    %s: set_capabilities failed: %s\n", c->name, bloomx_last_error(in, NULL, NULL));
        ok = 0;
    }
    BxLimits lim = { 0, 0 };
    lim.mem_bytes = c->budget;
    if (ok && bloomx_set_limits(in, &lim) != BX_OK) {
        printf("    %s: set_limits failed: %s\n", c->name, bloomx_last_error(in, NULL, NULL));
        ok = 0;
    }
    if (ok) {
        int st = bloomx_load_source(in, text, "abort");
        const char *msg = bloomx_last_error(in, NULL, NULL);
        if (c->kind == KIND_IMPORT) {
            /* top-level import runs during load */
            if (st != BX_ERR_LIMIT || !strstr(msg, "memory limit")) {
                printf("    %s: expected BX_ERR_LIMIT/memory limit at load, got %d: %s\n",
                       c->name, st, msg);
                ok = 0;
            }
        } else {
            if (st != BX_OK) {
                printf("    %s: load failed (%d): %s\n", c->name, st, msg);
                ok = 0;
            } else if (c->kind == KIND_READ_FILE) {
                BxValue pv = bxv_str(path);
                if (bloomx_set(in, "p", &pv) != BX_OK) {
                    printf("    %s: bloomx_set(p) failed: %s\n", c->name, bloomx_last_error(in, NULL, NULL));
                    ok = 0;
                }
            }
            if (ok && st == BX_OK) {
                BxValue r = bxv_none();
                st = bloomx_call(in, "run", 0, NULL, &r);
                msg = bloomx_last_error(in, NULL, NULL);
                if (st != BX_ERR_LIMIT || !strstr(msg, "memory limit")) {
                    printf("    %s: expected BX_ERR_LIMIT/memory limit, got %d: %s\n",
                           c->name, st, msg);
                    ok = 0;
                }
            }
        }
    }
    if (in) {
        const char *s = bloomx_last_abort_site(in);
        if (s) snprintf(site_copy, sizeof site_copy, "%s", s);
    }
    site = site_copy;
    if (ok && c->site && strcmp(site, c->site) != 0) {
        printf("    %s: abort site mismatch: expected %s, got %s\n",
               c->name, c->site, site[0] ? site : "(none)");
        ok = 0;
    }
    if (in) bloomx_destroy(in);
    if (path[0]) remove(path);
    free(src);
    printf("%s  %s  [%s]\n", ok ? "PASS" : "FAIL", c->name, site[0] ? site : "-");
    if (ok) g_pass++; else g_fail++;
    return ok;
}

int main(int argc, char **argv) {
    const size_t n = sizeof CASES / sizeof CASES[0];
    if (argc > 1) {
        for (int a = 1; a < argc; a++) {
            int found = 0;
            for (size_t i = 0; i < n; i++) {
                if (strcmp(argv[a], CASES[i].name) == 0) {
                    run_case(&CASES[i]);
                    found = 1;
                    break;
                }
            }
            if (!found) {
                printf("FAIL  unknown case '%s'\n", argv[a]);
                g_fail++;
            }
        }
    } else {
        for (size_t i = 0; i < n; i++) run_case(&CASES[i]);
    }
    printf("\n  Embed abort-cleanup results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
