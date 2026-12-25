/*
 * tools/embed_test.c — C host test for the embedding experiment.
 *
 * Links against libbloomx.a and behaves like a small game / server host:
 * create instances, load scripts, call functions, get/set variables, handle
 * errors, intercept exit, and check that two instances are isolated.
 *
 * Build + run: make test-embed
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>

#include "../src/embed.h"

static int g_pass = 0, g_fail = 0;
static char g_tmpdir[256] = {0};

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("    FAIL %s:%d: %s\n", __func__, __LINE__, #cond); \
        ok = 0; \
    } \
} while (0)

/* ── 1. basic: call, result types, state across calls, get/set ───────────── */

static int t_basic(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    static const char *src =
        "letx counter: 0\n"
        "func add(a, b) -> any: [\n"
        "    <~ a + b\n"
        "]\n"
        "func hit(dmg, id) -> any: [\n"
        "    counter = counter + dmg\n"
        "    <~ counter\n"
        "]\n"
        "func describe(who) -> str: [\n"
        "    <~ \"hi \" + who\n"
        "]\n"
        "func is_on() -> bool: [\n"
        "    <~ true\n"
        "]\n"
        "func half() -> float: [\n"
        "    <~ 3.5\n"
        "]\n"
        "func noop(): [\n"
        "    counter = counter\n"
        "]\n"
        "func sum_list() -> any: [\n"
        "    letx xs: /[1, 2, 3, 4, 5]\n"
        "    letx total: 0\n"
        "    cycle each i, x in xs: [\n"
        "        total = total + x\n"
        "    ]\n"
        "    <~ total\n"
        "]\n";

    int st = bloomx_load_source(in, src, "basic");
    CHECK(st == BX_OK);
    if (st != BX_OK) {
        printf("    load error: %s\n", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return 0;
    }

    BxValue a[2] = { bxv_int(2), bxv_int(3) };
    BxValue r = bxv_none();

    CHECK(bloomx_call(in, "add", 2, a, &r) == BX_OK);
    CHECK(r.type == BX_INT && r.v.i == 5);

    /* state persists between calls */
    a[0] = bxv_int(5); a[1] = bxv_int(1);
    CHECK(bloomx_call(in, "hit", 2, a, &r) == BX_OK && r.v.i == 5);
    a[0] = bxv_int(2);
    CHECK(bloomx_call(in, "hit", 2, a, &r) == BX_OK && r.v.i == 7);

    /* get / set variables directly */
    BxValue v;
    CHECK(bloomx_get(in, "counter", &v) == BX_OK && v.type == BX_INT && v.v.i == 7);
    BxValue hundred = bxv_int(100);
    CHECK(bloomx_set(in, "counter", &hundred) == BX_OK);
    CHECK(bloomx_get(in, "counter", &v) == BX_OK && v.v.i == 100);
    a[0] = bxv_int(1);
    CHECK(bloomx_call(in, "hit", 2, a, &r) == BX_OK && r.v.i == 101);

    /* strings copy in and out */
    BxValue s = bxv_str("kuro");
    CHECK(bloomx_call(in, "describe", 1, &s, &r) == BX_OK &&
          r.type == BX_STR && strcmp(r.v.s, "hi kuro") == 0);
    CHECK(bloomx_set(in, "who", &s) == BX_OK);
    CHECK(bloomx_get(in, "who", &v) == BX_OK &&
          v.type == BX_STR && strcmp(v.v.s, "kuro") == 0);

    /* bool / float / none */
    CHECK(bloomx_call(in, "is_on", 0, NULL, &r) == BX_OK && r.type == BX_BOOL && r.v.i == 1);
    CHECK(bloomx_call(in, "half", 0, NULL, &r) == BX_OK && r.type == BX_FLOAT && r.v.f == 3.5);
    CHECK(bloomx_call(in, "noop", 0, NULL, &r) == BX_OK && r.type == BX_NONE);
    CHECK(bloomx_call(in, "noop", 0, NULL, NULL) == BX_OK);   /* result not wanted */

    /* a loop over a list runs through the VM/JIT path inside the instance */
    CHECK(bloomx_call(in, "sum_list", 0, NULL, &r) == BX_OK && r.v.i == 15);

    /* floats and bools as arguments */
    static const char *src2 =
        "func echo_f(x) -> any: [\n    <~ x\n]\n"
        "func flip(b) -> any: [\n    <~ not b\n]\n";
    CHECK(bloomx_load_source(in, src2, "more") == BX_OK);
    BxValue f = bxv_float(1.25);
    CHECK(bloomx_call(in, "echo_f", 1, &f, &r) == BX_OK && r.type == BX_FLOAT && r.v.f == 1.25);
    BxValue b = bxv_bool(1);
    CHECK(bloomx_call(in, "flip", 1, &b, &r) == BX_OK && r.type == BX_BOOL && r.v.i == 0);

    bloomx_destroy(in);
    return ok;
}

/* ── 2. isolation: two instances share nothing ───────────────────────────── */

static int t_isolation(void) {
    int ok = 1;
    static const char *src =
        "letx counter: 0\n"
        "func hit() -> any: [\n"
        "    counter = counter + 1\n"
        "    <~ counter\n"
        "]\n";

    BloomXInstance *a = bloomx_create(NULL);
    BloomXInstance *b = bloomx_create(NULL);
    CHECK(a && b);
    if (!a || !b) { bloomx_destroy(a); bloomx_destroy(b); return 0; }

    CHECK(bloomx_load_source(a, src, "iso") == BX_OK);
    CHECK(bloomx_load_source(b, src, "iso") == BX_OK);

    BxValue r, v;
    CHECK(bloomx_call(a, "hit", 0, NULL, &r) == BX_OK && r.v.i == 1);
    CHECK(bloomx_call(a, "hit", 0, NULL, &r) == BX_OK && r.v.i == 2);
    CHECK(bloomx_get(b, "counter", &v) == BX_OK && v.v.i == 0);   /* b untouched */
    CHECK(bloomx_call(b, "hit", 0, NULL, &r) == BX_OK && r.v.i == 1);
    CHECK(bloomx_get(a, "counter", &v) == BX_OK && v.v.i == 2);

    /* a name that exists only in a is not visible in b */
    CHECK(bloomx_set(a, "only_a", &(BxValue){ .type = BX_INT, .v.i = 9 }) == BX_OK);
    CHECK(bloomx_get(a, "only_a", &v) == BX_OK && v.v.i == 9);
    CHECK(bloomx_get(b, "only_a", &v) == BX_ERR_ARGUMENT);
    CHECK(bloomx_load_source(a, "func special() -> any: [\n    <~ 77\n]\n", "a2") == BX_OK);
    CHECK(bloomx_call(b, "special", 0, NULL, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(a, "special", 0, NULL, &r) == BX_OK && r.v.i == 77);

    /* destroying a leaves b fully working */
    bloomx_destroy(a);
    CHECK(bloomx_call(b, "hit", 0, NULL, &r) == BX_OK && r.v.i == 2);
    bloomx_destroy(b);
    return ok;
}

/* ── 3. modules: `resonate` cache is per instance ────────────────────────── */

static int write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t n = strlen(text);
    int ok = fwrite(text, 1, n, f) == n;
    fclose(f);
    return ok;
}

static int t_modules(void) {
    int ok = 1;
    char shared[512], mainp[512];
    snprintf(shared, sizeof shared, "%s/shared.bx", g_tmpdir);
    snprintf(mainp,  sizeof mainp,  "%s/main.bx",   g_tmpdir);

    CHECK(write_file(shared,
        "letx hits: 0\n"
        "func bump() -> any: [\n"
        "    hits = hits + 1\n"
        "    <~ hits\n"
        "]\n"));
    CHECK(write_file(mainp,
        "resonate \"shared.bx\" as m\n"
        "func bump2() -> any: [\n"
        "    <~ m.bump()\n"
        "]\n"));

    BloomXInstance *a = bloomx_create(NULL);
    BloomXInstance *b = bloomx_create(NULL);
    CHECK(a && b);
    if (!a || !b) { bloomx_destroy(a); bloomx_destroy(b); return 0; }

    int sa = bloomx_load_file(a, mainp);
    int sb = bloomx_load_file(b, mainp);
    CHECK(sa == BX_OK);
    CHECK(sb == BX_OK);
    if (sa != BX_OK) printf("    load a error: %s\n", bloomx_last_error(a, NULL, NULL));
    if (sb != BX_OK) printf("    load b error: %s\n", bloomx_last_error(b, NULL, NULL));

    if (sa == BX_OK && sb == BX_OK) {
        BxValue r;
        CHECK(bloomx_call(a, "bump2", 0, NULL, &r) == BX_OK && r.v.i == 1);
        CHECK(bloomx_call(a, "bump2", 0, NULL, &r) == BX_OK && r.v.i == 2);
        /* would be 3 if the module cache were shared process-wide */
        CHECK(bloomx_call(b, "bump2", 0, NULL, &r) == BX_OK && r.v.i == 1);
        CHECK(bloomx_call(a, "bump2", 0, NULL, &r) == BX_OK && r.v.i == 3);
    }
    bloomx_destroy(a);
    bloomx_destroy(b);

    /* stdlib resolve from the instance's stdlib path (BLOOMX_STDLIB in the
       test environment; set explicitly here so the test is self-contained) */
    BloomXInstance *c = bloomx_create(getenv("BLOOMX_STDLIB"));
    CHECK(c != NULL);
    if (c) {
        int st = bloomx_load_source(c,
            "resonate math\n"
            "func sqsum(x, y) -> any: [\n"
            "    <~ sq(x) + sq(y)\n"
            "]\n", "stdlib_test");
        CHECK(st == BX_OK);
        if (st != BX_OK) printf("    stdlib load error: %s\n", bloomx_last_error(c, NULL, NULL));
        else {
            BxValue a2[2] = { bxv_float(3.0), bxv_float(4.0) }, r;
            CHECK(bloomx_call(c, "sqsum", 2, a2, &r) == BX_OK &&
                  r.type == BX_FLOAT && r.v.f == 25.0);
        }
        bloomx_destroy(c);
    }
    return ok;
}

/* ── 4. errors: captured, not fatal, instance stays usable ───────────────── */

static int t_errors(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    /* syntax error on load */
    int line = -1, col = -1;
    int st = bloomx_load_source(in, "func broken(: [\n", "bad");
    CHECK(st == BX_ERR_RUNTIME);
    const char *msg = bloomx_last_error(in, &line, &col);
    CHECK(msg && msg[0] != '\0');
    CHECK(line > 0);
    CHECK(strcmp(bloomx_error_code(in), "E100") == 0);

    /* instance still fine after the failed load */
    CHECK(bloomx_load_source(in, "func ok42() -> any: [\n    <~ 42\n]\n", "good") == BX_OK);
    BxValue r;
    CHECK(bloomx_call(in, "ok42", 0, NULL, &r) == BX_OK && r.v.i == 42);

    static const char *src =
        "func id(x) -> any: [\n"
        "    <~ x\n"
        "]\n"
        "func boom() -> any: [\n"
        "    assert(false, \"kaboom\")\n"
        "    <~ 1\n"
        "]\n"
        "func returns_list() -> any: [\n"
        "    <~ /[1, 2]\n"
        "]\n"
        "func forever(x) -> any: [\n"
        "    <~ forever(x + 1)\n"
        "]\n";
    CHECK(bloomx_load_source(in, src, "errs") == BX_OK);

    /* runtime error is reported with message + location */
    st = bloomx_call(in, "boom", 0, NULL, &r);
    CHECK(st == BX_ERR_RUNTIME);
    msg = bloomx_last_error(in, &line, &col);
    CHECK(msg && strstr(msg, "kaboom") != NULL);
    CHECK(line == 5);
    CHECK(strcmp(bloomx_error_code(in), "E300") == 0);

    /* ... and the instance keeps working */
    CHECK(bloomx_call(in, "ok42", 0, NULL, &r) == BX_OK && r.v.i == 42);

    /* a list result crosses as a read-only BX_LIST view (round 4, item 3) */
    st = bloomx_call(in, "returns_list", 0, NULL, &r);
    CHECK(st == BX_OK && r.type == BX_LIST);
    {
        int64_t ln = -1;
        BxValue le;
        CHECK(bloomx_list_len(in, r, &ln) == BX_OK && ln == 2);
        CHECK(bloomx_list_get(in, r, 1, &le) == BX_OK && le.type == BX_INT && le.v.i == 2);
    }

    /* deep recursion error unwinds cleanly and the instance still works */
    st = bloomx_call(in, "forever", 1, (BxValue[]){ bxv_int(1) }, &r);
    CHECK(st == BX_ERR_RUNTIME);
    CHECK(bloomx_last_error(in, NULL, NULL)[0] != '\0');
    CHECK(bloomx_call(in, "ok42", 0, NULL, &r) == BX_OK && r.v.i == 42);

    /* host mistakes */
    CHECK(bloomx_call(in, "no_such_fn", 0, NULL, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_last_error(in, NULL, NULL)[0] != '\0');
    CHECK(bloomx_call(in, "id", 0, NULL, &r) == BX_ERR_ARGUMENT);       /* arity */
    CHECK(bloomx_call(in, "id", 2, (BxValue[]){ bxv_int(1), bxv_int(2) }, &r) == BX_ERR_ARGUMENT);
    BxValue bad = { .type = (BxType)99, .v = { .i = 0 } };
    CHECK(bloomx_call(in, "id", 1, &bad, &r) == BX_ERR_TYPE);
    BxValue v;
    CHECK(bloomx_get(in, "missing_var", &v) == BX_ERR_ARGUMENT);
    CHECK(bloomx_set(in, "x", &bad) == BX_ERR_TYPE);
    CHECK(bloomx_call(in, NULL, 0, NULL, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(NULL, "id", 0, NULL, &r) == BX_ERR_ARGUMENT);

    /* calling a variable that is not a function is rejected */
    CHECK(bloomx_set(in, "notafn", &(BxValue){ .type = BX_INT, .v.i = 3 }) == BX_OK);
    CHECK(bloomx_call(in, "notafn", 0, NULL, &r) == BX_ERR_ARGUMENT);

    bloomx_destroy(in);
    return ok;
}

/* ── 5. exit interception: </> and exit(code) do not end the process ─────── */

static int t_exit(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    static const char *src =
        "letx after: 0\n"
        "func quit7(): [\n"
        "    exit(7)\n"
        "]\n"
        "func quit0(): [\n"
        "    </>\n"
        "]\n"
        "func touch() -> any: [\n"
        "    after = after + 1\n"
        "    <~ after\n"
        "]\n";
    CHECK(bloomx_load_source(in, src, "exit") == BX_OK);

    BxValue r;
    CHECK(bloomx_call(in, "quit7", 0, NULL, &r) == BX_ERR_EXIT);
    CHECK(bloomx_exit_code(in) == 7);
    CHECK(bloomx_last_error(in, NULL, NULL)[0] != '\0');

    CHECK(bloomx_call(in, "quit0", 0, NULL, &r) == BX_ERR_EXIT);
    CHECK(bloomx_exit_code(in) == 0);

    /* the instance survives an intercepted exit */
    CHECK(bloomx_call(in, "touch", 0, NULL, &r) == BX_OK && r.v.i == 1);

    /* exit during load is intercepted too */
    int st = bloomx_load_source(in, "exit(3)\n", "exit_load");
    CHECK(st == BX_ERR_EXIT);
    CHECK(bloomx_exit_code(in) == 3);
    CHECK(bloomx_call(in, "touch", 0, NULL, &r) == BX_OK && r.v.i == 2);

    bloomx_destroy(in);
    return ok;
}

/* ── 6. host functions passed in via bloomx_set are callable from scripts ── */

static int t_callback_value(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    /* host injects a function value before the script is loaded: the script
       can call it like any other function, and it closes over the instance's
       own env. */
    CHECK(bloomx_set(in, "STEP", &(BxValue){ .type = BX_INT, .v.i = 5 }) == BX_OK);
    static const char *src =
        "func advance(x) -> any: [\n"
        "    <~ x + STEP\n"
        "]\n";
    CHECK(bloomx_load_source(in, src, "use_pre_set") == BX_OK);
    BxValue r;
    CHECK(bloomx_call(in, "advance", 1, (BxValue[]){ bxv_int(10) }, &r) == BX_OK && r.v.i == 15);
    CHECK(bloomx_set(in, "STEP", &(BxValue){ .type = BX_INT, .v.i = 50 }) == BX_OK);
    CHECK(bloomx_call(in, "advance", 1, (BxValue[]){ bxv_int(10) }, &r) == BX_OK && r.v.i == 60);

    bloomx_destroy(in);
    return ok;
}

/* ── main: temp dir, run all tests, summary line ─────────────────────────── */

#define RUN(t) do { \
    int r_ = t(); \
    if (r_) { g_pass++; printf("PASS  %s\n", #t); } \
    else    { g_fail++; printf("FAIL  %s\n", #t); } \
} while (0)

/* ── 7. host functions: script calls C, C calls back into the script ─────── */

typedef struct {
    long long calls;
    char      buf[256];
    BloomXInstance *in;
} HostState;

static int h_add(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    if (argc != 2 || argv[0].type != BX_INT || argv[1].type != BX_INT)
        return bloomx_error(in, "host_add wants two ints");
    *ret = bxv_int(argv[0].v.i + argv[1].v.i);
    return 0;
}

static int h_add_plus100(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    if (argc != 2 || argv[0].type != BX_INT || argv[1].type != BX_INT)
        return bloomx_error(in, "host_add wants two ints");
    *ret = bxv_int(argv[0].v.i + argv[1].v.i + 100);
    return 0;
}

static int h_concat(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    if (argc != 2 || argv[0].type != BX_STR || argv[1].type != BX_STR)
        return bloomx_error(in, "host_concat wants two strings");
    snprintf(st->buf, sizeof st->buf, "%s+%s", argv[0].v.s, argv[1].v.s);
    *ret = bxv_str(st->buf);          /* copied by the bridge before we return */
    return 0;
}

static int h_make_handle(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argv;
    if (argc != 0) return bloomx_error(in, "host_make_handle wants no arguments");
    *ret = bxv_handle(42);
    return 0;
}

static int h_kinds(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    int mask = 0;
    if (argc == 4) {
        if (argv[0].type == BX_FLOAT && argv[0].v.f == 1.5) mask |= 1;
        if (argv[1].type == BX_BOOL  && argv[1].v.i == 1)   mask |= 2;
        if (argv[2].type == BX_NONE)                         mask |= 4;
        if (argv[3].type == BX_HANDLE && argv[3].v.h == 42) mask |= 8;
    }
    *ret = bxv_int(mask);
    return 0;
}

static int h_count(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    (void)argv;
    *ret = bxv_int(argc);
    (void)in;
    return 0;
}

static int h_no_ret(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    (void)in; (void)argc; (void)argv; (void)ret;   /* *ret stays bxv_none() */
    st->calls++;
    return 0;
}

static int h_fail(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    (void)ud; (void)argc; (void)argv; (void)ret;
    return bloomx_error(in, "bad input");
}

static int h_plain_fail(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv; (void)ret;
    return -1;                                     /* nonzero without a message */
}

static int h_badret(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv;
    memset(ret, 0, sizeof *ret);
    ret->type = (BxType)77;
    return 0;
}

/* Re-entrant: calls a script function and writes a script variable while the
   script that called us is still on the VM stack. */
static int h_double_via(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    if (argc != 1 || argv[0].type != BX_INT)
        return bloomx_error(in, "host_double_via wants one int");
    BxValue a = bxv_int(argv[0].v.i), r;
    int s = bloomx_call(st->in, "double_it", 1, &a, &r);
    if (s != BX_OK) return bloomx_error(in, bloomx_last_error(st->in, NULL, NULL));
    BxValue seen = bxv_int(r.v.i);
    if (bloomx_set(st->in, "host_seen", &seen) != BX_OK)
        return bloomx_error(in, "nested bloomx_set failed");
    *ret = r;
    return 0;
}

/* Re-entrant + error swallowed: calls a failing script function, then succeeds. */
static int h_nested_bad(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    (void)argc; (void)argv;
    BxValue r;
    int s = bloomx_call(st->in, "boom", 0, NULL, &r);
    if (s != BX_ERR_RUNTIME) return bloomx_error(in, "expected nested runtime error");
    *ret = bxv_int(7);
    return 0;
}

/* Re-entrant + error forwarded with the nested message attached. */
static int h_nested_fail(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    (void)argc; (void)argv; (void)ret;
    BxValue r;
    bloomx_call(st->in, "boom", 0, NULL, &r);
    snprintf(st->buf, sizeof st->buf, "nested: %s", bloomx_last_error(st->in, NULL, NULL));
    return bloomx_error(in, st->buf);
}

/* Mutual recursion script → C → script → C ... */
static int h_bounce(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    if (argc != 1 || argv[0].type != BX_INT)
        return bloomx_error(in, "host_bounce wants one int");
    long long n = argv[0].v.i;
    if (n <= 0) { *ret = bxv_int(0); return 0; }
    BxValue a = bxv_int(n), r;
    if (bloomx_call(st->in, "bounce", 1, &a, &r) != BX_OK)
        return bloomx_error(in, bloomx_last_error(st->in, NULL, NULL));
    *ret = bxv_int(r.v.i + 1);
    return 0;
}

static int t_hostfn(void) {
    int ok = 1;
    HostState state;
    memset(&state, 0, sizeof state);
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    state.in = in;

    /* all registered before the script is loaded (visible to the compiler) */
    CHECK(bloomx_register(in, "host_add", h_add, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_concat", h_concat, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_make_handle", h_make_handle, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_kinds", h_kinds, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_count", h_count, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_no_ret", h_no_ret, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_fail", h_fail, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_plain_fail", h_plain_fail, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_badret", h_badret, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_double_via", h_double_via, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_nested_bad", h_nested_bad, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_nested_fail", h_nested_fail, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_bounce", h_bounce, &state) == BX_OK);

    static const char *src =
        "letx host_seen: 0\n"
        "func double_it(x) -> any: [\n"
        "    <~ x * 2\n"
        "]\n"
        "func boom() -> any: [\n"
        "    assert(false, \"deep boom\")\n"
        "    <~ 1\n"
        "]\n"
        "func add_via_host(x) -> any: [\n"
        "    <~ host_add(x, 5)\n"
        "]\n"
        "func concat_via_host(a, b) -> any: [\n"
        "    <~ host_concat(a, b)\n"
        "]\n"
        "func kinds() -> any: [\n"
        "    <~ host_kinds(1.5, true, none, host_make_handle())\n"
        "]\n"
        "func apply2(f, a, b) -> any: [\n"
        "    <~ f(a, b)\n"
        "]\n"
        "func via_alias(a, b) -> any: [\n"
        "    letx h: host_add\n"
        "    <~ h(a, b)\n"
        "]\n"
        "func call_fail() -> any: [\n"
        "    <~ host_fail()\n"
        "]\n"
        "func call_plain_fail() -> any: [\n"
        "    <~ host_plain_fail()\n"
        "]\n"
        "func safe_fail() -> any: [\n"
        "    try: [ <~ host_fail() ] catch e: [ <~ e ]\n"
        "]\n"
        "func safe_badret() -> any: [\n"
        "    try: [ <~ host_badret() ] catch e: [ <~ e ]\n"
        "]\n"
        "func safe_list_arg() -> any: [\n"
        "    try: [ <~ host_count(/[1, 2]) ] catch e: [ <~ e ]\n"
        "]\n"
        "func fn_arg() -> any: [\n"
        "    try: [ <~ host_count(host_add) ] catch e: [ <~ e ]\n"
        "]\n"
        "func safe_bad_arg() -> any: [\n"
        "    try: [ <~ host_add(\"x\", 2) ] catch e: [ <~ e ]\n"
        "]\n"
        "func safe_no_ret() -> any: [\n"
        "    letx v: 0\n"
        "    try: [ v = host_no_ret() ] catch e: [ <~ e ]\n"
        "    <~ type(v)\n"
        "]\n"
        "func reenter(x) -> any: [ <~ host_double_via(x) ]\n"
        "func nested_bad() -> any: [ <~ host_nested_bad() ]\n"
        "func nested_fail() -> any: [ <~ host_nested_fail() ]\n"
        "func bounce(n) -> any: [\n"
        "    switch n: [\n"
        "        case 0: [ <~ 0 ]\n"
        "        else: [ <~ host_bounce(n - 1) + 1 ]\n"
        "    ]\n"
        "]\n"
        "func kind_of_host() -> any: [ <~ type(host_add) ]\n"
        "func shown() -> any: [ <~ str(host_add) ]\n";
    int st = bloomx_load_source(in, src, "host");
    if (st != BX_OK) printf("    host load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r;

    /* script → C: int result, string result, all boundary types */
    CHECK(bloomx_call(in, "add_via_host", 1, (BxValue[]){ bxv_int(10) }, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 15);
    CHECK(state.calls == 1);
    CHECK(bloomx_call(in, "concat_via_host", 2, (BxValue[]){ bxv_str("ab"), bxv_str("cd") }, &r) == BX_OK &&
          r.type == BX_STR && strcmp(r.v.s, "ab+cd") == 0);
    CHECK(bloomx_call(in, "kinds", 0, NULL, &r) == BX_OK && r.type == BX_INT && r.v.i == 15);

    /* a function registered later is visible to scripts compiled later */
    CHECK(bloomx_register(in, "host_late", h_add_plus100, &state) == BX_OK);
    CHECK(bloomx_load_source(in, "func use_late() -> any: [ <~ host_late(2, 3) ]\n", "host2") == BX_OK);
    CHECK(bloomx_call(in, "use_late", 0, NULL, &r) == BX_OK && r.v.i == 105);

    /* first-class: passed to another function, stored in a local, typed & printed */
    CHECK(bloomx_load_source(in, "func use_apply() -> any: [ <~ apply2(host_add, 2, 3) ]\n", "host2") == BX_OK);
    CHECK(bloomx_call(in, "use_apply", 0, NULL, &r) == BX_OK && r.v.i == 5);
    CHECK(bloomx_call(in, "via_alias", 2, (BxValue[]){ bxv_int(4), bxv_int(6) }, &r) == BX_OK && r.v.i == 10);
    CHECK(bloomx_call(in, "kind_of_host", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strcmp(r.v.s, "func") == 0);
    CHECK(bloomx_call(in, "shown", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strcmp(r.v.s, "<function host_add>") == 0);

    /* errors raised by the callback: uncaught → BX_ERR_RUNTIME + E300 */
    st = bloomx_call(in, "call_fail", 0, NULL, &r);
    CHECK(st == BX_ERR_RUNTIME);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "bad input") != NULL);
    CHECK(strcmp(bloomx_error_code(in), "E300") == 0);
    st = bloomx_call(in, "call_plain_fail", 0, NULL, &r);
    CHECK(st == BX_ERR_RUNTIME);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "host function failed") != NULL);

    /* ... and catchable by try/catch in the script */
    CHECK(bloomx_call(in, "safe_fail", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strstr(r.v.s, "bad input") != NULL);
    CHECK(bloomx_call(in, "safe_badret", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strstr(r.v.s, "cannot produce") != NULL);
    /* lists and maps now cross into C as read-only views (round 4, item 3):
       the callback receives the list as a BX_LIST token, so host_count sees
       one argument and returns 1. */
    CHECK(bloomx_call(in, "safe_list_arg", 0, NULL, &r) == BX_OK && r.type == BX_INT &&
          r.v.i == 1);
    /* functions still stay in the script: passing one to a host function is
       rejected and the script can catch the error message */
    CHECK(bloomx_call(in, "fn_arg", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strstr(r.v.s, "func") != NULL && strstr(r.v.s, "argument 1") != NULL);
    CHECK(bloomx_call(in, "safe_bad_arg", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strstr(r.v.s, "two ints") != NULL);
    CHECK(bloomx_call(in, "safe_no_ret", 0, NULL, &r) == BX_OK && r.type == BX_STR &&
          strcmp(r.v.s, "none") == 0);

    /* re-entrancy: C callback calls bloomx_call / bloomx_set on its instance */
    st = bloomx_call(in, "reenter", 1, (BxValue[]){ bxv_int(21) }, &r);
    if (st != BX_OK) printf("    reenter error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 42);
    BxValue v;
    CHECK(bloomx_get(in, "host_seen", &v) == BX_OK && v.v.i == 42);

    /* nested script error swallowed by the host → outer call still succeeds */
    CHECK(bloomx_call(in, "nested_bad", 0, NULL, &r) == BX_OK && r.v.i == 7);
    /* nested script error forwarded by the host → outer call fails, message kept */
    st = bloomx_call(in, "nested_fail", 0, NULL, &r);
    CHECK(st == BX_ERR_RUNTIME);
    const char *m = bloomx_last_error(in, NULL, NULL);
    CHECK(strstr(m, "nested:") != NULL && strstr(m, "deep boom") != NULL);

    /* script → C → script → C ... 30 levels deep: bounce(n) = 2n-1 here */
    st = bloomx_call(in, "bounce", 1, (BxValue[]){ bxv_int(30) }, &r);
    if (st != BX_OK) printf("    bounce error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 59);

    /* a host function is not a script function for bloomx_call */
    CHECK(bloomx_call(in, "host_add", 2, (BxValue[]){ bxv_int(1), bxv_int(2) }, &r) == BX_ERR_ARGUMENT);

    /* re-registering a name replaces it; the old callback object is released */
    CHECK(bloomx_register(in, "host_add", h_add_plus100, &state) == BX_OK);
    CHECK(bloomx_call(in, "add_via_host", 1, (BxValue[]){ bxv_int(10) }, &r) == BX_OK && r.v.i == 115);
    CHECK(bloomx_call(in, "via_alias", 2, (BxValue[]){ bxv_int(4), bxv_int(6) }, &r) == BX_OK && r.v.i == 110);

    /* host API misuse */
    CHECK(bloomx_register(in, "x", NULL, NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_register(in, "", h_add, &state) == BX_ERR_ARGUMENT);
    CHECK(bloomx_register(NULL, "x", h_add, &state) == BX_ERR_ARGUMENT);
    CHECK(bloomx_error(NULL, "x") == 1);

    /* the instance is still healthy after all of the above */
    CHECK(bloomx_call(in, "double_it", 1, (BxValue[]){ bxv_int(5) }, &r) == BX_OK && r.v.i == 10);
    CHECK(bloomx_call(in, "add_via_host", 1, (BxValue[]){ bxv_int(1) }, &r) == BX_OK && r.v.i == 106);

    bloomx_destroy(in);
    return ok;
}

/* ── 8. call cache: repeated calls reuse a wrapper, and notice changes ────── */

/* Host callback used by t_call_cache: calls the script function "recur" on
   the same instance (same name + argc → the same cached wrapper as the outer
   call, which by then is already past pushing its arguments). */
static int h_reenter(BloomXInstance *h_in, void *ud, int argc, const BxValue *argv,
                     BxValue *ret) {
    (void)ud; (void)argc;
    BxValue rr = bxv_none();
    int s2 = bloomx_call(h_in, "recur", 1, (BxValue[]){ bxv_int(argv[0].v.i - 1) }, &rr);
    if (s2 != BX_OK) return bloomx_error(h_in, "nested recur failed");
    *ret = rr;
    return 0;
}

static int t_call_cache(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    /* a function with a default parameter is callable with 1 or 2 arguments:
       same name, two cache entries; plus redefinition of a global function */
    int st = bloomx_load_source(in,
        "func pick() -> int: [ <~ 1 ]\n"
        "func withdef(a, b = 10) -> int: [ <~ a * 100 + b ]\n"
        "func boom(x) -> int: [\n"
        "    try: [\n"
        "        assert(x != 0, \"zero\")\n"
        "    ] catch e: [ <~ -1 ]\n"
        "    <~ x\n"
        "]\n"
        "func other() -> int: [ <~ 3 ]\n"
        "func swap() -> int: [\n"
        "    pick = other\n"
        "    <~ pick()\n"
        "]\n", "cache1");
    CHECK(st == BX_OK);
    BxValue r = bxv_none();

    /* repeated calls on the same cached wrapper */
    for (int i = 0; i < 5; i++) {
        CHECK(bloomx_call(in, "pick", 0, NULL, &r) == BX_OK && r.v.i == 1);
    }

    /* same name, different argc (default parameter): two distinct entries */
    for (int i = 0; i < 4; i++) {
        CHECK(bloomx_call(in, "withdef", 1, (BxValue[]){ bxv_int(i) }, &r) == BX_OK &&
              r.v.i == i * 100 + 10);
        CHECK(bloomx_call(in, "withdef", 2, (BxValue[]){ bxv_int(i), bxv_int(7) }, &r) == BX_OK &&
              r.v.i == i * 100 + 7);
    }

    /* replacing the global function (script assignment) must not keep calling
       the old function through the cached wrapper */
    CHECK(bloomx_call(in, "swap", 0, NULL, &r) == BX_OK && r.v.i == 3);
    CHECK(bloomx_call(in, "pick", 0, NULL, &r) == BX_OK && r.v.i == 3);
    /* and replacing it again (a later load) also takes effect */
    CHECK(bloomx_load_source(in, "func pick() -> int: [ <~ 4 ]\n", "cache2") == BX_OK);
    CHECK(bloomx_call(in, "pick", 0, NULL, &r) == BX_OK && r.v.i == 4);
    /* a new function defined at the same value as before still works */
    CHECK(bloomx_load_source(in, "func other() -> int: [ <~ 3 ]\n", "cache3") == BX_OK);
    CHECK(bloomx_call(in, "other", 0, NULL, &r) == BX_OK && r.v.i == 3);

    /* errors on a cached path are reported normally and the entry stays usable */
    for (int i = 0; i < 4; i++) {
        CHECK(bloomx_call(in, "boom", 1, (BxValue[]){ bxv_int(0) }, &r) == BX_OK && r.v.i == -1);
        CHECK(bloomx_call(in, "boom", 1, (BxValue[]){ bxv_int(i + 1) }, &r) == BX_OK && r.v.i == i + 1);
    }

    /* wrong arity / wrong type still fails before the cached wrapper is used */
    CHECK(bloomx_call(in, "withdef", 3, (BxValue[]){ bxv_int(1), bxv_int(2), bxv_int(3) }, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(in, "withdef", 1, (BxValue[]){ bxv_str("x") }, &r) != BX_OK);

    /* more distinct names than the cache holds: eviction, still all correct */
    {
        char src[8192];
        size_t off = 0;
        for (int i = 0; i < 24; i++)
            off += (size_t)snprintf(src + off, sizeof src - off,
                                    "func many_%d(x) -> int: [ <~ x + %d ]\n", i, i);
        CHECK(bloomx_load_source(in, src, "cache_many") == BX_OK);
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < 24; i++) {
                char nm[32];
                snprintf(nm, sizeof nm, "many_%d", i);
                CHECK(bloomx_call(in, nm, 1, (BxValue[]){ bxv_int(round) }, &r) == BX_OK &&
                      r.v.i == round + i);
            }
        }
    }

    /* nested calls through the same cached entry (script → host → same name) */
    {
        CHECK(bloomx_register(in, "reenter", h_reenter, NULL) == BX_OK);
        CHECK(bloomx_load_source(in,
            "func recur(n) -> int: [\n"
            "    try: [\n"
            "        assert(n != 0, \"done\")\n"
            "    ] catch e: [ <~ 0 ]\n"
            "    <~ reenter(n)\n"
            "]\n", "cache_recur") == BX_OK);
        CHECK(bloomx_call(in, "recur", 1, (BxValue[]){ bxv_int(40) }, &r) == BX_OK && r.v.i == 0);
        CHECK(bloomx_call(in, "recur", 1, (BxValue[]){ bxv_int(3) }, &r) == BX_OK && r.v.i == 0);
        /* after a host-side error inside the nested calls, the instance works */
        CHECK(bloomx_call(in, "pick", 0, NULL, &r) == BX_OK && r.v.i == 4);
    }

    bloomx_destroy(in);
    return ok;
}

/* ── 9. lists and maps across the boundary (round 4, item 3) ─────────────── */

/* Raw token BxValue for bad-token tests (the public API builds tokens only
   through bloomx_call / bloomx_get / bloomx_list_new / bloomx_map_new). */
static BxValue bxv_token(BxType t, uint64_t h) {
    BxValue b;
    b.type = t;
    b.v.i = 0;
    b.v.h = h;
    return b;
}

/* round trip: script returns a list / map; the host reads it as a view. */
static int t_lm_roundtrip(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    static const char *src =
        "func add(a, b) -> any: [ <~ a + b ]\n"
        "func mk_list() -> any: [\n"
        "    <~ /[1, 2.5, \"three\", true, none, /[10, 20], #{\"k\": \"v\"}]\n"
        "]\n"
        "func mk_map() -> any: [\n"
        "    <~ #{\"a\": 1, \"b\": \"two\", \"c\": 3.5, \"d\": false, \"e\": none,"
        " \"f\": /[7, 8], \"g\": #{\"in\": \"ner\", \"n\": 5}}\n"
        "]\n"
        "func mk_empty_list() -> any: [ <~ /[] ]\n"
        "func mk_empty_map() -> any: [ <~ #{} ]\n"
        "func mk_keys() -> any: [\n"
        "    <~ #{\"42\": \"strkey\", \"0\": \"zero\", \"1.5\": \"flt\","
        " \"true\": \"yes\", \"none\": \"nil\", \"a\": 1}\n"
        "]\n"
        "func map_idx(mm, i) -> any: [ <~ mm[i] ]\n"
        "func ret_fn() -> any: [ <~ add ]\n"
        "func mk_fn_list() -> any: [\n"
        "    letx fs: /[10, add, 30]\n"
        "    <~ fs\n"
        "]\n";
    int st = bloomx_load_source(in, src, "lm_rt");
    if (st != BX_OK) printf("    lm_rt load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r = bxv_none();
    int64_t n = -1;

    /* list: mixed scalar types, nested list, nested map */
    CHECK(bloomx_call(in, "mk_list", 0, NULL, &r) == BX_OK && r.type == BX_LIST);
    BxValue L = r, e, e2;
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 7);
    CHECK(bloomx_list_get(in, L, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_list_get(in, L, 1, &e) == BX_OK && e.type == BX_FLOAT && e.v.f == 2.5);
    CHECK(bloomx_list_get(in, L, 2, &e) == BX_OK && e.type == BX_STR && strcmp(e.v.s, "three") == 0);
    CHECK(bloomx_list_get(in, L, 3, &e) == BX_OK && e.type == BX_BOOL && e.v.i == 1);
    CHECK(bloomx_list_get(in, L, 4, &e) == BX_OK && e.type == BX_NONE);
    BxValue nl;
    CHECK(bloomx_list_get(in, L, 5, &nl) == BX_OK && nl.type == BX_LIST);
    CHECK(bloomx_list_len(in, nl, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, nl, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 20);
    BxValue nm;
    CHECK(bloomx_list_get(in, L, 6, &nm) == BX_OK && nm.type == BX_MAP);
    CHECK(bloomx_map_get(in, nm, bxv_str("k"), &e) == BX_OK &&
          e.type == BX_STR && strcmp(e.v.s, "v") == 0);

    /* element strings point into the script value: two stay readable at once
       (they are not copied into one shared return buffer) */
    CHECK(bloomx_list_get(in, L, 2, &e) == BX_OK && e.type == BX_STR);
    const char *s0 = e.v.s;
    CHECK(bloomx_map_get(in, nm, bxv_str("k"), &e) == BX_OK && e.type == BX_STR);
    const char *s1 = e.v.s;
    CHECK(strcmp(s0, "three") == 0 && strcmp(s1, "v") == 0);

    /* map: mixed values, nested list and nested map; keys in insertion order */
    CHECK(bloomx_call(in, "mk_map", 0, NULL, &r) == BX_OK && r.type == BX_MAP);
    BxValue M = r;
    CHECK(bloomx_map_len(in, M, &n) == BX_OK && n == 7);
    static const char *mkeys[7] = { "a", "b", "c", "d", "e", "f", "g" };
    for (int i = 0; i < 7; i++) {
        BxValue k;
        CHECK(bloomx_map_key_at(in, M, i, &k) == BX_OK && k.type == BX_STR &&
              strcmp(k.v.s, mkeys[i]) == 0);
    }
    CHECK(bloomx_map_get(in, M, bxv_str("a"), &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_map_get(in, M, bxv_str("b"), &e) == BX_OK && e.type == BX_STR && strcmp(e.v.s, "two") == 0);
    CHECK(bloomx_map_get(in, M, bxv_str("c"), &e) == BX_OK && e.type == BX_FLOAT && e.v.f == 3.5);
    CHECK(bloomx_map_get(in, M, bxv_str("d"), &e) == BX_OK && e.type == BX_BOOL && e.v.i == 0);
    CHECK(bloomx_map_get(in, M, bxv_str("e"), &e) == BX_OK && e.type == BX_NONE);
    BxValue vf, vg;
    CHECK(bloomx_map_get(in, M, bxv_str("f"), &vf) == BX_OK && vf.type == BX_LIST &&
          bloomx_list_len(in, vf, &n) == BX_OK && n == 2 &&
          bloomx_list_get(in, vf, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 7);
    CHECK(bloomx_map_get(in, M, bxv_str("g"), &vg) == BX_OK && vg.type == BX_MAP &&
          bloomx_map_get(in, vg, bxv_str("in"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "ner") == 0 &&
          bloomx_map_get(in, vg, bxv_str("n"), &e) == BX_OK && e.type == BX_INT && e.v.i == 5);

    /* empty containers */
    CHECK(bloomx_call(in, "mk_empty_list", 0, NULL, &r) == BX_OK && r.type == BX_LIST &&
          bloomx_list_len(in, r, &n) == BX_OK && n == 0);
    CHECK(bloomx_list_get(in, r, 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, r, -1, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(in, "mk_empty_map", 0, NULL, &r) == BX_OK && r.type == BX_MAP &&
          bloomx_map_len(in, r, &n) == BX_OK && n == 0);
    CHECK(bloomx_map_key_at(in, r, 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_get(in, r, bxv_str("x"), &e) == BX_ERR_ARGUMENT);

    /* map key conversion.  Map: {"42": "strkey", "0": "zero", "1.5": "flt",
       "true": "yes", "none": "nil", "a": 1}.  A host BX_INT key is a KEY: it
       is converted to text and looks up the string key "42" (script
       m["42"]).  It is NOT positional: script m[0] reads the key at
       position 0, which is "42". */
    CHECK(bloomx_call(in, "mk_keys", 0, NULL, &r) == BX_OK && r.type == BX_MAP);
    BxValue K = r;
    CHECK(bloomx_map_len(in, K, &n) == BX_OK && n == 6);
    CHECK(bloomx_map_get(in, K, bxv_str("42"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "strkey") == 0);
    CHECK(bloomx_map_get(in, K, bxv_int(42), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "strkey") == 0);
    CHECK(bloomx_map_get(in, K, bxv_int(0), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "zero") == 0);
    CHECK(bloomx_map_get(in, K, bxv_int(1), &e) == BX_ERR_ARGUMENT);   /* no key "1" */
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "no such key") != NULL);
    CHECK(bloomx_map_get(in, K, bxv_float(1.5), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "flt") == 0);
    CHECK(bloomx_map_get(in, K, bxv_bool(1), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "yes") == 0);
    CHECK(bloomx_map_get(in, K, bxv_none(), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "nil") == 0);
    CHECK(bloomx_map_get(in, K, bxv_str("a"), &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    /* key_at order and key text */
    BxValue k42;
    CHECK(bloomx_map_key_at(in, K, 0, &k42) == BX_OK && k42.type == BX_STR &&
          strcmp(k42.v.s, "42") == 0);
    /* script positional m[0] -> key at position 0 ("42"), unlike the host's
       int-key lookup of 0 above ("zero") */
    BxValue iargs[2] = { K, bxv_int(0) };
    CHECK(bloomx_call(in, "map_idx", 2, iargs, &r) == BX_OK && r.type == BX_STR &&
          strcmp(r.v.s, "42") == 0);
    /* script m["42"] -> the same entry as the host's int-key 42 lookup */
    CHECK(bloomx_call(in, "mk_keys", 0, NULL, &K) == BX_OK && K.type == BX_MAP);
    BxValue iargs2[2] = { K, bxv_str("42") };
    CHECK(bloomx_call(in, "map_idx", 2, iargs2, &r) == BX_OK && r.type == BX_STR &&
          strcmp(r.v.s, "strkey") == 0);

    /* functions are still rejected: top-level result / global ... */
    r = bxv_none();
    CHECK(bloomx_call(in, "ret_fn", 0, NULL, &r) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "func") != NULL &&
          strstr(bloomx_last_error(in, NULL, NULL), "list, map") != NULL);
    CHECK(bloomx_get(in, "add", &r) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "func") != NULL);
    /* ... and as a container element */
    CHECK(bloomx_call(in, "mk_fn_list", 0, NULL, &r) == BX_OK && r.type == BX_LIST);
    CHECK(bloomx_list_len(in, r, &n) == BX_OK && n == 3);
    CHECK(bloomx_list_get(in, r, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 10);
    CHECK(bloomx_list_get(in, r, 1, &e) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "func") != NULL);
    CHECK(bloomx_list_get(in, r, 2, &e2) == BX_OK && e2.type == BX_INT && e2.v.i == 30);
    CHECK(bloomx_list_len(in, r, &n) == BX_OK && n == 3);   /* failed read kept the view */

    bloomx_destroy(in);
    return ok;
}

/* pass in: host builds nested containers, passes them to bloomx_call and
   bloomx_set; the script receives a deep copy, mutates its own copy, and the
   script value stays independent of the host-built scratch (which the entry
   call consumes and invalidates). */
static int t_lm_passin(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    static const char *src =
        "letx saved_list: none\n"
        "letx saved_map: none\n"
        "letx g_list: /[]\n"
        "letx g_map: #{}\n"
        "func take_list(xs) -> int: [\n"
        "    list.push(xs, 999)\n"
        "    saved_list = xs\n"
        "    <~ list.len(xs)\n"
        "]\n"
        "func take_map(m) -> int: [\n"
        "    m[\"added\"] = 5\n"
        "    m[\"a\"] = 99\n"
        "    saved_map = m\n"
        "    <~ map.len(m)\n"
        "]\n"
        "func saved_list_len() -> int: [ <~ list.len(saved_list) ]\n"
        "func saved_list_at(i) -> any: [ <~ saved_list[i] ]\n"
        "func saved_map_len() -> int: [ <~ map.len(saved_map) ]\n"
        "func saved_map_get(k) -> any: [ <~ saved_map[k] ]\n"
        "func mutate_global_list() -> int: [\n"
        "    list.push(g_list, 40)\n"
        "    <~ list.len(g_list)\n"
        "]\n"
        "func mutate_global_map() -> int: [\n"
        "    g_map[\"z\"] = /[1, 2]\n"
        "    <~ map.len(g_map)\n"
        "]\n"
        "func g_list_len() -> int: [ <~ list.len(g_list) ]\n"
        "func g_list_at(i) -> any: [ <~ g_list[i] ]\n"
        "func g_map_get(k) -> any: [ <~ g_map[k] ]\n";
    int st = bloomx_load_source(in, src, "lm_in");
    if (st != BX_OK) printf("    lm_in load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r = bxv_none(), e, v;
    int64_t n = -1;

    /* ── host list, nested 3 levels: list -> list -> map -> str/int ────── */
    BxValue l3, L, inner_map;
    CHECK(bloomx_list_new(in, &l3) == BX_OK);
    CHECK(bloomx_map_new(in, &inner_map) == BX_OK);
    CHECK(bloomx_map_set(in, inner_map, bxv_str("deep"), bxv_str("leaf")) == BX_OK);
    CHECK(bloomx_map_set(in, inner_map, bxv_str("n"), bxv_int(5)) == BX_OK);
    /* int key 7 is stored as the string key "7" */
    CHECK(bloomx_map_set(in, inner_map, bxv_int(7), bxv_str("seven")) == BX_OK);
    CHECK(bloomx_list_push(in, l3, bxv_int(3)) == BX_OK);
    CHECK(bloomx_list_push(in, l3, bxv_int(4)) == BX_OK);
    CHECK(bloomx_list_push(in, l3, inner_map) == BX_OK);
    CHECK(bloomx_list_new(in, &L) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_int(1)) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_str("two")) == BX_OK);
    CHECK(bloomx_list_push(in, L, l3) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_float(6.5)) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_bool(1)) == BX_OK);

    /* host-built scratch content read back through the accessors */
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 5);
    BxValue e3, em;
    CHECK(bloomx_list_get(in, L, 2, &e3) == BX_OK && e3.type == BX_LIST &&
          bloomx_list_len(in, e3, &n) == BX_OK && n == 3 &&
          bloomx_list_get(in, e3, 2, &em) == BX_OK && em.type == BX_MAP);
    CHECK(bloomx_map_get(in, em, bxv_str("deep"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "leaf") == 0);
    CHECK(bloomx_map_get(in, em, bxv_int(7), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "seven") == 0);
    BxValue mk7;
    CHECK(bloomx_map_key_at(in, em, 2, &mk7) == BX_OK && mk7.type == BX_STR &&
          strcmp(mk7.v.s, "7") == 0);
    CHECK(bloomx_map_get(in, L, bxv_str("x"), &e) == BX_ERR_TYPE);  /* list, not map */

    /* pass to bloomx_call: the script gets the 5 originals, appends 999, and
       keeps its own copy */
    CHECK(bloomx_call(in, "take_list", 1, &L, &r) == BX_OK && r.type == BX_INT && r.v.i == 6);
    /* the host-built token was consumed and invalidated by the call */
    CHECK(bloomx_list_len(in, L, &n) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "stale") != NULL);
    /* the script's copy has the original content plus the mutation */
    CHECK(bloomx_call(in, "saved_list_len", 0, NULL, &r) == BX_OK && r.v.i == 6);
    CHECK(bloomx_call(in, "saved_list_at", 1, (BxValue[]){ bxv_int(0) }, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 1);
    BxValue saved = r;
    CHECK(bloomx_call(in, "saved_list_at", 1, (BxValue[]){ bxv_int(1) }, &r) == BX_OK &&
          r.type == BX_STR && strcmp(r.v.s, "two") == 0);
    CHECK(bloomx_call(in, "saved_list_at", 1, (BxValue[]){ bxv_int(3) }, &r) == BX_OK &&
          r.type == BX_FLOAT && r.v.f == 6.5);
    CHECK(bloomx_call(in, "saved_list_at", 1, (BxValue[]){ bxv_int(4) }, &r) == BX_OK &&
          r.type == BX_BOOL && r.v.i == 1);
    CHECK(bloomx_call(in, "saved_list_at", 1, (BxValue[]){ bxv_int(5) }, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 999);
    CHECK(bloomx_call(in, "saved_list_at", 1, (BxValue[]){ bxv_int(2) }, &r) == BX_OK &&
          r.type == BX_LIST);
    BxValue sp = r;                         /* saved_list[2] view */
    CHECK(bloomx_list_len(in, sp, &n) == BX_OK && n == 3);
    CHECK(bloomx_list_get(in, sp, 2, &em) == BX_OK && em.type == BX_MAP);
    CHECK(bloomx_map_get(in, em, bxv_str("deep"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "leaf") == 0);
    CHECK(bloomx_map_get(in, em, bxv_str("n"), &e) == BX_OK && e.type == BX_INT && e.v.i == 5);
    CHECK(bloomx_map_get(in, em, bxv_str("7"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "seven") == 0);
    (void)saved;

    /* ── host map with scalars, an int key and a nested list -> map ─────── */
    BxValue M, zlist, zmap;
    CHECK(bloomx_map_new(in, &M) == BX_OK);
    CHECK(bloomx_list_new(in, &zlist) == BX_OK);
    CHECK(bloomx_map_new(in, &zmap) == BX_OK);
    CHECK(bloomx_list_push(in, zlist, bxv_int(1)) == BX_OK);
    CHECK(bloomx_list_push(in, zlist, zmap) == BX_OK);
    CHECK(bloomx_map_set(in, zmap, bxv_str("kk"), bxv_str("v")) == BX_OK);
    CHECK(bloomx_map_set(in, M, bxv_str("x"), bxv_int(1)) == BX_OK);
    CHECK(bloomx_map_set(in, M, bxv_str("y"), bxv_str("why")) == BX_OK);
    CHECK(bloomx_map_set(in, M, bxv_int(7), bxv_str("seven")) == BX_OK);
    CHECK(bloomx_map_set(in, M, bxv_str("z"), zlist) == BX_OK);
    /* a later set with the same key (as int 7 or str "7") replaces in place */
    CHECK(bloomx_map_set(in, M, bxv_str("7"), bxv_str("seven")) == BX_OK);
    CHECK(bloomx_map_set(in, M, bxv_int(7), bxv_str("seven")) == BX_OK);

    CHECK(bloomx_map_len(in, M, &n) == BX_OK && n == 4);
    static const char *Mkeys[4] = { "x", "y", "7", "z" };
    for (int i = 0; i < 4; i++) {
        BxValue k;
        CHECK(bloomx_map_key_at(in, M, i, &k) == BX_OK && k.type == BX_STR &&
              strcmp(k.v.s, Mkeys[i]) == 0);
    }
    CHECK(bloomx_map_get(in, M, bxv_int(7), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "seven") == 0);
    CHECK(bloomx_map_get(in, M, bxv_str("7"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "seven") == 0);
    BxValue mz;
    CHECK(bloomx_map_get(in, M, bxv_str("z"), &mz) == BX_OK && mz.type == BX_LIST &&
          bloomx_list_len(in, mz, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, mz, 1, &em) == BX_OK && em.type == BX_MAP &&
          bloomx_map_get(in, em, bxv_str("kk"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "v") == 0);

    /* pass to bloomx_call: script adds two keys ("added", "a") and changes
       nothing else; 4 + 2 = 6 entries in its copy */
    CHECK(bloomx_call(in, "take_map", 1, &M, &r) == BX_OK && r.type == BX_INT && r.v.i == 6);
    CHECK(bloomx_map_len(in, M, &n) == BX_ERR_ARGUMENT);     /* consumed */
    CHECK(bloomx_call(in, "saved_map_len", 0, NULL, &r) == BX_OK && r.v.i == 6);
    CHECK(bloomx_call(in, "saved_map_get", 1, (BxValue[]){ bxv_str("added") }, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 5);
    CHECK(bloomx_call(in, "saved_map_get", 1, (BxValue[]){ bxv_str("a") }, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 99);
    CHECK(bloomx_call(in, "saved_map_get", 1, (BxValue[]){ bxv_str("x") }, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 1);
    CHECK(bloomx_call(in, "saved_map_get", 1, (BxValue[]){ bxv_str("y") }, &r) == BX_OK &&
          r.type == BX_STR && strcmp(r.v.s, "why") == 0);
    CHECK(bloomx_call(in, "saved_map_get", 1, (BxValue[]){ bxv_str("7") }, &r) == BX_OK &&
          r.type == BX_STR && strcmp(r.v.s, "seven") == 0);
    CHECK(bloomx_call(in, "saved_map_get", 1, (BxValue[]){ bxv_str("z") }, &r) == BX_OK &&
          r.type == BX_LIST);
    mz = r;
    CHECK(bloomx_list_len(in, mz, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, mz, 1, &em) == BX_OK && em.type == BX_MAP &&
          bloomx_map_get(in, em, bxv_str("kk"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "v") == 0);

    /* ── bloomx_set copies nested containers the same way ───────────────── */
    BxValue L2, M2, m2n;
    CHECK(bloomx_list_new(in, &L2) == BX_OK);
    CHECK(bloomx_list_push(in, L2, bxv_int(10)) == BX_OK);
    CHECK(bloomx_list_push(in, L2, bxv_int(20)) == BX_OK);
    CHECK(bloomx_list_push(in, L2, bxv_int(30)) == BX_OK);
    CHECK(bloomx_set(in, "g_list", &L2) == BX_OK);
    CHECK(bloomx_list_len(in, L2, &n) == BX_ERR_ARGUMENT);   /* consumed by set */
    CHECK(bloomx_call(in, "mutate_global_list", 0, NULL, &r) == BX_OK && r.v.i == 4);
    CHECK(bloomx_get(in, "g_list", &v) == BX_OK && v.type == BX_LIST &&
          bloomx_list_len(in, v, &n) == BX_OK && n == 4);
    for (int i = 0; i < 4; i++) {
        CHECK(bloomx_list_get(in, v, i, &e) == BX_OK && e.type == BX_INT &&
              e.v.i == (i < 3 ? (i + 1) * 10 : 40));
    }

    CHECK(bloomx_map_new(in, &M2) == BX_OK);
    CHECK(bloomx_map_set(in, M2, bxv_str("k"), bxv_int(1)) == BX_OK);
    CHECK(bloomx_list_new(in, &m2n) == BX_OK);
    CHECK(bloomx_list_push(in, m2n, bxv_str("a")) == BX_OK);
    CHECK(bloomx_map_set(in, M2, bxv_int(9), m2n) == BX_OK);
    CHECK(bloomx_set(in, "g_map", &M2) == BX_OK);
    CHECK(bloomx_map_len(in, M2, &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(in, "mutate_global_map", 0, NULL, &r) == BX_OK && r.v.i == 3);
    CHECK(bloomx_get(in, "g_map", &v) == BX_OK && v.type == BX_MAP &&
          bloomx_map_len(in, v, &n) == BX_OK && n == 3);
    CHECK(bloomx_map_get(in, v, bxv_str("k"), &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_map_get(in, v, bxv_int(9), &e) == BX_OK && e.type == BX_LIST &&
          bloomx_list_len(in, e, &n) == BX_OK && n == 1);
    BxValue vz;
    CHECK(bloomx_map_get(in, v, bxv_str("z"), &vz) == BX_OK && vz.type == BX_LIST &&
          bloomx_list_len(in, vz, &n) == BX_OK && n == 2 &&
          bloomx_list_get(in, vz, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 2);

    bloomx_destroy(in);
    return ok;
}

/* ── 10. cycles: a host-built cycle is rejected cleanly (script containers
   are values and cannot contain themselves); shared children stay shared ─── */

static int h_lm_retcycle(BloomXInstance *in, void *ud, int argc,
                         const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    (void)argc; (void)argv;
    st->calls++;
    BxValue c;
    if (bloomx_list_new(in, &c) != BX_OK)
        return bloomx_error(in, "retcycle: list_new failed");
    if (bloomx_list_push(in, c, c) != BX_OK)
        return bloomx_error(in, "retcycle: push failed");
    *ret = c;
    return 0;
}

static int t_lm_cycles(void) {
    int ok = 1;
    HostState state;
    memset(&state, 0, sizeof state);
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    state.in = in;
    CHECK(bloomx_register(in, "host_retcycle", h_lm_retcycle, &state) == BX_OK);

    static const char *src =
        "func len_of(x) -> int: [ <~ list.len(x) ]\n"
        "func dag_probe(x) -> int: [ <~ list.len(x) * 10 + list.len(x[1]) + x[1][0] ]\n"
        "func depth_probe(x) -> int: [\n"
        "    letx n: 0\n"
        "    letx cur: x\n"
        "    cycle while list.len(cur) >= 1: [\n"
        "        n = n + 1\n"
        "        cur = cur[0]\n"
        "    ]\n"
        "    <~ n\n"
        "]\n"
        "func self_push(x) -> any: [\n"
        "    list.push(x, x)\n"
        "    letx inner: x[1]\n"
        "    <~ inner\n"
        "]\n"
        "func borrow_cycle() -> any: [\n"
        "    try: [ <~ host_retcycle() ] catch e: [ <~ e ]\n"
        "]\n";
    int st = bloomx_load_source(in, src, "lm_cyc");
    if (st != BX_OK) printf("    lm_cyc load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue L, e, r;
    int64_t n = -1;

    /* host-built list L = [L]: the builder stores the token itself, so the
       host-side graph is a cycle and the accessors read it back as one */
    CHECK(bloomx_list_new(in, &L) == BX_OK);
    CHECK(bloomx_list_push(in, L, L) == BX_OK);
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 1);
    CHECK(bloomx_list_get(in, L, 0, &e) == BX_OK && e.type == BX_LIST && e.v.h == L.v.h);
    CHECK(bloomx_list_len(in, e, &n) == BX_OK && n == 1);

    /* the cycle cannot cross into the script: rejected with BX_ERR_ARGUMENT,
       a clear message, nothing passed in, instance stays usable */
    st = bloomx_call(in, "len_of", 1, &L, &r);
    if (st != BX_ERR_ARGUMENT || strstr(bloomx_last_error(in, NULL, NULL), "cyclic") == NULL)
        printf("    cyc reject: st=%d err=%s\n", st, bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "cyclic") != NULL);
    CHECK(bloomx_list_len(in, L, &n) == BX_ERR_ARGUMENT);    /* consumed by the call */

    /* the instance is alive and the next call works */
    CHECK(bloomx_list_new(in, &L) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_int(11)) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_int(22)) == BX_OK);
    CHECK(bloomx_call(in, "len_of", 1, &L, &r) == BX_OK && r.type == BX_INT && r.v.i == 2);

    /* bloomx_set rejects a cyclic value too and stores nothing */
    CHECK(bloomx_list_new(in, &L) == BX_OK);
    CHECK(bloomx_list_push(in, L, L) == BX_OK);
    st = bloomx_set(in, "g_cyc", &L);
    CHECK(st == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "cyclic") != NULL);
    BxValue g;
    CHECK(bloomx_get(in, "g_cyc", &g) == BX_ERR_ARGUMENT);

    /* mutual cycle: list A -> [map B, "end"], map B -> {"back": A} */
    BxValue A, B;
    CHECK(bloomx_list_new(in, &A) == BX_OK);
    CHECK(bloomx_map_new(in, &B) == BX_OK);
    CHECK(bloomx_list_push(in, A, B) == BX_OK);
    CHECK(bloomx_map_set(in, B, bxv_str("back"), A) == BX_OK);
    CHECK(bloomx_list_push(in, A, bxv_str("end")) == BX_OK);
    st = bloomx_call(in, "len_of", 1, &A, &r);
    CHECK(st == BX_ERR_ARGUMENT);
    if (strstr(bloomx_last_error(in, NULL, NULL), "cyclic") == NULL)
        printf("    mutual cyc err: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "cyclic") != NULL);

    /* shared child (a DAG, not a cycle) is accepted: parent = [child, child] */
    BxValue child, parent;
    CHECK(bloomx_list_new(in, &child) == BX_OK);
    CHECK(bloomx_list_push(in, child, bxv_int(7)) == BX_OK);
    CHECK(bloomx_list_push(in, child, bxv_int(8)) == BX_OK);
    CHECK(bloomx_list_new(in, &parent) == BX_OK);
    CHECK(bloomx_list_push(in, parent, child) == BX_OK);
    CHECK(bloomx_list_push(in, parent, child) == BX_OK);
    st = bloomx_call(in, "dag_probe", 1, &parent, &r);
    if (st != BX_OK || r.type != BX_INT || r.v.i != 29)
        printf("    dag: st=%d v=%lld err=%s\n", st,
               (long long)(r.type == BX_INT ? r.v.i : -1),
               bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 29);

    /* nesting depth: 1005 levels are rejected (not a crash); 50 levels work.
       (Each entry call consumes the scratch, so build-then-call twice.) */
    BxValue deep;
    CHECK(bloomx_list_new(in, &deep) == BX_OK);
    for (int i = 0; i < 1005; i++) {
        BxValue wrap;
        if (bloomx_list_new(in, &wrap) != BX_OK ||
            bloomx_list_push(in, wrap, deep) != BX_OK) { CHECK(0); break; }
        deep = wrap;
    }
    st = bloomx_call(in, "depth_probe", 1, &deep, &r);
    if (st != BX_ERR_ARGUMENT || strstr(bloomx_last_error(in, NULL, NULL), "deeply") == NULL)
        printf("    deep reject: st=%d err=%s\n", st, bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "deeply") != NULL);

    CHECK(bloomx_list_new(in, &deep) == BX_OK);
    for (int i = 0; i < 50; i++) {
        BxValue wrap;
        CHECK(bloomx_list_new(in, &wrap) == BX_OK);
        CHECK(bloomx_list_push(in, wrap, deep) == BX_OK);
        deep = wrap;
    }
    st = bloomx_call(in, "depth_probe", 1, &deep, &r);
    if (st != BX_OK || r.type != BX_INT || r.v.i != 50)
        printf("    deep ok: st=%d err=%s\n", st, bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 50);

    /* the script itself cannot build a cycle: list.push(x, x) stores a copy,
       so x has length 2 and x[1] is a cycle-free copy with length 1 */
    BxValue base;
    CHECK(bloomx_list_new(in, &base) == BX_OK);
    CHECK(bloomx_list_push(in, base, bxv_int(5)) == BX_OK);
    st = bloomx_call(in, "self_push", 1, &base, &r);
    CHECK(st == BX_OK && r.type == BX_LIST);
    CHECK(bloomx_list_len(in, r, &n) == BX_OK && n == 1);
    CHECK(bloomx_list_get(in, r, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 5);
    /* passing the result view back in works (a view is a plain value) */
    st = bloomx_call(in, "len_of", 1, &r, &e);
    CHECK(st == BX_OK && e.type == BX_INT && e.v.i == 1);

    /* a host function returning a cyclic container raises a catchable error */
    st = bloomx_call(in, "borrow_cycle", 0, NULL, &r);
    if (st != BX_OK || r.type != BX_STR || strstr(r.v.s, "cyclic") == NULL)
        printf("    host retcycle: st=%d err=%s\n", st, bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_STR && strstr(r.v.s, "cyclic") != NULL);
    CHECK(state.calls == 1);
    /* still usable afterwards */
    CHECK(bloomx_list_new(in, &base) == BX_OK);
    CHECK(bloomx_list_push(in, base, bxv_int(1)) == BX_OK);
    CHECK(bloomx_call(in, "len_of", 1, &base, &r) == BX_OK && r.type == BX_INT);
    CHECK(r.v.i == 1);

    bloomx_destroy(in);
    return ok;
}

/* ── 11. token lifetime: invalidation, foreign tokens, read-only views ───── */

static int h_lm_noop(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv; (void)ret;
    return 0;
}

static int t_lm_lifetime(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    static const char *src =
        "letx gl: /[1, 2, 3]\n"
        "func ping() -> int: [ <~ 1 ]\n"
        "func echo(x) -> any: [ <~ x ]\n"
        "func mk_list() -> any: [ <~ /[1, 2, /[3, 4], 5] ]\n"
        "func mk_map() -> any: [ <~ #{\"k\": /[1, 2], \"m\": #{\"in\": 1}} ]\n";
    int st = bloomx_load_source(in, src, "lm_life");
    if (st != BX_OK) printf("    lm_life load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r = bxv_none(), e;
    int64_t n = -1;

    /* accessors and builders between themselves keep tokens valid:
       len, get, nested get, another len ... */
    CHECK(bloomx_call(in, "mk_list", 0, NULL, &r) == BX_OK && r.type == BX_LIST);
    BxValue L = r, N, N2;
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 4);
    CHECK(bloomx_list_get(in, L, 2, &N) == BX_OK && N.type == BX_LIST);
    CHECK(bloomx_list_len(in, N, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, N, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 4);
    CHECK(bloomx_list_get(in, L, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 4);
    /* a host-built container is built across several calls; the view L and
       its nested view N stay valid the whole time */
    CHECK(bloomx_list_new(in, &N2) == BX_OK);
    CHECK(bloomx_list_push(in, N2, bxv_int(1)) == BX_OK);
    CHECK(bloomx_list_push(in, N2, bxv_int(2)) == BX_OK);
    CHECK(bloomx_list_len(in, N2, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 4);
    CHECK(bloomx_list_get(in, N, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 3);

    /* mutating a view is rejected (read-only v1) and does not invalidate it */
    CHECK(bloomx_list_push(in, L, bxv_int(9)) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "read-only") != NULL);
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 4);
    CHECK(bloomx_call(in, "mk_map", 0, NULL, &r) == BX_OK && r.type == BX_MAP);
    BxValue M = r, mk;
    CHECK(bloomx_map_set(in, M, bxv_str("x"), bxv_int(1)) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "read-only") != NULL);
    CHECK(bloomx_map_len(in, M, &n) == BX_OK && n == 2);
    CHECK(bloomx_map_get(in, M, bxv_str("k"), &mk) == BX_OK && mk.type == BX_LIST);
    CHECK(bloomx_list_push(in, mk, bxv_int(9)) == BX_ERR_TYPE);   /* nested view too */

    /* the next bloomx_call invalidates every token from that scratch */
    CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_OK && r.type == BX_INT && r.v.i == 1);
    CHECK(bloomx_list_len(in, L, &n) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "stale") != NULL);
    CHECK(bloomx_list_get(in, N, 0, &e) == BX_ERR_ARGUMENT);       /* nested view too */
    CHECK(bloomx_list_len(in, N2, &n) == BX_ERR_ARGUMENT);         /* host-built too */
    CHECK(bloomx_map_get(in, M, bxv_str("k"), &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_push(in, N2, bxv_int(3)) == BX_ERR_ARGUMENT);

    /* bloomx_get invalidates: the new view replaces the old one */
    BxValue g1, g2;
    CHECK(bloomx_get(in, "gl", &g1) == BX_OK && g1.type == BX_LIST &&
          bloomx_list_len(in, g1, &n) == BX_OK && n == 3);
    CHECK(bloomx_get(in, "gl", &g2) == BX_OK && g2.type == BX_LIST &&
          bloomx_list_len(in, g2, &n) == BX_OK && n == 3);
    CHECK(bloomx_list_len(in, g1, &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, g2, 2, &e) == BX_OK && e.type == BX_INT && e.v.i == 3);

    /* bloomx_set invalidates too */
    BxValue one = bxv_int(1);
    CHECK(bloomx_set(in, "gv", &one) == BX_OK);
    CHECK(bloomx_list_len(in, g2, &n) == BX_ERR_ARGUMENT);

    /* load_source invalidates */
    CHECK(bloomx_get(in, "gl", &g1) == BX_OK && g1.type == BX_LIST);
    CHECK(bloomx_load_source(in, "func extra() -> int: [ <~ 9 ]\n", "lm_extra") == BX_OK);
    CHECK(bloomx_list_len(in, g1, &n) == BX_ERR_ARGUMENT);

    /* register invalidates */
    CHECK(bloomx_get(in, "gl", &g1) == BX_OK && g1.type == BX_LIST);
    CHECK(bloomx_register(in, "host_lm_noop", h_lm_noop, NULL) == BX_OK);
    CHECK(bloomx_list_len(in, g1, &n) == BX_ERR_ARGUMENT);

    /* an entry call rejected before it runs does not touch the scratch ... */
    CHECK(bloomx_get(in, "gl", &g1) == BX_OK && g1.type == BX_LIST);
    CHECK(bloomx_call(in, "no_such_function", 0, NULL, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(in, "ping", 1, (BxValue[]){ bxv_int(1) }, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(in, g1, &n) == BX_OK && n == 3);
    /* ... while bloomx_get invalidates before the lookup, so even a missing
       global drops the scratch ... */
    CHECK(bloomx_get(in, "no_such_global", &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(in, g1, &n) == BX_ERR_ARGUMENT);
    /* ... and a call that fails while converting arguments does invalidate */
    CHECK(bloomx_get(in, "gl", &g1) == BX_OK && g1.type == BX_LIST);
    BxValue stale = bxv_token(BX_LIST, 1);
    CHECK(bloomx_call(in, "echo", 1, &stale, &r) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "argument 1") != NULL);
    CHECK(bloomx_list_len(in, g1, &n) == BX_ERR_ARGUMENT);
    /* ... and so does a call that fails while running (runtime error) */
    CHECK(bloomx_get(in, "gl", &g1) == BX_OK && g1.type == BX_LIST);
    CHECK(bloomx_call(in, "extra", 0, NULL, &r) == BX_OK && r.type == BX_INT && r.v.i == 9);

    /* bloomx_set_limits invalidates (tested on an instance before its first
       load, the only time limits can be set) */
    {
        BloomXInstance *f = bloomx_create(NULL);
        CHECK(f != NULL);
        if (f) {
            BxValue h, h2;
            int64_t hn = -1;
            CHECK(bloomx_list_new(f, &h) == BX_OK);
            CHECK(bloomx_list_push(f, h, bxv_int(5)) == BX_OK);
            CHECK(bloomx_map_new(f, &h2) == BX_OK);
            CHECK(bloomx_list_len(f, h, &hn) == BX_OK && hn == 1);
            BxLimits lim = { 0, BX_MEM_UNLIMITED };
            CHECK(bloomx_set_limits(f, &lim) == BX_OK);
            CHECK(bloomx_list_len(f, h, &hn) == BX_ERR_ARGUMENT);
            CHECK(bloomx_map_len(f, h2, &hn) == BX_ERR_ARGUMENT);
            /* the old token is dead but new ones work on the same instance */
            BxValue h3;
            CHECK(bloomx_list_new(f, &h3) == BX_OK);
            CHECK(bloomx_list_len(f, h3, &hn) == BX_OK && hn == 0);
            bloomx_destroy(f);
        }
    }

    /* destroying an instance with outstanding views and host-built entries */
    CHECK(bloomx_call(in, "mk_list", 0, NULL, &r) == BX_OK && r.type == BX_LIST);
    BxValue tmp;
    CHECK(bloomx_list_new(in, &tmp) == BX_OK);
    CHECK(bloomx_list_push(in, tmp, bxv_str("dropped at destroy")) == BX_OK);
    bloomx_destroy(in);
    return ok;
}

static int t_lm_foreign(void) {
    int ok = 1;
    BloomXInstance *A = bloomx_create(NULL), *B = bloomx_create(NULL);
    CHECK(A != NULL && B != NULL);
    if (!A || !B) { bloomx_destroy(A); bloomx_destroy(B); return 0; }
    static const char *src = "func mk() -> any: [ <~ /[7, 8] ]\nfunc id(x) -> any: [ <~ x ]\n";
    CHECK(bloomx_load_source(A, src, "fa") == BX_OK);
    CHECK(bloomx_load_source(B, src, "fb") == BX_OK);

    int64_t n = -1;
    BxValue la, ga, lb, e, r;
    CHECK(bloomx_list_new(A, &la) == BX_OK);
    CHECK(bloomx_list_push(A, la, bxv_int(5)) == BX_OK);
    CHECK(bloomx_list_push(A, la, bxv_int(6)) == BX_OK);

    /* a host-built token from A is unknown to B ... */
    CHECK(bloomx_list_len(B, la, &n) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(B, NULL, NULL), "stale") != NULL);
    CHECK(bloomx_list_get(B, la, 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_push(B, la, bxv_int(1)) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_new(B, &lb) == BX_OK);
    CHECK(bloomx_list_push(B, lb, la) == BX_ERR_ARGUMENT);      /* as a nested item */
    CHECK(bloomx_set(B, "gv", &la) == BX_ERR_ARGUMENT);
    CHECK(bloomx_call(B, "id", 1, &la, &r) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(B, NULL, NULL), "argument 1") != NULL);
    /* the failed argument conversion invalidates B's scratch (a call that
       gets as far as converting arguments is treated as an entry call) */
    CHECK(bloomx_list_len(B, lb, &n) == BX_ERR_ARGUMENT);
    /* ... and the failed attempts on B do not affect A */
    CHECK(bloomx_list_len(A, la, &n) == BX_OK && n == 2);

    /* a script view from A is equally unknown to B */
    CHECK(bloomx_call(A, "mk", 0, NULL, &ga) == BX_OK && ga.type == BX_LIST);
    CHECK(bloomx_list_len(B, ga, &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_new(B, &lb) == BX_OK);                    /* fresh B token */
    CHECK(bloomx_list_push(B, lb, ga) == BX_ERR_ARGUMENT);
    CHECK(bloomx_set(B, "gx", &ga) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(B, lb, &n) == BX_OK && n == 0);       /* set failed before scratch */
    CHECK(bloomx_call(B, "id", 1, &ga, &r) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(B, lb, &n) == BX_ERR_ARGUMENT);       /* conversion failure cleared B */
    CHECK(bloomx_map_len(B, ga, &n) == BX_ERR_TYPE);            /* wrong kind first */
    CHECK(bloomx_list_len(A, ga, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(A, ga, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 8);

    /* B's own tokens work on B */
    CHECK(bloomx_list_new(B, &lb) == BX_OK);
    CHECK(bloomx_list_push(B, lb, bxv_str("b")) == BX_OK);
    CHECK(bloomx_list_len(B, lb, &n) == BX_OK && n == 1);
    BxValue mb;
    CHECK(bloomx_map_new(B, &mb) == BX_OK);
    CHECK(bloomx_list_push(B, lb, mb) == BX_OK);
    CHECK(bloomx_map_set(B, mb, bxv_str("k"), bxv_int(1)) == BX_OK);
    CHECK(bloomx_list_get(A, lb, 0, &e) == BX_ERR_ARGUMENT);    /* B's token on A */

    bloomx_destroy(A);
    bloomx_destroy(B);
    return ok;
}

/* ── 12. errors: NULL / wrong types / ranges / keys / read-only ──────────── */

static int t_lm_errors(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    static const char *src =
        "func mk_map() -> any: [ <~ #{\"a\": 1, \"b\": /[1, 2]} ]\n"
        "func mk_keys() -> any: [ <~ #{\"42\": \"strkey\", \"0\": \"zero\"} ]\n";
    int st = bloomx_load_source(in, src, "lm_err");
    if (st != BX_OK) printf("    lm_err load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r = bxv_none(), e, k, k2, L, M, HL, HM;
    int64_t n = -1;

    /* NULL arguments / outputs: BX_ERR_ARGUMENT, no crash */
    CHECK(bloomx_list_new(NULL, &L) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_new(in, NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(NULL, bxv_int(0), &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(in, bxv_int(0), NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(NULL, bxv_int(0), 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, bxv_int(0), 0, NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_push(NULL, bxv_int(0), bxv_int(1)) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_new(NULL, &M) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_new(in, NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_len(NULL, bxv_int(0), &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_len(in, bxv_int(0), NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_get(NULL, bxv_int(0), bxv_str("a"), &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_get(in, bxv_int(0), bxv_str("a"), NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_key_at(NULL, bxv_int(0), 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_key_at(in, bxv_int(0), 0, NULL) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_set(NULL, bxv_int(0), bxv_str("a"), bxv_int(1)) == BX_ERR_ARGUMENT);

    /* build one host list and one host map */
    CHECK(bloomx_list_new(in, &HL) == BX_OK);
    CHECK(bloomx_list_push(in, HL, bxv_int(10)) == BX_OK);
    CHECK(bloomx_map_new(in, &HM) == BX_OK);
    CHECK(bloomx_map_set(in, HM, bxv_str("a"), bxv_int(1)) == BX_OK);

    /* wrong types: int where a list/map is expected, list vs map mix-ups */
    CHECK(bloomx_list_len(in, bxv_int(5), &n) == BX_ERR_TYPE);
    CHECK(bloomx_list_len(in, bxv_none(), &n) == BX_ERR_TYPE);
    CHECK(bloomx_list_len(in, bxv_str("x"), &n) == BX_ERR_TYPE);
    CHECK(bloomx_list_len(in, HM, &n) == BX_ERR_TYPE);          /* map token as list */
    CHECK(bloomx_list_get(in, HM, 0, &e) == BX_ERR_TYPE);
    CHECK(bloomx_list_push(in, HM, bxv_int(1)) == BX_ERR_TYPE);
    CHECK(bloomx_map_len(in, bxv_int(5), &n) == BX_ERR_TYPE);
    CHECK(bloomx_map_len(in, HL, &n) == BX_ERR_TYPE);           /* list token as map */
    CHECK(bloomx_map_get(in, HL, bxv_str("a"), &e) == BX_ERR_TYPE);
    CHECK(bloomx_map_key_at(in, HL, 0, &e) == BX_ERR_TYPE);
    CHECK(bloomx_map_set(in, HL, bxv_str("a"), bxv_int(1)) == BX_ERR_TYPE);
    CHECK(bloomx_list_push(in, HL, bxv_int(1)) == BX_OK);       /* HL still fine */
    CHECK(bloomx_list_len(in, HL, &n) == BX_OK && n == 2);

    /* unknown / stale tokens in every role */
    BxValue badl = bxv_token(BX_LIST, 987654321ULL);
    BxValue badm = bxv_token(BX_MAP, 987654321ULL);
    CHECK(bloomx_list_len(in, badl, &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, badl, 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_push(in, badl, bxv_int(1)) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_len(in, badm, &n) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_get(in, badm, bxv_str("a"), &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_key_at(in, badm, 0, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_set(in, badm, bxv_str("a"), bxv_int(1)) == BX_ERR_ARGUMENT);
    /* a bad token as a builder item: rejected, earlier items stay valid */
    CHECK(bloomx_list_push(in, HL, badl) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_push(in, HM, badm) == BX_ERR_TYPE);       /* list expected an iterable */
    CHECK(bloomx_list_len(in, HL, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, HL, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    /* wrong-kind nested token: a token whose BxValue type disagrees with the
       scratch entry it points at (a list-typed token holding a map's id, and
       vice versa).  A well-typed map token inside a list is fine, of course. */
    BxValue forged_l = bxv_token(BX_LIST, HM.v.h);
    BxValue forged_m = bxv_token(BX_MAP, HL.v.h);
    CHECK(bloomx_list_push(in, HL, forged_l) == BX_ERR_TYPE);
    CHECK(bloomx_map_set(in, HM, bxv_str("x"), forged_m) == BX_ERR_TYPE);
    CHECK(bloomx_list_len(in, HL, &n) == BX_OK && n == 2);
    CHECK(bloomx_map_len(in, HM, &n) == BX_OK && n == 1);
    /* unsupported item types / NULL string item */
    BxValue weird;
    weird.type = (BxType)77;
    weird.v.i = 0;
    CHECK(bloomx_list_push(in, HL, weird) == BX_ERR_TYPE);
    CHECK(bloomx_map_set(in, HM, bxv_str("x"), weird) == BX_ERR_TYPE);
    CHECK(bloomx_list_push(in, HL, bxv_str(NULL)) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_set(in, HM, bxv_str("x"), bxv_str(NULL)) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_set(in, HM, bxv_str("x"), bxv_str("ok")) == BX_OK);
    CHECK(bloomx_list_len(in, HL, &n) == BX_OK && n == 2);
    CHECK(bloomx_map_len(in, HM, &n) == BX_OK && n == 2);

    /* map key rules: scalars convert to string keys; containers/handles are
       rejected; a NULL key string is an argument error */
    CHECK(bloomx_map_set(in, HM, HL, bxv_int(1)) == BX_ERR_TYPE);
    CHECK(bloomx_map_set(in, HM, HM, bxv_int(1)) == BX_ERR_TYPE);
    CHECK(bloomx_map_set(in, HM, bxv_handle(1), bxv_int(1)) == BX_ERR_TYPE);
    CHECK(bloomx_map_get(in, HM, HL, &e) == BX_ERR_TYPE);
    CHECK(bloomx_map_get(in, HM, bxv_handle(1), &e) == BX_ERR_TYPE);
    CHECK(bloomx_map_set(in, HM, bxv_str(NULL), bxv_int(1)) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_get(in, HM, bxv_str(NULL), &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_len(in, HM, &n) == BX_OK && n == 2);

    /* missing key: BX_ERR_ARGUMENT with a "no such key" message (host map) */
    CHECK(bloomx_map_get(in, HM, bxv_str("nope"), &e) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "no such key") != NULL);

    /* scalar key conversion in a host-built map: int, float (10.0 keeps its
       .0), bool, none and str keys, in insertion order */
    BxValue F;
    CHECK(bloomx_map_new(in, &F) == BX_OK);
    CHECK(bloomx_map_set(in, F, bxv_int(-7), bxv_str("m7")) == BX_OK);
    CHECK(bloomx_map_set(in, F, bxv_float(10.0), bxv_str("ten")) == BX_OK);
    CHECK(bloomx_map_set(in, F, bxv_float(1.5), bxv_str("onehalf")) == BX_OK);
    CHECK(bloomx_map_set(in, F, bxv_bool(0), bxv_str("no")) == BX_OK);
    CHECK(bloomx_map_set(in, F, bxv_none(), bxv_str("nil")) == BX_OK);
    CHECK(bloomx_map_set(in, F, bxv_str("s"), bxv_str("ess")) == BX_OK);
    CHECK(bloomx_map_len(in, F, &n) == BX_OK && n == 6);
    static const char *Fkeys[6] = { "-7", "10.0", "1.5", "false", "none", "s" };
    for (int i = 0; i < 6; i++) {
        CHECK(bloomx_map_key_at(in, F, i, &k) == BX_OK && k.type == BX_STR &&
              strcmp(k.v.s, Fkeys[i]) == 0);
    }
    CHECK(bloomx_map_get(in, F, bxv_int(-7), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "m7") == 0);
    CHECK(bloomx_map_get(in, F, bxv_str("-7"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "m7") == 0);
    CHECK(bloomx_map_get(in, F, bxv_float(10.0), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "ten") == 0);
    CHECK(bloomx_map_get(in, F, bxv_str("10.0"), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "ten") == 0);
    CHECK(bloomx_map_get(in, F, bxv_float(1.5), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "onehalf") == 0);
    CHECK(bloomx_map_get(in, F, bxv_bool(0), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "no") == 0);
    CHECK(bloomx_map_get(in, F, bxv_none(), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "nil") == 0);
    /* int key 10 is the string key "10", which is not the float key "10.0" */
    CHECK(bloomx_map_get(in, F, bxv_int(10), &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_set(in, F, bxv_int(10), bxv_str("intten")) == BX_OK);
    CHECK(bloomx_map_len(in, F, &n) == BX_OK && n == 7);
    CHECK(bloomx_map_get(in, F, bxv_float(10.0), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "ten") == 0);
    CHECK(bloomx_map_get(in, F, bxv_int(10), &e) == BX_OK && e.type == BX_STR &&
          strcmp(e.v.s, "intten") == 0);

    /* out-of-range indices (negative counts from 0 only) */
    CHECK(bloomx_list_get(in, HL, -1, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, HL, 2, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, HL, INT64_MAX, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, HL, INT64_MIN, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_key_at(in, HM, -1, &k2) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_key_at(in, HM, 2, &k2) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(in, HL, &n) == BX_OK && n == 2);

    /* the same rules on script views: wrong type, missing key, out of range */
    CHECK(bloomx_call(in, "mk_map", 0, NULL, &r) == BX_OK && r.type == BX_MAP);
    BxValue V = r;
    CHECK(bloomx_map_len(in, V, &n) == BX_OK && n == 2);
    CHECK(bloomx_map_get(in, V, bxv_str("missing"), &e) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "no such key") != NULL);
    CHECK(bloomx_map_get(in, V, bxv_int(5), &e) == BX_ERR_ARGUMENT);   /* no key "5" */
    CHECK(bloomx_map_key_at(in, V, -1, &k2) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_key_at(in, V, 2, &k2) == BX_ERR_ARGUMENT);
    CHECK(bloomx_map_set(in, V, bxv_str("z"), bxv_int(1)) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "read-only") != NULL);
    CHECK(bloomx_map_get(in, V, bxv_str("b"), &e) == BX_OK && e.type == BX_LIST);
    BxValue vb = e;
    CHECK(bloomx_list_len(in, vb, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, vb, 2, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, vb, -1, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_push(in, vb, bxv_int(3)) == BX_ERR_TYPE);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "read-only") != NULL);
    CHECK(bloomx_list_len(in, vb, &n) == BX_OK && n == 2);
    CHECK(bloomx_list_get(in, vb, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 2);

    /* host functions: a list holding a function -> the callback's
       bloomx_list_get on that element fails with BX_ERR_TYPE (see t_lm_hostfn) */

    bloomx_destroy(in);
    return ok;
}

/* ── 13. large list: a 1,000,000-int script list comes back as an O(1) view ─ */

static int t_lm_large(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    /* 1,000,000 * 72-byte BloomValue is ~72 MB, above the 64 MiB auto budget */
    BxLimits lim = { 0, BX_MEM_UNLIMITED };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);

    /* List literals are capped at 255 elements, so the list is grown by
       list.merge: starting from one element, each x5 line computes
       merge(xs, merge(xs, merge(xs, merge(xs, xs)))) = 5 * len(xs), and the
       `cycle 6` loop doubles.  5^6 * 2^6 = 15,625 * 64 = 1,000,000. */
    static const char *src =
        "func big() -> any: [\n"
        "    letx xs: /[1]\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    cycle 6: [ xs = list.merge(xs, xs) ]\n"
        "    <~ xs\n"
        "]\n";
    int st = bloomx_load_source(in, src, "lm_large");
    if (st != BX_OK) printf("    lm_large load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    BxValue r = bxv_none();
    st = bloomx_call(in, "big", 0, NULL, &r);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("    lm_large: 1,000,000-int list built + returned as a view in %.1f ms\n", ms);
    if (st != BX_OK) printf("    lm_large call error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_LIST);

    int64_t n = -1;
    CHECK(bloomx_list_len(in, r, &n) == BX_OK && n == 1000000);
    /* sampling elements is O(1) each */
    BxValue e;
    CHECK(bloomx_list_get(in, r, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_list_get(in, r, 1, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_list_get(in, r, 999999, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_list_get(in, r, 1000000, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_get(in, r, -1, &e) == BX_ERR_ARGUMENT);
    CHECK(bloomx_list_len(in, r, &n) == BX_OK && n == 1000000);

    bloomx_destroy(in);
    return ok;
}

/* ── 14. host function round trip: list/map arguments and container results ─ */

/* Receives (list, map) views, reads them, builds a host map with scalars, an
   int key, a nested host-built list and the passed-through list view. */
static int h_lm_summary(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    if (argc != 2 || argv[0].type != BX_LIST || argv[1].type != BX_MAP)
        return bloomx_error(in, "host_summary wants a list and a map");
    int64_t ln = 0, mn = 0, lsum = 0, msum = 0;
    if (bloomx_list_len(in, argv[0], &ln) != BX_OK)
        return bloomx_error(in, "host_summary: list_len failed");
    if (bloomx_map_len(in, argv[1], &mn) != BX_OK)
        return bloomx_error(in, "host_summary: map_len failed");
    for (int64_t i = 0; i < ln; i++) {
        BxValue e;
        if (bloomx_list_get(in, argv[0], i, &e) != BX_OK)
            return bloomx_error(in, "host_summary: list_get failed");
        if (e.type == BX_INT) lsum += e.v.i;
    }
    for (int64_t i = 0; i < mn; i++) {
        BxValue k, v;
        if (bloomx_map_key_at(in, argv[1], i, &k) != BX_OK)
            return bloomx_error(in, "host_summary: key_at failed");
        if (bloomx_map_get(in, argv[1], k, &v) != BX_OK)
            return bloomx_error(in, "host_summary: map_get failed");
        if (v.type == BX_INT) msum += v.v.i;
    }
    BxValue m, nested;
    if (bloomx_map_new(in, &m) != BX_OK) return bloomx_error(in, "host_summary: map_new failed");
    if (bloomx_map_set(in, m, bxv_str("count"), bxv_int(ln + mn)) != BX_OK)
        return bloomx_error(in, "host_summary: set count failed");
    if (bloomx_map_set(in, m, bxv_str("lsum"), bxv_int(lsum)) != BX_OK)
        return bloomx_error(in, "host_summary: set lsum failed");
    if (bloomx_map_set(in, m, bxv_str("msum"), bxv_int(msum)) != BX_OK)
        return bloomx_error(in, "host_summary: set msum failed");
    if (bloomx_map_set(in, m, bxv_int(7), bxv_str("seven")) != BX_OK)
        return bloomx_error(in, "host_summary: set 7 failed");
    if (bloomx_map_set(in, m, bxv_str("src"), argv[0]) != BX_OK)
        return bloomx_error(in, "host_summary: set src failed");
    if (bloomx_list_new(in, &nested) != BX_OK)
        return bloomx_error(in, "host_summary: list_new failed");
    if (bloomx_list_push(in, nested, bxv_int(lsum)) != BX_OK ||
        bloomx_list_push(in, nested, bxv_int(msum)) != BX_OK ||
        bloomx_list_push(in, nested, bxv_str("ok")) != BX_OK)
        return bloomx_error(in, "host_summary: nested push failed");
    if (bloomx_map_set(in, m, bxv_str("nested"), nested) != BX_OK)
        return bloomx_error(in, "host_summary: set nested failed");
    *ret = m;
    return 0;
}

/* Returns the list argument unchanged (a view token) after checking that the
   view is read-only from inside the callback. */
static int h_lm_passthrough(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    if (argc != 1 || argv[0].type != BX_LIST)
        return bloomx_error(in, "host_pass wants one list");
    BxValue e;
    if (bloomx_list_get(in, argv[0], 1, &e) != BX_OK || e.type != BX_INT || e.v.i != 34)
        return bloomx_error(in, "host_pass: element 1 is not 34");
    if (bloomx_list_push(in, argv[0], bxv_int(1)) != BX_ERR_TYPE)
        return bloomx_error(in, "host_pass: pushing into a view should fail");
    if (strstr(bloomx_last_error(in, NULL, NULL), "read-only") == NULL)
        return bloomx_error(in, "host_pass: expected a read-only message");
    *ret = argv[0];
    return 0;
}

static int h_lm_badtoken(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    (void)in; (void)argc; (void)argv;
    st->calls++;
    *ret = bxv_token(BX_LIST, 987654321ULL);
    return 0;
}

/* Receives a list holding a function element: reading that element fails with
   BX_ERR_TYPE from inside the callback. */
static int h_lm_fnarg(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    HostState *st = (HostState *)ud;
    st->calls++;
    if (argc != 1 || argv[0].type != BX_LIST)
        return bloomx_error(in, "host_fnarg wants one list");
    BxValue e;
    if (bloomx_list_get(in, argv[0], 1, &e) != BX_ERR_TYPE)
        return bloomx_error(in, "host_fnarg: expected BX_ERR_TYPE for a func element");
    if (strstr(bloomx_last_error(in, NULL, NULL), "func") == NULL)
        return bloomx_error(in, "host_fnarg: expected a func message");
    *ret = bxv_int(1);
    return 0;
}

static int t_lm_hostfn(void) {
    int ok = 1;
    HostState state;
    memset(&state, 0, sizeof state);
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    state.in = in;
    CHECK(bloomx_register(in, "host_summary", h_lm_summary, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_pass", h_lm_passthrough, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_badtok", h_lm_badtoken, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_fnarg", h_lm_fnarg, &state) == BX_OK);
    CHECK(bloomx_register(in, "host_plus", h_add, &state) == BX_OK);

    static const char *src =
        "func add2(a, b) -> any: [ <~ a + b ]\n"
        "func summary() -> int: [\n"
        "    letx r: host_summary(/[1, 2, 3, 4], #{\"a\": 10, \"b\": 20, \"c\": \"x\"})\n"
        "    letx ok: 0\n"
        "    if type(r) == \"map\": [ ok = ok + 1 ]\n"
        "    if map.len(r) == 6: [ ok = ok + 1 ]\n"
        "    if r[\"count\"] == 7: [ ok = ok + 1 ]\n"
        "    if r[\"lsum\"] == 10: [ ok = ok + 1 ]\n"
        "    if r[\"msum\"] == 30: [ ok = ok + 1 ]\n"
        "    if r[\"7\"] == \"seven\": [ ok = ok + 1 ]\n"
        "    letx src: r[\"src\"]\n"
        "    if list.len(src) == 4: [ ok = ok + 1 ]\n"
        "    if src[3] == 4: [ ok = ok + 1 ]\n"
        "    letx nt: r[\"nested\"]\n"
        "    if list.len(nt) == 3: [ ok = ok + 1 ]\n"
        "    if nt[0] == 10: [ ok = ok + 1 ]\n"
        "    if nt[1] == 30: [ ok = ok + 1 ]\n"
        "    if nt[2] == \"ok\": [ ok = ok + 1 ]\n"
        "    <~ ok\n"
        "]\n"
        "func summary_plus() -> int: [\n"
        "    letx r: host_summary(/[5, 6], #{\"k\": 7})\n"
        "    <~ r[\"lsum\"] + r[\"msum\"]\n"
        "]\n"
        "func pt_check() -> int: [\n"
        "    letx v: host_pass(/[10, 34, 50])\n"
        "    <~ v[0] + v[1] + v[2]\n"
        "]\n"
        "func bad_token() -> any: [\n"
        "    try: [ <~ host_badtok() ] catch e: [ <~ e ]\n"
        "]\n"
        "func fn_elem() -> any: [ <~ host_fnarg(/[10, add2, 30]) ]\n"
        "func plain_host() -> int: [ <~ host_plus(4, 5) ]\n";
    int st = bloomx_load_source(in, src, "lm_hfn");
    if (st != BX_OK) printf("    lm_hfn load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r;
    /* list + map arguments in, host map out (scalars, int key, nested
       host-built list, passed-through view); script verified all 12 checks */
    st = bloomx_call(in, "summary", 0, NULL, &r);
    if (st != BX_OK) printf("    summary error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 12);
    /* a second call works: the callback's temporary scratch entries were
       dropped after the first return value was copied */
    CHECK(bloomx_call(in, "summary_plus", 0, NULL, &r) == BX_OK && r.type == BX_INT && r.v.i == 18);
    /* passed-through view returned as the result list */
    st = bloomx_call(in, "pt_check", 0, NULL, &r);
    if (st != BX_OK) printf("    pt_check error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 94);
    /* a host function returning a stale/unknown container token is an error
       the script can catch */
    st = bloomx_call(in, "bad_token", 0, NULL, &r);
    CHECK(st == BX_OK && r.type == BX_STR && strstr(r.v.s, "stale or unknown") != NULL);
    /* a func element inside a list argument is still rejected on read */
    st = bloomx_call(in, "fn_elem", 0, NULL, &r);
    if (st != BX_OK) printf("    fn_elem error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 1);
    /* non-container host functions are unaffected */
    CHECK(bloomx_call(in, "plain_host", 0, NULL, &r) == BX_OK && r.type == BX_INT && r.v.i == 9);
    CHECK(state.calls == 6);

    bloomx_destroy(in);
    return ok;
}

/* ── 15. memory: a view over a large script list is released at invalidation ─ */

static int t_lm_memory(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    /* 64,000 * 72 B = ~4.4 MiB; the doubling build peaks at ~6.6 MiB, so a
       9 MiB budget fits one build but not a build on top of a retained view */
    BxLimits lim = { 0, 9ULL * 1024 * 1024 };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);

    /* 10 * 5 * 5 = 250, then 8 doublings -> 64,000 */
    static const char *src =
        "func build() -> any: [\n"
        "    letx xs: /[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    xs = list.merge(xs, list.merge(xs, list.merge(xs, list.merge(xs, xs))))\n"
        "    cycle 8: [ xs = list.merge(xs, xs) ]\n"
        "    <~ xs\n"
        "]\n";
    int st = bloomx_load_source(in, src, "lm_mem");
    if (st != BX_OK) printf("    lm_mem load error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    BxValue r = bxv_none(), e;
    int64_t n = -1;
    CHECK(bloomx_call(in, "build", 0, NULL, &r) == BX_OK && r.type == BX_LIST);
    BxValue first = r;
    CHECK(bloomx_list_len(in, first, &n) == BX_OK && n == 64000);
    CHECK(bloomx_list_get(in, first, 63999, &e) == BX_OK && e.type == BX_INT && e.v.i == 10);

    /* Second call: the entry invalidation must release the retained first
       list before the script allocates the new one.  If the view kept the
       old 4.4 MiB list alive, building another one would exceed the 9 MiB
       budget and the call would fail with BX_ERR_LIMIT (and kill the
       instance). */
    st = bloomx_call(in, "build", 0, NULL, &r);
    if (st != BX_OK) printf("    lm_mem second build error: %s\n", bloomx_last_error(in, NULL, NULL));
    CHECK(st == BX_OK && r.type == BX_LIST);
    CHECK(bloomx_list_len(in, r, &n) == BX_OK && n == 64000);
    CHECK(bloomx_list_get(in, r, 0, &e) == BX_OK && e.type == BX_INT && e.v.i == 1);
    CHECK(bloomx_list_get(in, r, 63999, &e) == BX_OK && e.type == BX_INT && e.v.i == 10);
    /* the old token is stale now */
    CHECK(bloomx_list_len(in, first, &n) == BX_ERR_ARGUMENT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "stale") != NULL);

    /* ... and the budget is reusable a third time */
    st = bloomx_call(in, "build", 0, NULL, &r);
    CHECK(st == BX_OK && r.type == BX_LIST && bloomx_list_len(in, r, &n) == BX_OK && n == 64000);

    /* a tiny-budget instance proves the charge is real: the same build with
       a 1 MiB budget fails with a limit error instead of succeeding */
    {
        BloomXInstance *small = bloomx_create(NULL);
        CHECK(small != NULL);
        if (small) {
            BxLimits slim = { 0, 1ULL * 1024 * 1024 };
            CHECK(bloomx_set_limits(small, &slim) == BX_OK);
            int s2 = bloomx_load_source(small, src, "lm_mem_small");
            CHECK(s2 == BX_OK);
            BxValue rr;
            int s3 = bloomx_call(small, "build", 0, NULL, &rr);
            CHECK(s3 == BX_ERR_LIMIT || s3 == BX_ERR_RUNTIME);
            if (s3 == BX_ERR_LIMIT) CHECK(strstr(bloomx_last_error(small, NULL, NULL), "memory limit") != NULL);
            bloomx_destroy(small);
        }
    }

    bloomx_destroy(in);
    return ok;
}

/* ── 16. builder soft limit: a budget miss rejects the item, instance stays
       usable, earlier entries intact, failed item dropped ─────────────────── */

static int t_lm_builder_limit(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    /* 4 MiB: three 1 MB strings in the list + one 1 MB entry in the map
       fit (~4.0 MB), a fourth 1 MB push does not */
    BxLimits lim = { 0, 4ULL * 1024 * 1024 };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    int st = bloomx_load_source(in,
        "func ping() -> int: [ <~ 7 ]\n"
        "func list_len(xs) -> int: [ <~ list.len(xs) ]\n", "lm_blim");
    CHECK(st == BX_OK);
    if (st != BX_OK) { bloomx_destroy(in); return 0; }

    size_t big = 1000000;
    char *buf = (char *)malloc(big + 1);
    CHECK(buf != NULL);
    if (!buf) { bloomx_destroy(in); return 0; }
    memset(buf, 'a', big);
    buf[big] = '\0';

    BxValue L, M, e, r;
    int64_t n = -1;
    CHECK(bloomx_list_new(in, &L) == BX_OK);
    CHECK(bloomx_map_new(in, &M) == BX_OK);
    /* 3 pushes of ~1 MB + one map entry fit in 4 MiB; the 4th push must miss */
    CHECK(bloomx_list_push(in, L, bxv_str(buf)) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_str(buf)) == BX_OK);
    CHECK(bloomx_list_push(in, L, bxv_str(buf)) == BX_OK);
    CHECK(bloomx_map_set(in, M, bxv_str("k1"), bxv_str(buf)) == BX_OK);
    st = bloomx_list_push(in, L, bxv_str(buf));
    CHECK(st == BX_ERR_LIMIT);
    if (st != BX_ERR_LIMIT)
        printf("    builder limit push returned %d: %s\n", st, bloomx_last_error(in, NULL, NULL));
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "memory limit exceeded") != NULL);
    CHECK(strcmp(bloomx_error_code(in), "E901") == 0);

    /* the failed item was dropped; earlier entries are intact */
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 3);
    CHECK(bloomx_list_get(in, L, 0, &e) == BX_OK && e.type == BX_STR && strlen(e.v.s) == big);
    CHECK(bloomx_list_get(in, L, 2, &e) == BX_OK && e.type == BX_STR && e.v.s[big - 1] == 'a');
    CHECK(bloomx_list_get(in, L, 3, &e) == BX_ERR_ARGUMENT);

    /* map key miss: the key string is charged too; either the key or the item
       allocation may fail first, in both cases nothing is added */
    st = bloomx_map_set(in, M, bxv_str("k2"), bxv_str(buf));
    CHECK(st == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), "E901") == 0);
    {
        int64_t mn = -1;
        CHECK(bloomx_map_len(in, M, &mn) == BX_OK && mn == 1);
        BxValue k;
        CHECK(bloomx_map_key_at(in, M, 0, &k) == BX_OK && k.type == BX_STR && strcmp(k.v.s, "k1") == 0);
        CHECK(bloomx_map_get(in, M, bxv_str("k2"), &e) == BX_ERR_ARGUMENT);
    }

    /* the list token from before the failed pushes is still valid, and
       pushing a small string still fits (accounting was rolled back) */
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 3);
    CHECK(bloomx_list_push(in, L, bxv_str("tail")) == BX_OK);
    CHECK(bloomx_list_len(in, L, &n) == BX_OK && n == 4);
    CHECK(bloomx_list_get(in, L, 3, &e) == BX_OK && e.type == BX_STR && strcmp(e.v.s, "tail") == 0);

    /* the instance is alive and still callable (not marked dead); like any
       entry call, this one consumes the scratch holding L and M */
    CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_OK && r.type == BX_INT && r.v.i == 7);
    CHECK(bloomx_list_len(in, L, &n) == BX_ERR_ARGUMENT);
    /* and new containers can still be built afterwards */
    BxValue L2;
    CHECK(bloomx_list_new(in, &L2) == BX_OK);
    CHECK(bloomx_list_push(in, L2, bxv_str("ok")) == BX_OK);
    CHECK(bloomx_list_len(in, L2, &n) == BX_OK && n == 1);

    free(buf);
    bloomx_destroy(in);
    return ok;
}

/* ── 19. FFI callbacks and handles: per-instance registries ─────────────── */

static const char *EMBED_FFI_FIXTURE_C =
    "#include <stdint.h>\n"
    "#include <stddef.h>\n"
    "static int32_t (*g_stored)(int32_t) = 0;\n"
    "int32_t fx_apply_bin(int32_t x, int32_t y, int32_t (*f)(int32_t, int32_t)) { return f(x, y); }\n"
    "int32_t fx_apply_one(int32_t x, int32_t (*f)(int32_t)) { return f(x); }\n"
    "void fx_store_cb(int32_t (*f)(int32_t)) { g_stored = f; }\n"
    "int32_t fx_call_stored(int32_t x) { return g_stored ? g_stored(x) : -1; }\n"
    "void fx_clear_stored(void) { g_stored = 0; }\n"
    "void *fx_mk_handle(int64_t v) { return (void *)(intptr_t)v; }\n"
    "int64_t fx_hval(void *p) { return (int64_t)(intptr_t)p; }\n"
    "int64_t fx_consume(void *p) { return (int64_t)(intptr_t)p; }\n";

static char g_embed_ffi_lib[400];
static char g_embed_ffi_mod[400];

/* Build the shared fixture library once; returns 0 (test skips) if gcc is
   unavailable. */
static int ensure_embed_ffi_fixture(void) {
    if (g_embed_ffi_lib[0]) return 1;
    char csrc[400], so[400], cmd[1100];
    snprintf(csrc, sizeof csrc, "%s/embed_ffi_fixture.c", g_tmpdir);
    snprintf(so, sizeof so, "%s/libembed_ffi.so", g_tmpdir);
    FILE *fp = fopen(csrc, "w");
    if (!fp) return 0;
    fputs(EMBED_FFI_FIXTURE_C, fp);
    fclose(fp);
    snprintf(cmd, sizeof cmd, "gcc -shared -fPIC -O2 -o '%s' '%s' 2>/dev/null", so, csrc);
    if (system(cmd) != 0) return 0;
    snprintf(g_embed_ffi_lib, sizeof g_embed_ffi_lib, "%s", so);
    /* Embed instances load scripts in eval-like mode where top-level
       `foreign` is rejected; a module (resonate) is compiled as a script and
       may declare foreign functions, so the fixture declarations live in
       mod.bx and every instance resonates it into its own module cache. */
    char mod[400], mtext[2048];
    snprintf(mod, sizeof mod, "%s/embed_ffi_mod.bx", g_tmpdir);
    snprintf(mtext, sizeof mtext,
        "foreign \"%s\": [\n"
        "  callback Bin: (int32, int32) -> int32\n"
        "  callback One: (int32) -> int32\n"
        "  func fx_apply_bin(x: int32, y: int32, f: Bin) -> int32\n"
        "  func fx_apply_one(x: int32, f: One) -> int32\n"
        "  func fx_store_cb(f: One) -> none\n"
        "  func fx_call_stored(x: int32) -> int32\n"
        "  func fx_clear_stored() -> none\n"
        "  func fx_mk_handle(v: int64) -> handle\n"
        "  func fx_hval(p: handle) -> int64\n"
        "  func fx_consume(p: handle consumes) -> int64\n"
        "]\n", g_embed_ffi_lib);
    if (!write_file(mod, mtext)) return 0;
    snprintf(g_embed_ffi_mod, sizeof g_embed_ffi_mod, "%s", mod);
    return 1;
}

/* t_ffi_callback_slots: each instance has its own callback slot table and
   its own limit of 256 distinct callbacks.  Instance A fills its table (the
   257th fails with the "per instance" message) while its registered
   callbacks keep working; a fresh instance B has its own empty table. */
static int t_ffi_callback_slots(void) {
    int ok = 1;
    if (!ensure_embed_ffi_fixture()) {
        printf("    SKIP t_ffi_callback_slots: fixture build failed (gcc?)\n");
        return 1;
    }
    /* 257 distinct closures (one closure env per maker() frame) stored in a
       list; use(k, x, y) passes cbs[k] as the callback. */
    char src[1200];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "func maker(k) -> any: [ <~ func(x, y) -> int32: [ <~ x + y + k ] ]\n"
        "letx cbs: /[]\n"
        "letx i: 0\n"
        "cycle while i <| 257: [\n"
        "    list.push(cbs, maker(i))\n"
        "    i = i + 1\n"
        "]\n"
        "func use(k, x, y) -> int32: [ <~ fx.fx_apply_bin(x, y, cbs[k]) ]\n",
        g_embed_ffi_mod);

    BloomXInstance *A = bloomx_create(NULL);
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(A != NULL && B != NULL);
    if (!A || !B) { bloomx_destroy(A); bloomx_destroy(B); return 0; }
    int st = bloomx_load_source(A, src, "cb_slots_A");
    CHECK(st == BX_OK);
    if (st != BX_OK) printf("    A load: %s\n", bloomx_last_error(A, NULL, NULL));
    st = bloomx_load_source(B, src, "cb_slots_B");
    CHECK(st == BX_OK);
    if (st != BX_OK) printf("    B load: %s\n", bloomx_last_error(B, NULL, NULL));

    BxValue r;
    if (ok) {
        /* A: fill its 256 slots with distinct callbacks */
        for (int i = 0; i < 256 && ok; i++) {
            BxValue a[3] = { bxv_int(i), bxv_int(1), bxv_int(2) };
            st = bloomx_call(A, "use", 3, a, &r);
            if (st != BX_OK || r.type != BX_INT || r.v.i != 3 + i) {
                printf("    A use(%d) st=%d r=%lld want=%d (%s)\n", i, st,
                       (long long)r.v.i, 3 + i, bloomx_last_error(A, NULL, NULL));
                ok = 0;
            }
        }
        CHECK(ok);
        /* the 257th distinct callback in A hits A's own limit */
        BxValue over[3] = { bxv_int(256), bxv_int(1), bxv_int(2) };
        st = bloomx_call(A, "use", 3, over, &r);
        CHECK(st != BX_OK);
        CHECK(strstr(bloomx_last_error(A, NULL, NULL),
                     "too many distinct callback functions (limit 256 per instance)") != NULL);
        /* A's existing callbacks still work (dedup hits, no new slot) */
        BxValue again[3] = { bxv_int(255), bxv_int(1), bxv_int(2) };
        CHECK(bloomx_call(A, "use", 3, again, &r) == BX_OK && r.v.i == 258);
        again[0] = bxv_int(0);
        CHECK(bloomx_call(A, "use", 3, again, &r) == BX_OK && r.v.i == 3);
        again[0] = bxv_int(256);
        CHECK(bloomx_call(A, "use", 3, again, &r) != BX_OK);

        /* B has an independent, empty table: its first 256 distinct
           callbacks succeed, the 257th hits B's own limit */
        st = bloomx_call(B, "use", 3, over, &r);
        CHECK(st == BX_OK && r.v.i == 259);
        for (int i = 0; i < 255 && ok; i++) {
            BxValue b[3] = { bxv_int(i), bxv_int(1), bxv_int(2) };
            st = bloomx_call(B, "use", 3, b, &r);
            if (st != BX_OK || r.v.i != 3 + i) {
                printf("    B use(%d) st=%d r=%lld want=%d (%s)\n", i, st,
                       (long long)r.v.i, 3 + i, bloomx_last_error(B, NULL, NULL));
                ok = 0;
            }
        }
        CHECK(ok);
        again[0] = bxv_int(255);
        st = bloomx_call(B, "use", 3, again, &r);
        CHECK(st != BX_OK);
        CHECK(strstr(bloomx_last_error(B, NULL, NULL),
                     "too many distinct callback functions (limit 256 per instance)") != NULL);
        again[0] = bxv_int(256);
        CHECK(bloomx_call(B, "use", 3, again, &r) == BX_OK && r.v.i == 259);
        again[0] = bxv_int(256);
        CHECK(bloomx_call(A, "use", 3, again, &r) != BX_OK);
    }

    bloomx_destroy(A);
    bloomx_destroy(B);
    return ok;
}

/* t_ffi_handles_per_instance: handles belong to the instance that created
   them.  A handle from A is unknown in B (B's table is empty) and stays
   valid in A; destroying A leaves B's handles working. */
static int t_ffi_handles_per_instance(void) {
    int ok = 1;
    if (!ensure_embed_ffi_fixture()) {
        printf("    SKIP t_ffi_handles_per_instance: fixture build failed (gcc?)\n");
        return 1;
    }
    char src[1024];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "func mk(v) -> any: [ <~ fx.fx_mk_handle(v) ]\n"
        "func val(p) -> any: [ <~ fx.fx_hval(p) ]\n"
        "func eat(p) -> any: [ <~ fx.fx_consume(p) ]\n", g_embed_ffi_mod);
    BloomXInstance *A = bloomx_create(NULL);
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(A != NULL && B != NULL);
    if (!A || !B) { bloomx_destroy(A); bloomx_destroy(B); return 0; }
    CHECK(bloomx_load_source(A, src, "handles_A") == BX_OK);
    CHECK(bloomx_load_source(B, src, "handles_B") == BX_OK);

    BxValue v = bxv_int(111), ha = bxv_none(), r;
    CHECK(bloomx_call(A, "mk", 1, &v, &ha) == BX_OK && ha.type == BX_HANDLE);
    CHECK(bloomx_call(A, "val", 1, &ha, &r) == BX_OK && r.type == BX_INT && r.v.i == 111);
    /* B has created no handle yet: A's token is unknown in B */
    int st = bloomx_call(B, "val", 1, &ha, &r);
    CHECK(st != BX_OK);
    CHECK(strstr(bloomx_last_error(B, NULL, NULL), "handle is no longer valid") != NULL);
    /* B rejects it without disturbing A */
    CHECK(bloomx_call(A, "val", 1, &ha, &r) == BX_OK && r.v.i == 111);

    v = bxv_int(222);
    BxValue hb = bxv_none();
    CHECK(bloomx_call(B, "mk", 1, &v, &hb) == BX_OK && hb.type == BX_HANDLE);
    CHECK(bloomx_call(B, "val", 1, &hb, &r) == BX_OK && r.v.i == 222);
    CHECK(bloomx_call(A, "val", 1, &ha, &r) == BX_OK && r.v.i == 111);
    CHECK(bloomx_call(B, "val", 1, &hb, &r) == BX_OK && r.v.i == 222);

    /* destroy A: B's handle table is untouched */
    bloomx_destroy(A);
    CHECK(bloomx_call(B, "val", 1, &hb, &r) == BX_OK && r.v.i == 222);
    v = bxv_int(333);
    BxValue hb2 = bxv_none();
    CHECK(bloomx_call(B, "mk", 1, &v, &hb2) == BX_OK && hb2.type == BX_HANDLE);
    CHECK(bloomx_call(B, "val", 1, &hb2, &r) == BX_OK && r.v.i == 333);
    bloomx_destroy(B);
    return ok;
}

/* t_ffi_callback_stale: a callback pointer stored by C before the owning
   instance was destroyed returns zero defaults afterwards (no crash, no
   touch of freed memory, no invocation of another live instance's callback);
   a live instance's own callbacks keep working. */
static int t_ffi_callback_stale(void) {
    int ok = 1;
    if (!ensure_embed_ffi_fixture()) {
        printf("    SKIP t_ffi_callback_stale: fixture build failed (gcc?)\n");
        return 1;
    }
    char src[1200];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "letx k: 10\n"
        "func cb(x) -> int32: [ <~ x * 2 + k ]\n"
        "func arm(): [ fx.fx_store_cb(cb) ]\n"
        "func callstored(x) -> any: [ <~ fx.fx_call_stored(x) ]\n"
        "func livecb(x) -> any: [ <~ fx.fx_apply_one(x, cb) ]\n"
        "func clear(): [ fx.fx_clear_stored() ]\n", g_embed_ffi_mod);
    BloomXInstance *A = bloomx_create(NULL);
    CHECK(A != NULL);
    if (!A) return 0;
    CHECK(bloomx_load_source(A, src, "cb_stale_A") == BX_OK);
    BxValue x = bxv_int(5), r;
    CHECK(bloomx_call(A, "arm", 0, NULL, &r) == BX_OK);
    CHECK(bloomx_call(A, "callstored", 1, &x, &r) == BX_OK && r.type == BX_INT && r.v.i == 20);
    CHECK(bloomx_call(A, "livecb", 1, &x, &r) == BX_OK && r.v.i == 20);

    /* destroy the owning instance: C still holds the stub pointer */
    bloomx_destroy(A);

    BloomXInstance *B = bloomx_create(NULL);
    CHECK(B != NULL);
    if (!B) return 0;
    CHECK(bloomx_load_source(B, src, "cb_stale_B") == BX_OK);
    /* B's own callback works ... */
    CHECK(bloomx_call(B, "livecb", 1, &x, &r) == BX_OK && r.v.i == 20);
    /* ... while C's stale stored stub returns the zero default */
    CHECK(bloomx_call(B, "callstored", 1, &x, &r) == BX_OK && r.type == BX_INT && r.v.i == 0);
    CHECK(bloomx_call(B, "livecb", 1, &x, &r) == BX_OK && r.v.i == 20);
    /* B can replace the stored callback with its own; then it returns 20 */
    CHECK(bloomx_call(B, "arm", 0, NULL, &r) == BX_OK);
    CHECK(bloomx_call(B, "callstored", 1, &x, &r) == BX_OK && r.v.i == 20);
    /* and destroying B tombstones that too */
    bloomx_destroy(B);

    BloomXInstance *C = bloomx_create(NULL);
    CHECK(C != NULL);
    if (!C) return 0;
    CHECK(bloomx_load_source(C, src, "cb_stale_C") == BX_OK);
    CHECK(bloomx_call(C, "callstored", 1, &x, &r) == BX_OK && r.type == BX_INT && r.v.i == 0);
    CHECK(bloomx_call(C, "clear", 0, NULL, &r) == BX_OK);
    bloomx_destroy(C);
    return ok;
}

/* t_ffi_callback_reentrant: reentrancy sanity — nested callback dispatch on
   different slots, recursive dispatch on the same slot (cached wrapper
   chunk), a callback calling a host function that calls back into the same
   instance, and a callback whose host relay calls another instance (then
   raises: the error must still be reported by the outer instance). */
static BloomXInstance *g_cb_relay_b;
static int h_cb_reenter(BloomXInstance *in, void *ud, int argc,
                        const BxValue *argv, BxValue *ret) {
    (void)ud;
    if (argc != 1 || argv[0].type != BX_INT) return bloomx_error(in, "reenter: bad args");
    BxValue r;
    int st = bloomx_call(in, "inner_val", 1, &argv[0], &r);
    if (st != BX_OK) return bloomx_error(in, bloomx_last_error(in, NULL, NULL));
    *ret = r;
    return 0;
}
static int h_cb_relay(BloomXInstance *in, void *ud, int argc,
                      const BxValue *argv, BxValue *ret) {
    (void)ud;
    if (argc != 1 || argv[0].type != BX_INT) return bloomx_error(in, "relay: bad args");
    BxValue r;
    int st = bloomx_call(g_cb_relay_b, "run_cb", 1, &argv[0], &r);
    if (st != BX_OK) return bloomx_error(in, bloomx_last_error(g_cb_relay_b, NULL, NULL));
    *ret = r;
    return 0;
}

static int t_ffi_callback_reentrant(void) {
    int ok = 1;
    if (!ensure_embed_ffi_fixture()) {
        printf("    SKIP t_ffi_callback_reentrant: fixture build failed (gcc?)\n");
        return 1;
    }
    char src[2200];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "letx depth: 0\n"
        "func inner(x) -> int32: [ <~ x * 3 ]\n"
        "func outer(x) -> int32: [ <~ fx.fx_apply_one(x + 1, inner) + 1 ]\n"
        "func rec(x) -> int32: [\n"
        "    depth = depth + 1\n"
        "    letx out: depth\n"
        "    if depth <| 4: [ out = fx.fx_apply_one(x + 1, rec) ]\n"
        "    depth = depth - 1\n"
        "    <~ out\n"
        "]\n"
        "func run_outer(x) -> any: [ <~ fx.fx_apply_one(x, outer) ]\n"
        "func run_rec(x) -> any: [ <~ fx.fx_apply_one(x, rec) ]\n"
        "func inner_val(x) -> int32: [ <~ x * 3 ]\n"
        "func cb_reenter(x) -> int32: [ <~ reenter(x) + 100 ]\n"
        "func run_reenter(x) -> any: [ <~ fx.fx_apply_one(x, cb_reenter) ]\n"
        "func run_cb(x) -> any: [ <~ fx.fx_apply_one(x, inner) ]\n"
        "func cb_relay(x) -> int32: [ <~ relay(x) + 1 ]\n"
        "func run_relay(x) -> any: [ <~ fx.fx_apply_one(x, cb_relay) ]\n"
        "func cb_relay_err(x) -> int32: [\n"
        "    letx z: relay(x)\n"
        "    letx q: 1 / (x - x)\n"
        "    <~ q\n"
        "]\n"
        "func run_relay_err(x) -> any: [ <~ fx.fx_apply_one(x, cb_relay_err) ]\n",
        g_embed_ffi_mod);
    BloomXInstance *A = bloomx_create(NULL);
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(A != NULL && B != NULL);
    if (!A || !B) { bloomx_destroy(A); bloomx_destroy(B); return 0; }
    CHECK(bloomx_register(A, "reenter", h_cb_reenter, NULL) == BX_OK);
    CHECK(bloomx_register(A, "relay", h_cb_relay, NULL) == BX_OK);
    CHECK(bloomx_register(B, "reenter", h_cb_reenter, NULL) == BX_OK);
    CHECK(bloomx_register(B, "relay", h_cb_relay, NULL) == BX_OK);
    CHECK(bloomx_load_source(A, src, "cb_reent_A") == BX_OK);
    CHECK(bloomx_load_source(B, src, "cb_reent_B") == BX_OK);
    if (bloomx_last_error(B, NULL, NULL)[0]) printf("    B load: %s\n", bloomx_last_error(B, NULL, NULL));
    g_cb_relay_b = B;

    BxValue x = bxv_int(4), r;
    CHECK(bloomx_call(A, "run_outer", 1, &x, &r) == BX_OK && r.v.i == 16);
    x = bxv_int(0);
    CHECK(bloomx_call(A, "run_rec", 1, &x, &r) == BX_OK && r.v.i == 4);
    /* the same slot after recursion, and again */
    CHECK(bloomx_call(A, "run_rec", 1, &x, &r) == BX_OK && r.v.i == 4);
    x = bxv_int(7);
    CHECK(bloomx_call(A, "run_reenter", 1, &x, &r) == BX_OK && r.v.i == 121);
    x = bxv_int(9);
    CHECK(bloomx_call(A, "run_relay", 1, &x, &r) == BX_OK && r.v.i == 28);
    x = bxv_int(4);
    CHECK(bloomx_call(B, "run_outer", 1, &x, &r) == BX_OK && r.v.i == 16);

    /* A's callback relays into B, then raises: the error must arrive in A
       (the outer registry stays current after the nested instance leaves) */
    x = bxv_int(5);
    int st = bloomx_call(A, "run_relay_err", 1, &x, &r);
    CHECK(st != BX_OK);
    if (st != BX_OK) {
        const char *e = bloomx_last_error(A, NULL, NULL);
        if (!strstr(e, "division by zero"))
            printf("    run_relay_err error: [%s]\n", e);
        CHECK(strstr(e, "division by zero") != NULL);
    }
    /* and A still works cleanly afterwards */
    x = bxv_int(4);
    CHECK(bloomx_call(A, "run_outer", 1, &x, &r) == BX_OK && r.v.i == 16);
    CHECK(bloomx_call(B, "run_outer", 1, &x, &r) == BX_OK && r.v.i == 16);

    bloomx_destroy(A);
    bloomx_destroy(B);
    return ok;
}

int main(void) {
    snprintf(g_tmpdir, sizeof g_tmpdir, "/tmp/bx_embed_test_%ld", (long)getpid());
    if (mkdir(g_tmpdir, 0700) != 0) {
        printf("cannot create temp dir %s\n", g_tmpdir);
        return 2;
    }

    RUN(t_basic);
    RUN(t_isolation);
    RUN(t_modules);
    RUN(t_errors);
    RUN(t_exit);
    RUN(t_callback_value);
    RUN(t_hostfn);
    RUN(t_call_cache);
    RUN(t_lm_roundtrip);
    RUN(t_lm_passin);
    RUN(t_lm_cycles);
    RUN(t_lm_lifetime);
    RUN(t_lm_foreign);
    RUN(t_lm_errors);
    RUN(t_lm_large);
    RUN(t_lm_hostfn);
    RUN(t_lm_memory);
    RUN(t_lm_builder_limit);
    RUN(t_ffi_callback_slots);
    RUN(t_ffi_handles_per_instance);
    RUN(t_ffi_callback_stale);
    RUN(t_ffi_callback_reentrant);

    char cmd[512];
    snprintf(cmd, sizeof cmd, "rm -rf %s", g_tmpdir);
    if (system(cmd) != 0) { /* best-effort cleanup */ }

    printf("\n  Embed results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
