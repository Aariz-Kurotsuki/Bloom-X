/*
 * tools/embed_threads_test.c — P2 phase A: concurrency / interleaving contract.
 *
 * Contract (embed.h): an instance must not be used from two threads at the
 * same time, but:
 *   - two threads that each own an instance may run at the same time;
 *   - one thread may interleave calls into two different instances (the
 *     enter/leave pattern: A, B, A, B ... must keep each instance's modules,
 *     globals and error state separate), including a host function in A that
 *     calls into B;
 *   - an instance may be handed from one thread to another (not at the same
 *     time).
 *
 * Built and run by `make test-embed` (plain) and `make test-embed-tsan`
 * (ThreadSanitizer; part of the permanent gate).  Iteration count can be
 * lowered with EMBED_THREADS_ITERS for slow sanitizer builds.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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

static long test_iters(long dflt) {
    const char *e = getenv("EMBED_THREADS_ITERS");
    if (e && atol(e) > 0) return atol(e);
    return dflt;
}

static const char *SRC_MOD =
    "resonate math\n"
    "func half(x) -> int: [ <~ x / 2 ]\n"
    "letx base: 0\n"
    "func setbase(v) -> int: [\n"
    "    base = v\n"
    "    <~ base\n"
    "]\n"
    "func work(n) -> int: [\n"
    "    <~ base + half(n)\n"
    "]\n"
    "func ev(x) -> any: [\n"
    "    <~ eval(\"x + 1\")\n"
    "]\n";

/* ── 1. two threads, two instances, at the same time ─────────────────────── */

typedef struct {
    int   id;
    long  iters;
    long  bad;
    int   st;
    char  err[256];
} ThreadArg;

static void *thread_worker(void *p) {
    ThreadArg *a = (ThreadArg *)p;
    BloomXInstance *in = bloomx_create(NULL);
    if (!in) { a->st = -1; return NULL; }
    /* D1: SRC_MOD resonates the math module. */
    if (bloomx_set_capabilities(in, BX_CAP_IMPORT) != BX_OK) {
        a->st = -3; bloomx_destroy(in); return NULL;
    }
    if (bloomx_load_source(in, SRC_MOD, "threads") != BX_OK) {
        a->st = -2;
        snprintf(a->err, sizeof a->err, "%s", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return NULL;
    }
    const long base = 1000 + a->id * 1000;
    BxValue bv = bxv_int(base), r;
    if (bloomx_call(in, "setbase", 1, &bv, &r) != BX_OK) {
        a->st = -3;
        snprintf(a->err, sizeof a->err, "%s", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return NULL;
    }
    for (long i = 0; i < a->iters; i++) {
        BxValue v = bxv_int(i);
        int st = bloomx_call(in, "work", 1, &v, &r);
        if (st != BX_OK || r.type != BX_INT || r.v.i != base + i / 2) {
            if (a->bad < 3)
                printf("    thread %d iter %ld: st=%d got=%lld want=%lld (%s)\n",
                       a->id, i, st, (long long)r.v.i, (long long)(base + i / 2),
                       bloomx_last_error(in, NULL, NULL));
            a->bad++;
            if (st != BX_OK) { a->st = -4; break; }
        }
        if ((i % 997) == 0) {
            BxValue xv = bxv_int(41), ev;
            if (bloomx_call(in, "ev", 1, &xv, &ev) != BX_OK || ev.v.i != 42) {
                a->st = -5;
                snprintf(a->err, sizeof a->err, "eval: %s", bloomx_last_error(in, NULL, NULL));
                break;
            }
        }
    }
    bloomx_destroy(in);
    return NULL;
}

static int t_two_threads(void) {
    int ok = 1;
    long iters = test_iters(30000);
    ThreadArg a = { 1, iters, 0, 0, "" }, b = { 2, iters, 0, 0, "" };
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, thread_worker, &a) == 0);
    CHECK(pthread_create(&t2, NULL, thread_worker, &b) == 0);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    if (a.st || b.st)
        printf("    A st=%d err=[%s]  B st=%d err=[%s]\n", a.st, a.err, b.st, b.err);
    CHECK(a.st == 0 && b.st == 0);
    CHECK(a.bad == 0 && b.bad == 0);
    return ok;
}

/* ── 2. one thread interleaving calls into two instances ─────────────────── */

static BloomXInstance *g_relay_b;   /* instance B, called from a host fn in A */
static int relay_calls = 0;

static int host_relay(BloomXInstance *in, void *ud, int argc,
                      const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud;
    relay_calls++;
    if (argc != 1 || argv[0].type != BX_INT) return bloomx_error(in, "relay: bad args");
    BxValue v = bxv_int(argv[0].v.i * 2), r;
    int st = bloomx_call(g_relay_b, "work", 1, &v, &r);
    if (st != BX_OK) return bloomx_error(in, bloomx_last_error(g_relay_b, NULL, NULL));
    *ret = r;
    return 0;
}

