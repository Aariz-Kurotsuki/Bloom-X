/* bxcache_test.c — unit tests for the compiled-program cache (.bxc).
 *
 * Build/run: make test-bxcache
 *
 * Checks:
 *   - AST serialize -> load round trip is lossless: compiling the reloaded
 *     AST yields byte-identical bytecode, constant pools (including nested
 *     function chunks), source positions, names and JIT runner counts
 *   - re-saving a loaded AST produces the same cache bytes (deterministic)
 *   - source length/hash, format version, signature and payload hash are all
 *     enforced (any mismatch or truncation is a miss, never a crash)
 *   - crafted payloads with a VALID header+hash (random bytes, mutated AST
 *     payloads, absurd nesting depth) are rejected or freeable without
 *     crashing (the loader never longjmps and never trusts lengths)
 *   - the cache can be disabled via BLOOMX_NO_CACHE / bxcache_set_enabled
 *   - cache path selection (BLOOMX_CACHE_DIR, default $HOME/.cache/bloomx)
 */
#include "bxcache.h"
#include "error.h"
#include "lexer.h"
#include "parser.h"
#include "value.h"
#include "env.h"
#include "vm.h"
#include "version.h"
#include "jit/jit_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>

/* Must match BXCACHE_FORMAT_VERSION in src/bxcache.c (crafted-file tests). */
#define BXCACHE_TEST_FORMAT_VERSION 4u

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_fail++; \
    } else { g_pass++; } \
} while (0)

static char g_dir[] = "/tmp/bx_bxcache_XXXXXX";
static const char *g_cdir = NULL;

static unsigned char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    unsigned char *buf = (unsigned char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = 0;
    if (out_len) *out_len = n;
    return buf;
}

static int write_file(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t n = fwrite(data, 1, len, f);
    int rc = fclose(f);
    return n == len && rc == 0;
}

/* ─── chunk comparison (bytecode identity after AST round trip) ────────────── */

static int chunk_equal(const Chunk *a, const Chunk *b, int depth) {
    if (depth > 64) return 0;
    if (a->count != b->count || a->const_count != b->const_count ||
        a->name_count != b->name_count)
        return 0;
    if (a->count > 0) {
        if (memcmp(a->code, b->code, (size_t)a->count) != 0) return 0;
        if (memcmp(a->lines, b->lines, (size_t)a->count * sizeof(int)) != 0) return 0;
        if (memcmp(a->cols, b->cols, (size_t)a->count * sizeof(int)) != 0) return 0;
    }
    for (int i = 0; i < a->name_count; i++)
        if (strcmp(a->names[i], b->names[i]) != 0) return 0;
    if (a->runner_count != b->runner_count) return 0;
    if (a->loop_runner_count != b->loop_runner_count) return 0;
    for (int i = 0; i < a->const_count; i++) {
        BloomValue x = a->consts[i], y = b->consts[i];
        if (x.type != y.type) return 0;
        switch (x.type) {
            case VAL_INT:
                if (x.i != y.i) return 0;
                break;
            case VAL_BOOL:
                if (x.b != y.b) return 0;
                break;
            case VAL_NONE:
                break;
            case VAL_FLOAT: {
                uint64_t bx, by;
                memcpy(&bx, &x.f, 8);
                memcpy(&by, &y.f, 8);
                if (bx != by) return 0;
                break;
            }
            case VAL_STR:
                if (strcmp(x.s, y.s) != 0) return 0;
                break;
            case VAL_FUNC:
                if (x.func.pcount != y.func.pcount) return 0;
                if (x.func.min_args != y.func.min_args) return 0;
                if (!x.func.chunk || !y.func.chunk) return 0;
                if (!chunk_equal(x.func.chunk, y.func.chunk, depth + 1)) return 0;
                if (!x.func.name != !y.func.name) return 0;
                if (x.func.name && strcmp(x.func.name, y.func.name) != 0) return 0;
                for (int k = 0; k < x.func.pcount; k++)
                    if (strcmp(x.func.param_names[k], y.func.param_names[k]) != 0)
                        return 0;
                break;
            default:
                return 0;
        }
    }
    return 1;
}

static ASTNode *parse_source(const char *src, Lexer **out_l, Parser **out_p) {
    Lexer *l = lexer_new(src);
    Parser *p = parser_new(l);
    ASTNode *ast = parser_parse(p);
    if (p->had_error) {
        parser_free(p); lexer_free(l);
        if (out_l) *out_l = NULL;
        if (out_p) *out_p = NULL;
        return NULL;
    }
    if (out_l) *out_l = l;
    if (out_p) *out_p = p;
    return ast;
}