static int t_interleave(void) {
    int ok = 1;
    long iters = test_iters(30000);
    BloomXInstance *A = bloomx_create(NULL);
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(A && B);
    if (!A || !B) { bloomx_destroy(A); bloomx_destroy(B); return 0; }
    /* D1: SRC_MOD resonates the math module. */
    CHECK(bloomx_set_capabilities(A, BX_CAP_IMPORT) == BX_OK);
    CHECK(bloomx_set_capabilities(B, BX_CAP_IMPORT) == BX_OK);
    CHECK(bloomx_load_source(A, SRC_MOD, "A") == BX_OK);
    CHECK(bloomx_load_source(B, SRC_MOD, "B") == BX_OK);
    CHECK(bloomx_register(A, "relay", host_relay, NULL) == BX_OK);
    CHECK(bloomx_load_source(A, "func via_b(n) -> any: [ <~ relay(n) ]\n", "A2") == BX_OK);

    BxValue va = bxv_int(1000), vb = bxv_int(2000), r;
    CHECK(bloomx_call(A, "setbase", 1, &va, &r) == BX_OK && r.v.i == 1000);
    CHECK(bloomx_call(B, "setbase", 1, &vb, &r) == BX_OK && r.v.i == 2000);

    for (long i = 0; i < iters && ok; i++) {
        BxValue x = bxv_int(i);
        int sa = bloomx_call(A, "work", 1, &x, &r);
        if (sa != BX_OK || r.v.i != 1000 + i / 2) { ok = 0; printf("    A iter %ld: st=%d got=%lld\n", i, sa, (long long)r.v.i); break; }
        /* an error on A must not disturb B's next call or B's error slate */
        if ((i % 13) == 0) {
            BxValue bad;
            int se = bloomx_call(A, "no_such_function", 0, NULL, &bad);
            if (se != BX_ERR_ARGUMENT) { ok = 0; printf("    A bad call st=%d\n", se); break; }
            /* the failure is recorded on A (and only A) right away */
            if (strstr(bloomx_last_error(A, NULL, NULL), "no_such_function") == NULL) {
                ok = 0; printf("    A bad call: error text missing (iter %ld)\n", i); break;
            }
        }
        int sb = bloomx_call(B, "work", 1, &x, &r);
        if (sb != BX_OK || r.v.i != 2000 + i / 2) { ok = 0; printf("    B iter %ld: st=%d got=%lld\n", i, sb, (long long)r.v.i); break; }
        if ((i % 7) == 0) {
            BxValue ev;
            int se = bloomx_call(A, "ev", 1, &x, &ev);
            if (se != BX_OK || ev.type != BX_INT || ev.v.i != i + 1) { ok = 0; printf("    A ev iter %ld: st=%d\n", i, se); break; }
        }
    }
    CHECK(ok);

    /* globals stayed with their instance */
    BxValue g;
    CHECK(bloomx_get(A, "base", &g) == BX_OK && g.v.i == 1000);
    CHECK(bloomx_get(B, "base", &g) == BX_OK && g.v.i == 2000);
    /* A's failures stayed on A (checked right after each bad call above); B
       never failed.  A successful call clears the previous failure (D11), so
       after the loop and the successful gets both slates are empty. */
    CHECK(strcmp(bloomx_last_error(B, NULL, NULL), "") == 0);
    CHECK(strcmp(bloomx_last_error(A, NULL, NULL), "") == 0);

    /* nested: A's host function calls into B (enter/leave inside enter/leave) */
    g_relay_b = B;
    relay_calls = 0;
    BxValue n = bxv_int(21);
    CHECK(bloomx_call(A, "via_b", 1, &n, &r) == BX_OK && r.v.i == 2000 + 21);
    CHECK(relay_calls == 1);
    CHECK(bloomx_call(A, "work", 1, &n, &r) == BX_OK && r.v.i == 1000 + 10);
    CHECK(bloomx_call(B, "work", 1, &n, &r) == BX_OK && r.v.i == 2000 + 10);
    CHECK(bloomx_get(A, "base", &g) == BX_OK && g.v.i == 1000);
    CHECK(bloomx_get(B, "base", &g) == BX_OK && g.v.i == 2000);

    bloomx_destroy(A);
    bloomx_destroy(B);
    return ok;
}

/* ── 3. an instance handed from one thread to another (not at the same time) */

static BloomXInstance *g_handoff;
static int handoff_st = -1;
static long long handoff_val = -1;

static void *handoff_worker(void *p) {
    (void)p;
    BxValue x = bxv_int(50), r;
    handoff_st = bloomx_call(g_handoff, "work", 1, &x, &r);
    handoff_val = (handoff_st == BX_OK) ? (long long)r.v.i : -1;
    return NULL;
}