/* ─── header crafting (mirrors bxcache.c's documented format) ──────────────── */

static uint64_t fnv1a64(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) { h ^= (uint64_t)p[i]; h *= 1099511628211ULL; }
    return h;
}

static void put_u32(unsigned char **p, uint32_t v) {
    for (int i = 0; i < 4; i++) *(*p)++ = (unsigned char)((v >> (8 * i)) & 0xFF);
}
static void put_u64(unsigned char **p, uint64_t v) {
    for (int i = 0; i < 8; i++) *(*p)++ = (unsigned char)((v >> (8 * i)) & 0xFF);
}

static void test_signature(char *out, size_t cap) {
    snprintf(out, cap, "bloomx=%s;fmt=%u;slot=%d;jit=%d;ptr=%u",
             BLOOMX_VERSION, BXCACHE_TEST_FORMAT_VERSION, (int)BLOOMX_SLOT_FASTPATH,
             (int)BLOOMX_JIT_FASTPATH, (unsigned)(sizeof(void *) * 8));
}

/* Build a cache file with a valid header for `payload` (arbitrary bytes). */
static unsigned char *craft_file(const char *src, const unsigned char *payload,
                                 size_t plen, size_t *out_len) {
    char sig[160];
    test_signature(sig, sizeof(sig));
    size_t slen = strlen(sig);
    size_t total = 4 + 4 + 4 + slen + 8 * 4 + plen;
    unsigned char *buf = (unsigned char *)malloc(total);
    if (!buf) return NULL;
    unsigned char *p = buf;
    memcpy(p, "BXBX", 4); p += 4;
    put_u32(&p, BXCACHE_TEST_FORMAT_VERSION);
    put_u32(&p, (uint32_t)slen);
    memcpy(p, sig, slen); p += slen;
    put_u64(&p, (uint64_t)strlen(src));
    put_u64(&p, fnv1a64(src, strlen(src)));
    put_u64(&p, (uint64_t)plen);
    put_u64(&p, fnv1a64(payload, plen));
    if (plen) memcpy(p, payload, plen);
    *out_len = total;
    return buf;
}

/* One AST node header with no strings and no params. */
static void put_node(unsigned char **p, uint32_t type, uint32_t children) {
    *(*p)++ = 1;
    put_u32(p, type);
    *(*p)++ = 0;         /* flags */
    put_u32(p, 0);       /* line */
    put_u32(p, 0);       /* col */
    put_u64(p, 0);       /* int_val */
    put_u64(p, 0);       /* float bits */
    put_u32(p, 0);       /* bool_val */
    for (int i = 0; i < 4; i++) put_u32(p, 0xFFFFFFFFu); /* 4 strings */
    put_u32(p, children);
    put_u32(p, 0);       /* param_count */
}

/* ─── tests ────────────────────────────────────────────────────────────────── */

static const char *k_corpus[] = {
    "examples/01-basic/default_params.bx",
    "examples/01-basic/switch_mixed_types.bx",
    "examples/01-basic/loops.bx",
    "examples/01-basic/functions.bx",
    "examples/02-data/arrays.bx",
    "examples/02-data/test_map.bx",
    "examples/02-data/test_const_pool.bx",
    "examples/03-stdlib/mathlib.bx",
    "examples/05-torture/test_jit_loop_float.bx",
    "examples/05-torture/torture_long_tokens.bx",
    "stdlib/str.bx",
    "stdlib/list.bx",
    "stdlib/math.bx",
    NULL,
};

static const char k_src[] =
    "func add(a: int, b: int = 2) -> int: [ <~ a + b ]\n"
    "letx t: 0\n"
    "cycle 4: [\n"
    "    t = t + add(3)\n"
    "]\n"
    "write(t)\n";