static int t_handoff(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    /* D1: SRC_MOD resonates the math module. */
    CHECK(bloomx_set_capabilities(in, BX_CAP_IMPORT) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_MOD, "handoff") == BX_OK);
    BxValue bv = bxv_int(500), r;
    CHECK(bloomx_call(in, "setbase", 1, &bv, &r) == BX_OK);

    g_handoff = in;
    pthread_t t;
    CHECK(pthread_create(&t, NULL, handoff_worker, NULL) == 0);
    pthread_join(t, NULL);
    CHECK(handoff_st == BX_OK && handoff_val == 525);

    /* back on the creating thread: state is intact */
    BxValue x = bxv_int(10);
    CHECK(bloomx_call(in, "work", 1, &x, &r) == BX_OK && r.v.i == 505);
    bloomx_destroy(in);
    return ok;
}

/* ── 4. FFI callbacks: two instances run callbacks at the same time ──────── */

static const char *THR_FFI_FIXTURE_C =
    "#include <stdint.h>\n"
    "#include <stddef.h>\n"
    "#include <pthread.h>\n"
    "#include <time.h>\n"
    "#include <errno.h>\n"
    "static pthread_mutex_t g_rmu = PTHREAD_MUTEX_INITIALIZER;\n"
    "static pthread_cond_t g_rcv = PTHREAD_COND_INITIALIZER;\n"
    "static int g_arrived = 0;\n"
    "static unsigned g_phase = 0;\n"
    "static int g_timeouts = 0;\n"
    "int32_t fx_rendezvous(void) {\n"
    "    struct timespec ts;\n"
    "    clock_gettime(CLOCK_REALTIME, &ts);\n"
    "    ts.tv_sec += 3;\n"
    "    pthread_mutex_lock(&g_rmu);\n"
    "    unsigned ph = g_phase;\n"
    "    g_arrived++;\n"
    "    if (g_arrived >= 2) {\n"
    "        g_phase++; g_arrived = 0; pthread_cond_broadcast(&g_rcv);\n"
    "    } else {\n"
    "        while (g_phase == ph) {\n"
    "            if (pthread_cond_timedwait(&g_rcv, &g_rmu, &ts) == ETIMEDOUT) {\n"
    "                if (g_phase == ph) { g_timeouts++; pthread_mutex_unlock(&g_rmu); return 0; }\n"
    "                break;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    pthread_mutex_unlock(&g_rmu);\n"
    "    return 1;\n"
    "}\n"
    "int32_t fx_sync_timeouts(void) {\n"
    "    pthread_mutex_lock(&g_rmu); int t = g_timeouts; pthread_mutex_unlock(&g_rmu); return t;\n"
    "}\n"
    "int32_t fx_apply_one(int32_t x, int32_t (*f)(int32_t)) { return f(x); }\n"
    "void *fx_mk_handle(int64_t v) { return (void *)(intptr_t)v; }\n"
    "int64_t fx_hval(void *p) { return (int64_t)(intptr_t)p; }\n"
    "int64_t fx_consume(void *p) { return (int64_t)(intptr_t)p; }\n";

static char g_thr_ffi_mod[400];

static int ensure_thr_ffi_fixture(void) {
    if (g_thr_ffi_mod[0]) return 1;
    char csrc[400], so[400], mod[400], cmd[1100], mtext[2048];
    snprintf(csrc, sizeof csrc, "%s/thr_ffi_fixture.c", g_tmpdir);
    snprintf(so, sizeof so, "%s/libthr_ffi.so", g_tmpdir);
    FILE *fp = fopen(csrc, "w");
    if (!fp) return 0;
    fputs(THR_FFI_FIXTURE_C, fp);
    fclose(fp);
    snprintf(cmd, sizeof cmd, "gcc -shared -fPIC -O2 -o '%s' '%s' 2>/dev/null", so, csrc);
    if (system(cmd) != 0) return 0;
    snprintf(mod, sizeof mod, "%s/thr_ffi_mod.bx", g_tmpdir);
    snprintf(mtext, sizeof mtext,
        "foreign \"%s\": [\n"
        "  callback One: (int32) -> int32\n"
        "  func fx_apply_one(x: int32, f: One) -> int32\n"
        "  func fx_rendezvous() -> int32\n"
        "  func fx_sync_timeouts() -> int32\n"
        "  func fx_mk_handle(v: int64) -> handle\n"
        "  func fx_hval(p: handle) -> int64\n"
        "  func fx_consume(p: handle consumes) -> int64\n"
        "]\n"
        "func use_loop(h, n) -> int64: [\n"
        "    letx acc: 0\n"
        "    letx i: 0\n"
        "    cycle while i <| n: [\n"
        "        acc = acc + fx_hval(h)\n"
        "        i = i + 1\n"
        "    ]\n"
        "    <~ acc\n"
        "]\n", so);
    fp = fopen(mod, "w");
    if (!fp) return 0;
    fputs(mtext, fp);
    fclose(fp);
    snprintf(g_thr_ffi_mod, sizeof g_thr_ffi_mod, "%s", mod);
    return 1;
}

/* Diagnostic counters of the loop JIT runner (src/jit/jit_loop_runner.c). */
extern void jit_loop_runner_stats(unsigned long *entries, unsigned long *native,
                                  unsigned long *errors, unsigned long *fallback,
                                  unsigned long *compiled);

typedef struct {
    int   id;
    long  iters;
    long  bad;
    int   st;
    int   timeouts;
    pthread_barrier_t *barrier;
    char  err[256];
} CbConcArg;

static void *cb_conc_worker(void *p) {
    CbConcArg *a = (CbConcArg *)p;
    BloomXInstance *in = bloomx_create(NULL);
    if (!in) { a->st = -1; return NULL; }
    /* D1: the script imports a foreign module. */
    if (bloomx_set_capabilities(in, BX_CAP_IMPORT | BX_CAP_FFI) != BX_OK) {
        a->st = -3; bloomx_destroy(in); return NULL;
    }
    char src[1200];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "func cb(x) -> int32: [\n"
        "    letx ok: fx.fx_rendezvous()\n"
        "    letx r: -1 - x\n"
        "    if ok == 1: [ r = x * 2 + 1 ]\n"
        "    <~ r\n"
        "]\n"
        "func go(x) -> any: [ <~ fx.fx_apply_one(x, cb) ]\n"
        "func timeouts() -> any: [ <~ fx.fx_sync_timeouts() ]\n", g_thr_ffi_mod);
    if (bloomx_load_source(in, src, "cb_conc") != BX_OK) {
        a->st = -2;
        snprintf(a->err, sizeof a->err, "%s", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return NULL;
    }
    pthread_barrier_wait(a->barrier);
    for (long i = 0; i < a->iters; i++) {
        BxValue v = bxv_int(i), r;
        int st = bloomx_call(in, "go", 1, &v, &r);
        if (st != BX_OK || r.type != BX_INT || r.v.i != 2 * i + 1) {
            if (a->bad < 3)
                printf("    cb thread %d iter %ld: st=%d got=%lld want=%lld (%s)\n",
                       a->id, i, st, (long long)r.v.i, (long long)(2 * i + 1),
                       bloomx_last_error(in, NULL, NULL));
            a->bad++;
            break;   /* a timeout sentinel means the other callback never ran */
        }
    }
    BxValue tr;
    if (bloomx_call(in, "timeouts", 0, NULL, &tr) == BX_OK && tr.type == BX_INT)
        a->timeouts = (int)tr.v.i;
    else
        a->st = -4;
    bloomx_destroy(in);
    return NULL;
}

/* Each thread's BloomX callback calls fx_rendezvous(), which only returns 1
   when BOTH threads are inside their callback at the same time (3 s timeout
   -> 0 sentinel).  With a process-wide callback lock the first callback
   times out and the test fails. */
static int t_ffi_callback_concurrent(void) {
    int ok = 1;
    if (!ensure_thr_ffi_fixture()) {
        printf("    SKIP t_ffi_callback_concurrent: fixture build failed (gcc?)\n");
        return 1;
    }
    long iters = test_iters(1500);
    pthread_barrier_t bar;
    CHECK(pthread_barrier_init(&bar, NULL, 2) == 0);
    CbConcArg a = { 1, iters, 0, 0, 0, &bar, "" };
    CbConcArg b = { 2, iters, 0, 0, 0, &bar, "" };
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, cb_conc_worker, &a) == 0);
    CHECK(pthread_create(&t2, NULL, cb_conc_worker, &b) == 0);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    pthread_barrier_destroy(&bar);
    if (a.st || b.st || a.bad || b.bad || a.timeouts || b.timeouts)
        printf("    A st=%d bad=%ld to=%d err=[%s]  B st=%d bad=%ld to=%d err=[%s]\n",
               a.st, a.bad, a.timeouts, a.err, b.st, b.bad, b.timeouts, b.err);
    CHECK(a.st == 0 && b.st == 0);
    CHECK(a.bad == 0 && b.bad == 0);
    CHECK(a.timeouts == 0 && b.timeouts == 0);
    return ok;
}

/* ── 5. callback errors are isolated per instance ─────────────────────────── */

typedef struct {
    int   id;
    long  iters;
    long  bad;
    int   st;
    char  err[256];
} CbErrArg;