static void test_corpus_roundtrip(void) {
    int ran = 0;
    for (int i = 0; k_corpus[i]; i++) {
        size_t slen = 0;
        unsigned char *raw = read_file(k_corpus[i], &slen);
        if (!raw) continue;             /* corpus optional if run elsewhere */
        ran++;
        char *src = (char *)raw;
        Lexer *l = NULL; Parser *p = NULL;
        ASTNode *ast = parse_source(src, &l, &p);
        CHECK(ast != NULL);
        if (!ast) { free(raw); continue; }

        Chunk ca; chunk_init(&ca);
        compile_ast(ast, &ca);

        char id1[512], id2[512], path1[1200], path2[1200];
        snprintf(id1, sizeof(id1), "/bxcache_test/corpus_%d_a.bx", i);
        snprintf(id2, sizeof(id2), "/bxcache_test/corpus_%d_b.bx", i);
        CHECK(bxcache_save(id1, src, slen, ast) == 1);
        CHECK(bxcache_path_for(id1, path1, sizeof(path1)) == 1);
        ASTNode *loaded = bxcache_load(id1, src, slen);
        CHECK(loaded != NULL);
        if (loaded) {
            Chunk cb; chunk_init(&cb);
            compile_ast(loaded, &cb);
            CHECK(chunk_equal(&ca, &cb, 0));
            CHECK(bxcache_save(id2, src, slen, loaded) == 1);
            CHECK(bxcache_path_for(id2, path2, sizeof(path2)) == 1);
            size_t l1 = 0, l2 = 0;
            unsigned char *b1 = read_file(path1, &l1);
            unsigned char *b2 = read_file(path2, &l2);
            CHECK(b1 && b2 && l1 == l2 && memcmp(b1, b2, l1) == 0);
            free(b1); free(b2);
            chunk_free(&cb);
            ast_free(loaded);
        }
        chunk_free(&ca);
        ast_free(ast); parser_free(p); lexer_free(l); free(raw);
    }
    /* Running from bloomx/ the example corpus must exist. */
    CHECK(ran >= (int)(sizeof(k_corpus) / sizeof(k_corpus[0])) - 1);
}

static void test_source_validation(void) {
    char id[256];
    snprintf(id, sizeof(id), "/bxcache_test/validate_%ld.bx", (long)getpid());
    size_t slen = strlen(k_src);
    Lexer *l = NULL; Parser *p = NULL;
    ASTNode *ast = parse_source(k_src, &l, &p);
    CHECK(ast != NULL);
    CHECK(bxcache_save(id, k_src, slen, ast) == 1);
    ASTNode *ok = bxcache_load(id, k_src, slen);
    CHECK(ok != NULL);
    if (ok) ast_free(ok);

    /* Different content, same length → miss. */
    char *mod = (char *)malloc(slen + 1);
    memcpy(mod, k_src, slen + 1);
    mod[0] = ' ';  /* still same length */
    CHECK(bxcache_load(id, mod, slen) == NULL);

    /* Same content, shorter length → miss. */
    CHECK(bxcache_load(id, k_src, slen - 1) == NULL);
    /* Extra trailing byte in the source → miss. */
    char *longer = (char *)malloc(slen + 2);
    memcpy(longer, k_src, slen);
    longer[slen] = '\n'; longer[slen + 1] = '\0';
    CHECK(bxcache_load(id, longer, slen + 1) == NULL);

    /* Unknown identity → miss. */
    CHECK(bxcache_load("/bxcache_test/never_saved.bx", k_src, slen) == NULL);

    /* Disabled by environment or runtime switch. */
    setenv("BLOOMX_NO_CACHE", "1", 1);
    CHECK(bxcache_enabled() == 0);
    CHECK(bxcache_load(id, k_src, slen) == NULL);
    CHECK(bxcache_save(id, k_src, slen, ast) == 0);
    unsetenv("BLOOMX_NO_CACHE");
    CHECK(bxcache_enabled() == 1);
    bxcache_set_enabled(0);
    CHECK(bxcache_enabled() == 0);
    CHECK(bxcache_load(id, k_src, slen) == NULL);
    CHECK(bxcache_save(id, k_src, slen, ast) == 0);
    bxcache_set_enabled(1);

    /* bxcache_save refuses NULL inputs; load refuses NULL inputs. */
    CHECK(bxcache_save(NULL, k_src, slen, ast) == 0);
    CHECK(bxcache_save(id, NULL, slen, ast) == 0);
    CHECK(bxcache_save(id, k_src, slen, NULL) == 0);
    CHECK(bxcache_load(NULL, k_src, slen) == NULL);
    CHECK(bxcache_load(id, NULL, slen) == NULL);

    free(mod); free(longer);
    ast_free(ast); parser_free(p); lexer_free(l);
}

static void test_corruption(void) {
    char id[256], path[1200];
    snprintf(id, sizeof(id), "/bxcache_test/corrupt_%ld.bx", (long)getpid());
    size_t slen = strlen(k_src);
    Lexer *l = NULL; Parser *p = NULL;
    ASTNode *ast = parse_source(k_src, &l, &p);
    CHECK(ast != NULL);
    CHECK(bxcache_save(id, k_src, slen, ast) == 1);
    CHECK(bxcache_path_for(id, path, sizeof(path)) == 1);

    size_t orig_len = 0;
    unsigned char *orig = read_file(path, &orig_len);
    CHECK(orig != NULL && orig_len > 48);
    if (!orig) { ast_free(ast); parser_free(p); lexer_free(l); return; }

    /* Truncations at interesting and arbitrary points. */
    size_t cuts[] = { 0, 1, 3, 4, 7, 8, 12, 16, 24, 47, 48, 63, 64,
                      orig_len / 3, orig_len / 2, orig_len - 1 };
    for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
        if (cuts[i] >= orig_len) continue;
        write_file(path, orig, cuts[i]);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
    }

    /* Single-byte corruption at the start, middle of header, payload start,
       payload middle and very end. */
    size_t pos[] = { 0, 3, 4, 8, 12, 20, 40, orig_len / 2, orig_len - 1 };
    for (size_t i = 0; i < sizeof(pos) / sizeof(pos[0]); i++) {
        if (pos[i] >= orig_len) continue;
        unsigned char *bad = (unsigned char *)malloc(orig_len);
        memcpy(bad, orig, orig_len);
        bad[pos[i]] ^= 0x5A;
        write_file(path, bad, orig_len);
        free(bad);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
    }

    /* Trailing junk. */
    unsigned char *junk = (unsigned char *)malloc(orig_len + 1);
    memcpy(junk, orig, orig_len);
    junk[orig_len] = 0x42;
    write_file(path, junk, orig_len + 1);
    free(junk);
    CHECK(bxcache_load(id, k_src, slen) == NULL);

    /* Garbage file. */
    unsigned char garbage[97];
    for (size_t i = 0; i < sizeof(garbage); i++) garbage[i] = (unsigned char)(i * 37 + 11);
    write_file(path, garbage, sizeof(garbage));
    CHECK(bxcache_load(id, k_src, slen) == NULL);

    /* Restoring a valid entry works again after all that. */
    CHECK(bxcache_save(id, k_src, slen, ast) == 1);
    ASTNode *ok = bxcache_load(id, k_src, slen);
    CHECK(ok != NULL);
    if (ok) ast_free(ok);

    free(orig);
    ast_free(ast); parser_free(p); lexer_free(l);
}

static void test_crafted_payloads(void) {
    char id[256], path[1200];
    snprintf(id, sizeof(id), "/bxcache_test/crafted_%ld.bx", (long)getpid());
    size_t slen = strlen(k_src);
    CHECK(bxcache_path_for(id, path, sizeof(path)) == 1);

    unsigned long long rng = 0x9E3779B97F4A7C15ULL;
    int accepted = 0;
    for (int iter = 0; iter < 400; iter++) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        size_t plen = (size_t)(rng % 96);
        unsigned char *payload = (unsigned char *)malloc(plen ? plen : 1);
        for (size_t i = 0; i < plen; i++) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            payload[i] = (unsigned char)(rng & 0xFF);
        }
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, plen, &flen);
        CHECK(file != NULL);
        if (file) {
            write_file(path, file, flen);
            ASTNode *a = bxcache_load(id, k_src, slen);
            if (a) { accepted++; ast_free(a); }
            free(file);
        }
        free(payload);
    }
    /* Random bytes occasionally form a single valid node; that is fine as
       long as they are safe to free.  The vast majority must be rejected. */
    CHECK(accepted < 40);

    /* Absurd nesting depth: 6000 nested nodes (limit is 4096) with valid hash. */
    {
        size_t per = 66;
        size_t count = 6000;
        size_t plen = count * per + 1;
        unsigned char *payload = (unsigned char *)malloc(plen);
        unsigned char *p = payload;
        for (size_t i = 0; i < count; i++) put_node(&p, 0 /*NODE_PROGRAM*/, 1);
        *p++ = 0; /* leaf NULL */
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
        free(payload);
    }

    /* A hand-built valid single node must load, proving the crafted-header
       path itself is right (NodeType 0 = NODE_PROGRAM, no children). */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0 /*NODE_PROGRAM*/, 0);
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        ASTNode *a = bxcache_load(id, k_src, slen);
        CHECK(a != NULL && a->type == NODE_PROGRAM && a->child_count == 0);
        if (a) ast_free(a);
        free(file);
    }

    /* A child count past the cap is rejected without allocating. */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0, 4000001u);
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
    }

    /* Unknown node type is rejected. */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0xFFFFu, 0);
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
    }

    /* Wrong format version in the header is rejected. */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0, 0);
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        file[4] = (unsigned char)((BXCACHE_TEST_FORMAT_VERSION + 1) & 0xFF);  /* wrong format version */
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
    }

    /* Child count below the global cap but larger than the bytes left in
       the payload: rejected before the children array is allocated. */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0, 5000);
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
    }

    /* Same for param_count: each param needs at least 9 payload bytes. */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0, 0);
        p -= 4;
        put_u32(&p, 5000);
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
    }

    /* Param with a NULL name is invalid (parser never produces one). */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0, 0);
        p -= 4;
        put_u32(&p, 1);
        put_u32(&p, 0xFFFFFFFFu); /* NULL param name */
        put_u32(&p, 0xFFFFFFFFu); /* NULL param type */
        *p++ = 0;                 /* no default */
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        CHECK(bxcache_load(id, k_src, slen) == NULL);
        free(file);
    }

    /* Valid param with a name, NULL type (untyped) and no default loads. */
    {
        unsigned char payload[128];
        unsigned char *p = payload;
        put_node(&p, 0, 0);
        p -= 4;
        put_u32(&p, 1);
        put_u32(&p, 1); *p++ = 'a';
        put_u32(&p, 0xFFFFFFFFu); /* NULL param type is allowed */
        *p++ = 0;
        size_t used = (size_t)(p - payload);
        size_t flen = 0;
        unsigned char *file = craft_file(k_src, payload, used, &flen);
        write_file(path, file, flen);
        ASTNode *a = bxcache_load(id, k_src, slen);
        CHECK(a != NULL && a->param_count == 1 && a->param_names &&
              a->param_names[0] && strcmp(a->param_names[0], "a") == 0 &&
              a->param_types && a->param_types[0] == NULL);
        if (a) ast_free(a);
        free(file);
    }
}