static void *cb_err_worker(void *p) {
    CbErrArg *a = (CbErrArg *)p;
    BloomXInstance *in = bloomx_create(NULL);
    if (!in) { a->st = -1; return NULL; }
    /* D1: the script imports a foreign module. */
    if (bloomx_set_capabilities(in, BX_CAP_IMPORT | BX_CAP_FFI) != BX_OK) {
        a->st = -3; bloomx_destroy(in); return NULL;
    }
    char src[1800];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "letx lasterr: \"\"\n"
        "func good(x) -> int32: [ <~ x * 2 ]\n"
        "func boom(x) -> int32: [ letx z: 1 / (x - x) <~ z ]\n"
        "func okpath(x) -> any: [ <~ fx.fx_apply_one(x, good) ]\n"
        "func errpath(x) -> int32: [\n"
        "    letx code: 0\n"
        "    try: [\n"
        "        letx r: fx.fx_apply_one(x, boom)\n"
        "    ] catch e: [\n"
        "        code = 1\n"
        "        lasterr = e\n"
        "    ]\n"
        "    <~ code\n"
        "]\n"
        "func geterr() -> any: [ <~ lasterr ]\n", g_thr_ffi_mod);
    if (bloomx_load_source(in, src, "cb_err") != BX_OK) {
        a->st = -2;
        snprintf(a->err, sizeof a->err, "%s", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return NULL;
    }
    for (long i = 0; i < a->iters; i++) {
        BxValue v = bxv_int(i), r;
        if (a->id == 1) {
            /* error-raising callback, caught in script */
            int st = bloomx_call(in, "errpath", 1, &v, &r);
            if (st != BX_OK || r.type != BX_INT || r.v.i != 1) {
                printf("    A errpath iter %ld: st=%d r=%lld (%s)\n", i, st,
                       (long long)r.v.i, bloomx_last_error(in, NULL, NULL));
                a->bad++; break;
            }
            BxValue e;
            if (bloomx_call(in, "geterr", 0, NULL, &e) != BX_OK || e.type != BX_STR ||
                strcmp(e.v.s, "division by zero") != 0) {
                printf("    A geterr iter %ld: type=%d s=[%s]\n", i, (int)e.type,
                       e.type == BX_STR ? e.v.s : "?");
                a->bad++; break;
            }
            st = bloomx_call(in, "okpath", 1, &v, &r);
            if (st != BX_OK || r.type != BX_INT || r.v.i != 2 * i) {
                printf("    A okpath iter %ld: st=%d r=%lld (%s)\n", i, st,
                       (long long)r.v.i, bloomx_last_error(in, NULL, NULL));
                a->bad++; break;
            }
        } else {
            /* B stays on the success path: no error may leak into it */
            int st = bloomx_call(in, "okpath", 1, &v, &r);
            if (st != BX_OK || r.type != BX_INT || r.v.i != 2 * i) {
                printf("    B okpath iter %ld: st=%d r=%lld (%s)\n", i, st,
                       (long long)r.v.i, bloomx_last_error(in, NULL, NULL));
                a->bad++; break;
            }
            if (bloomx_last_error(in, NULL, NULL)[0] != '\0') {
                printf("    B error slate not clean at iter %ld: [%s]\n", i,
                       bloomx_last_error(in, NULL, NULL));
                a->bad++; break;
            }
        }
    }
    bloomx_destroy(in);
    return NULL;
}

/* Thread A repeatedly runs a callback that raises (caught after the foreign
   call returns); thread B concurrently runs only successful callbacks.  B
   must see no failure and no error text: the error flag/buffer is per
   instance. */
static int t_ffi_callback_errors_isolated(void) {
    int ok = 1;
    if (!ensure_thr_ffi_fixture()) {
        printf("    SKIP t_ffi_callback_errors_isolated: fixture build failed (gcc?)\n");
        return 1;
    }
    long iters = test_iters(3000);
    CbErrArg a = { 1, iters, 0, 0, "" }, b = { 2, iters, 0, 0, "" };
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, cb_err_worker, &a) == 0);
    CHECK(pthread_create(&t2, NULL, cb_err_worker, &b) == 0);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    if (a.st || b.st || a.bad || b.bad)
        printf("    A st=%d bad=%ld err=[%s]  B st=%d bad=%ld err=[%s]\n",
               a.st, a.bad, a.err, b.st, b.bad, b.err);
    CHECK(a.st == 0 && b.st == 0);
    CHECK(a.bad == 0 && b.bad == 0);
    return ok;
}

/* ── 6. FFI handles belong to the instance, not the thread ────────────────── */

static BloomXInstance *g_ho_a, *g_ho_b;
static uint64_t g_ho_ha, g_ho_hb;
static int g_ho_st;
static char g_ho_err[256];

static void *ffi_handoff_worker(void *p) {
    (void)p;
    g_ho_st = 0;
    g_ho_err[0] = '\0';
    BxValue r;
    BxValue ha = bxv_handle(g_ho_ha), hb = bxv_handle(g_ho_hb);
    if (bloomx_call(g_ho_a, "val", 1, &ha, &r) != BX_OK ||
        r.type != BX_INT || r.v.i != 111) {
        g_ho_st = -1;
        snprintf(g_ho_err, sizeof g_ho_err, "A val: r=%lld (%s)", (long long)r.v.i,
                 bloomx_last_error(g_ho_a, NULL, NULL));
        return NULL;
    }
    if (bloomx_call(g_ho_b, "val", 1, &hb, &r) != BX_OK ||
        r.type != BX_INT || r.v.i != 222) {
        g_ho_st = -2;
        snprintf(g_ho_err, sizeof g_ho_err, "B val: r=%lld (%s)", (long long)r.v.i,
                 bloomx_last_error(g_ho_b, NULL, NULL));
        return NULL;
    }
    BxValue v = bxv_int(333), h;
    if (bloomx_call(g_ho_a, "mk", 1, &v, &h) != BX_OK || h.type != BX_HANDLE) {
        g_ho_st = -3;
        snprintf(g_ho_err, sizeof g_ho_err, "A mk: %s", bloomx_last_error(g_ho_a, NULL, NULL));
        return NULL;
    }
    if (bloomx_call(g_ho_a, "val", 1, &h, &r) != BX_OK || r.v.i != 333) {
        g_ho_st = -4;
        snprintf(g_ho_err, sizeof g_ho_err, "A val new: r=%lld (%s)", (long long)r.v.i,
                 bloomx_last_error(g_ho_a, NULL, NULL));
        return NULL;
    }
    v = bxv_int(444);
    if (bloomx_call(g_ho_b, "mk", 1, &v, &h) != BX_OK || h.type != BX_HANDLE) {
        g_ho_st = -5;
        snprintf(g_ho_err, sizeof g_ho_err, "B mk: %s", bloomx_last_error(g_ho_b, NULL, NULL));
        return NULL;
    }
    if (bloomx_call(g_ho_b, "val", 1, &h, &r) != BX_OK || r.v.i != 444) {
        g_ho_st = -6;
        snprintf(g_ho_err, sizeof g_ho_err, "B val new: r=%lld (%s)", (long long)r.v.i,
                 bloomx_last_error(g_ho_b, NULL, NULL));
        return NULL;
    }
    /* a fresh instance on this thread has its own empty table: A's handle is
       unknown there */
    char src[1024];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "func val(p) -> any: [ <~ fx.fx_hval(p) ]\n", g_thr_ffi_mod);
    BloomXInstance *C = bloomx_create(NULL);
    if (!C) { g_ho_st = -7; snprintf(g_ho_err, sizeof g_ho_err, "create C failed"); return NULL; }
    /* D1: C imports the same foreign module. */
    if (bloomx_set_capabilities(C, BX_CAP_IMPORT | BX_CAP_FFI) != BX_OK) {
        g_ho_st = -11; snprintf(g_ho_err, sizeof g_ho_err, "caps C failed");
        bloomx_destroy(C); return NULL;
    }
    if (bloomx_load_source(C, src, "handoff_C") != BX_OK) {
        g_ho_st = -8;
        snprintf(g_ho_err, sizeof g_ho_err, "load C: %s", bloomx_last_error(C, NULL, NULL));
        bloomx_destroy(C);
        return NULL;
    }
    if (bloomx_call(C, "val", 1, &ha, &r) == BX_OK) {
        g_ho_st = -9;
        snprintf(g_ho_err, sizeof g_ho_err, "C accepted A's handle (r=%lld)", (long long)r.v.i);
    } else if (!strstr(bloomx_last_error(C, NULL, NULL), "handle is no longer valid")) {
        g_ho_st = -10;
        snprintf(g_ho_err, sizeof g_ho_err, "C error: %s", bloomx_last_error(C, NULL, NULL));
    }
    bloomx_destroy(C);
    return NULL;
}

/* Handles created on the creating thread are valid on the thread the
   instance is handed to; two instances' handle tables do not alias. */
static int t_handles_handoff(void) {
    int ok = 1;
    if (!ensure_thr_ffi_fixture()) {
        printf("    SKIP t_handles_handoff: fixture build failed (gcc?)\n");
        return 1;
    }
    char src[1024];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "func mk(v) -> any: [ <~ fx.fx_mk_handle(v) ]\n"
        "func val(p) -> any: [ <~ fx.fx_hval(p) ]\n"
        "func eat(p) -> any: [ <~ fx.fx_consume(p) ]\n", g_thr_ffi_mod);
    BloomXInstance *A = bloomx_create(NULL);
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(A != NULL && B != NULL);
    if (!A || !B) { bloomx_destroy(A); bloomx_destroy(B); return 0; }
    /* D1: the script imports a foreign module. */
    CHECK(bloomx_set_capabilities(A, BX_CAP_IMPORT | BX_CAP_FFI) == BX_OK);
    CHECK(bloomx_set_capabilities(B, BX_CAP_IMPORT | BX_CAP_FFI) == BX_OK);
    CHECK(bloomx_load_source(A, src, "ho_A") == BX_OK);
    CHECK(bloomx_load_source(B, src, "ho_B") == BX_OK);
    BxValue v = bxv_int(111), ha = bxv_none(), r;
    CHECK(bloomx_call(A, "mk", 1, &v, &ha) == BX_OK && ha.type == BX_HANDLE);
    v = bxv_int(222);
    BxValue hb = bxv_none();
    CHECK(bloomx_call(B, "mk", 1, &v, &hb) == BX_OK && hb.type == BX_HANDLE);
    CHECK(bloomx_call(A, "val", 1, &ha, &r) == BX_OK && r.v.i == 111);
    CHECK(bloomx_call(B, "val", 1, &hb, &r) == BX_OK && r.v.i == 222);

    g_ho_a = A; g_ho_b = B; g_ho_ha = ha.v.h; g_ho_hb = hb.v.h; g_ho_st = 0;
    pthread_t t;
    CHECK(pthread_create(&t, NULL, ffi_handoff_worker, NULL) == 0);
    pthread_join(t, NULL);
    if (g_ho_st)
        printf("    handoff worker st=%d: %s\n", g_ho_st, g_ho_err);
    CHECK(g_ho_st == 0);

    /* back on the creating thread: the original handles still resolve */
    CHECK(bloomx_call(A, "val", 1, &ha, &r) == BX_OK && r.v.i == 111);
    CHECK(bloomx_call(B, "val", 1, &hb, &r) == BX_OK && r.v.i == 222);
    bloomx_destroy(A);
    bloomx_destroy(B);
    return ok;
}