static void test_paths(void) {
    char p1[1200], p2[1200];
    CHECK(bxcache_path_for("/bxcache_test/alpha.bx", p1, sizeof(p1)) == 1);
    CHECK(bxcache_path_for("/bxcache_test/alpha.bx", p2, sizeof(p2)) == 1);
    CHECK(strcmp(p1, p2) == 0);
    CHECK(strncmp(p1, g_cdir, strlen(g_cdir)) == 0);
    CHECK(strstr(p1, "/alpha.bx-") != NULL);
    CHECK(strlen(p1) > 4 && strcmp(p1 + strlen(p1) - 4, ".bxc") == 0);
    CHECK(bxcache_path_for("/bxcache_test/beta.bx", p2, sizeof(p2)) == 1);
    CHECK(strcmp(p1, p2) != 0);

    /* Weird characters are sanitized in the readable prefix. */
    CHECK(bxcache_path_for("/bxcache_test/we ird*name", p2, sizeof(p2)) == 1);
    CHECK(strstr(p2, "we_ird_name-") != NULL);

    /* Default directory: $HOME/.cache/bloomx when BLOOMX_CACHE_DIR is unset. */
    char home[512];
    snprintf(home, sizeof(home), "%s/home_default", g_dir);
    mkdir(home, 0700);
    unsetenv("BLOOMX_CACHE_DIR");
    unsetenv("XDG_CACHE_HOME");
    setenv("HOME", home, 1);
    CHECK(bxcache_path_for("/bxcache_test/alpha.bx", p1, sizeof(p1)) == 1);
    CHECK(strncmp(p1, home, strlen(home)) == 0);
    CHECK(strstr(p1, "/.cache/bloomx/") != NULL);
    setenv("XDG_CACHE_HOME", "/tmp/bx_xdg_cache_test", 1);
    CHECK(bxcache_path_for("/bxcache_test/alpha.bx", p1, sizeof(p1)) == 1);
    CHECK(strncmp(p1, "/tmp/bx_xdg_cache_test/bloomx/", 29) == 0);
    unsetenv("XDG_CACHE_HOME");
    setenv("BLOOMX_CACHE_DIR", g_cdir, 1);

    CHECK(bxcache_path_for(NULL, p1, sizeof(p1)) == 0);
    CHECK(bxcache_path_for("", p1, sizeof(p1)) == 0);
    CHECK(bxcache_path_for("/x.bx", p1, 4) == 0);
}

int main(void) {
    if (!mkdtemp(g_dir)) { printf("bxcache_test: mkdtemp failed\n"); return 1; }
    g_cdir = g_dir;
    setenv("BLOOMX_CACHE_DIR", g_dir, 1);
    unsetenv("BLOOMX_NO_CACHE");
    unsetenv("BLOOMX_CACHE_DEBUG");
    bxcache_set_enabled(1);

    test_corpus_roundtrip();
    test_source_validation();
    test_corruption();
    test_crafted_payloads();
    test_paths();

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    if (system(cmd) != 0) { /* best effort */ }

    printf("bxcache_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