/* ── 7. JIT handle fast path resolves on the executing thread ─────────────── */

static BloomXInstance *g_jh_a, *g_jh_b;
static uint64_t g_jh_ha, g_jh_hb, g_jh_dead;
static int g_jh_st;
static unsigned long g_jh_native, g_jh_entries, g_jh_fallback;
static char g_jh_err[256];

static void *jit_handoff_worker(void *p) {
    (void)p;
    g_jh_st = 0;
    g_jh_err[0] = '\0';
    BxValue r;
    BxValue ha = bxv_handle(g_jh_ha), hb = bxv_handle(g_jh_hb);
    BxValue n3 = bxv_int(3), n2 = bxv_int(2), n5 = bxv_int(5);
    unsigned long e0 = 0, nat0 = 0, er0 = 0, fb0 = 0, c0 = 0;
    jit_loop_runner_stats(&e0, &nat0, &er0, &fb0, &c0);
    /* A.use_loop compiled on thread 1 with thread 1's TLS handle table
       holding B's handle at the same (index, generation) token */
    int st = bloomx_call(g_jh_a, "run_loop", 2, (BxValue[]){ ha, n3 }, &r);
    if (st != BX_OK || r.type != BX_INT || r.v.i != 333) {
        g_jh_st = -1;
        snprintf(g_jh_err, sizeof g_jh_err, "A use_loop: st=%d r=%lld want=333 (%s)",
                 st, (long long)r.v.i, bloomx_last_error(g_jh_a, NULL, NULL));
        return NULL;
    }
    st = bloomx_call(g_jh_b, "run_loop", 2, (BxValue[]){ hb, n2 }, &r);
    if (st != BX_OK || r.type != BX_INT || r.v.i != 444) {
        g_jh_st = -2;
        snprintf(g_jh_err, sizeof g_jh_err, "B use_loop: st=%d r=%lld want=444 (%s)",
                 st, (long long)r.v.i, bloomx_last_error(g_jh_b, NULL, NULL));
        return NULL;
    }
    /* retired handle on the handing-off thread: exact error from the helper */
    st = bloomx_call(g_jh_a, "run_loop", 2, (BxValue[]){ bxv_handle(g_jh_dead), n2 }, &r);
    if (st == BX_OK) {
        g_jh_st = -3;
        snprintf(g_jh_err, sizeof g_jh_err, "dead handle accepted (r=%lld)", (long long)r.v.i);
        return NULL;
    }
    if (!strstr(bloomx_last_error(g_jh_a, NULL, NULL),
                "foreign 'fx_hval': argument 1 ('arg1') handle is no longer valid (destroyed by 'fx_consume')")) {
        g_jh_st = -4;
        snprintf(g_jh_err, sizeof g_jh_err, "dead handle error: %s",
                 bloomx_last_error(g_jh_a, NULL, NULL));
        return NULL;
    }
    st = bloomx_call(g_jh_a, "run_loop", 2, (BxValue[]){ ha, n5 }, &r);
    if (st != BX_OK || r.type != BX_INT || r.v.i != 555) {
        g_jh_st = -5;
        snprintf(g_jh_err, sizeof g_jh_err, "A use_loop after error: st=%d r=%lld want=555 (%s)",
                 st, (long long)r.v.i, bloomx_last_error(g_jh_a, NULL, NULL));
        return NULL;
    }
    unsigned long e1 = 0, nat1 = 0, er1 = 0, fb1 = 0, c1 = 0;
    jit_loop_runner_stats(&e1, &nat1, &er1, &fb1, &c1);
    g_jh_entries = e1 - e0;
    g_jh_native = nat1 - nat0;
    g_jh_fallback = fb1 - fb0;
    return NULL;
}

/* A loop taking a handle parameter is JIT-compiled.  The block is compiled
   while instance A is loaded on thread 1, where thread 1's outer handle
   table holds B's handle with the same (index, generation) token as A's.
   After handing A to thread 2 the native code must resolve A's handle in
   the EXECUTING thread's active table (A's), not a compile-time TLS address
   of thread 1 (which would yield B's pointer value 222 instead of 111). */
static int t_jit_handle_handoff(void) {
    int ok = 1;
    if (!ensure_thr_ffi_fixture()) {
        printf("    SKIP t_jit_handle_handoff: fixture build failed (gcc?)\n");
        return 1;
    }
    /* The handle loop lives in the module (mod.bx), where the foreign
       function is called by its plain name: the loop JIT only takes a
       read-only handle parameter feeding a direct foreign call (a module
       member call `fx.fx_hval(h)` inside an instance script declines it). */
    char src[1000];
    snprintf(src, sizeof src,
        "resonate \"%s\" as fx\n"
        "func mk(v) -> any: [ <~ fx.fx_mk_handle(v) ]\n"
        "func val(p) -> any: [ <~ fx.fx_hval(p) ]\n"
        "func eat(p) -> any: [ <~ fx.fx_consume(p) ]\n"
        "func run_loop(h, n) -> int64: [ <~ fx.use_loop(h, n) ]\n", g_thr_ffi_mod);
    /* B first: thread 1's outer table gets B's handle at token (1, 1) */
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(B != NULL);
    if (!B) return 0;
    /* D1: the script imports a foreign module. */
    CHECK(bloomx_set_capabilities(B, BX_CAP_IMPORT | BX_CAP_FFI) == BX_OK);
    CHECK(bloomx_load_source(B, src, "jh_B") == BX_OK);
    BxValue v = bxv_int(222), hb = bxv_none(), r;
    CHECK(bloomx_call(B, "mk", 1, &v, &hb) == BX_OK && hb.type == BX_HANDLE);

    BloomXInstance *A = bloomx_create(NULL);
    CHECK(A != NULL);
    if (!A) { bloomx_destroy(B); return 0; }
    /* D1: the script imports a foreign module. */
    CHECK(bloomx_set_capabilities(A, BX_CAP_IMPORT | BX_CAP_FFI) == BX_OK);
    CHECK(bloomx_load_source(A, src, "jh_A") == BX_OK);
    v = bxv_int(111);
    BxValue ha = bxv_none();
    CHECK(bloomx_call(A, "mk", 1, &v, &ha) == BX_OK && ha.type == BX_HANDLE);
    /* A's handle is token (1, 1) in A's own table, as is B's in B's */
    CHECK(ha.v.h == hb.v.h);
    /* thread 1 sanity: A's loop works here */
    CHECK(bloomx_call(A, "run_loop", 2, (BxValue[]){ ha, bxv_int(2) }, &r) == BX_OK && r.v.i == 222);

    /* a retired handle of A (slot 2, retired by consumes) */
    v = bxv_int(7);
    BxValue hx = bxv_none();
    CHECK(bloomx_call(A, "mk", 1, &v, &hx) == BX_OK && hx.type == BX_HANDLE);
    CHECK(bloomx_call(A, "eat", 1, &hx, &r) == BX_OK && r.type == BX_INT && r.v.i == 7);

    g_jh_a = A; g_jh_b = B; g_jh_ha = ha.v.h; g_jh_hb = hb.v.h; g_jh_dead = hx.v.h;
    g_jh_st = 0; g_jh_native = 0; g_jh_entries = 0; g_jh_fallback = 0;
    pthread_t t;
    CHECK(pthread_create(&t, NULL, jit_handoff_worker, NULL) == 0);
    pthread_join(t, NULL);
    if (g_jh_st)
        printf("    jit handoff worker st=%d: %s\n", g_jh_st, g_jh_err);
    CHECK(g_jh_st == 0);
    printf("    loop JIT on thread 2: entries=%lu native=%lu fallback=%lu\n",
           g_jh_entries, g_jh_native, g_jh_fallback);
    CHECK(g_jh_native >= 3);
    bloomx_destroy(A);
    bloomx_destroy(B);
    return ok;
}

int main(void) {
    snprintf(g_tmpdir, sizeof g_tmpdir, "/tmp/bx_embed_threads_test_%ld", (long)getpid());
    if (mkdir(g_tmpdir, 0700) != 0) {
        printf("cannot create temp dir %s\n", g_tmpdir);
        return 2;
    }
    struct { const char *name; int (*fn)(void); } tests[] = {
        { "t_two_threads", t_two_threads },
        { "t_interleave",  t_interleave  },
        { "t_handoff",     t_handoff     },
        { "t_ffi_callback_concurrent",     t_ffi_callback_concurrent     },
        { "t_ffi_callback_errors_isolated", t_ffi_callback_errors_isolated },
        { "t_handles_handoff",             t_handles_handoff             },
        { "t_jit_handle_handoff",          t_jit_handle_handoff          },
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int ok = tests[i].fn();
        printf("%s  %s\n", ok ? "PASS" : "FAIL", tests[i].name);
        if (ok) g_pass++; else g_fail++;
    }
    char cmd[512];
    snprintf(cmd, sizeof cmd, "rm -rf %s", g_tmpdir);
    if (system(cmd) != 0) { /* best-effort cleanup */ }
    printf("\n  Embed thread results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
