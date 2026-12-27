/*
 * tools/embed_limit_test.c — sandbox: per-instance execution time and memory
 * limits (time since round 1, memory since round 4).
 *
 * Contract (embed.h / docs/archive/embedding/SANDBOX_LIMITS_PROPOSAL.md):
 *   - bloomx_set_limits(in, {time_ms, mem_bytes}) is optional and must be
 *     called before the first bloomx_load_source / bloomx_load_file /
 *     bloomx_call on the instance.  time_ms == 0 means no time limit.
 *     mem_bytes == 0 selects the automatic default of 64 MiB of script memory
 *     per instance (a fresh instance starts with that default even if
 *     bloomx_set_limits is never called); BX_MEM_UNLIMITED opts out; any other
 *     value is a manual budget in bytes.
 *   - The time budget applies to each outermost load/call; the memory budget
 *     is live script memory held by the instance (allocated minus freed).
 *   - When either limit is exceeded the uncatchable error E901 ends that call
 *     and bloomx_call returns BX_ERR_LIMIT (5).  The instance is then dead:
 *     every later bloomx_call / bloomx_load_source / bloomx_load_file returns
 *     BX_ERR_LIMIT with the same message until bloomx_destroy().  The one
 *     exception is a host-side bloomx_set() whose value does not fit: it
 *     returns BX_ERR_LIMIT, stores nothing and leaves the instance usable.
 *   - try/catch does not catch the limit errors.
 *   - A limited instance never affects a second instance.
 *   - Time-unlimited instances never start the watchdog thread and compile no
 *     checkpoints (zero cost, measured separately with loop_probe).
 *   - D4: a memory-limit abort inside proc.run kills and reaps the child's
 *     process group, closes the pipes and frees the capture buffers before
 *     the error unwinds; no child, grandchild or fd is left behind.
 *   - D2: blocking operations report a budget overrun when they return:
 *     sys.sleep is clamped to the remaining budget, a slow host callback
 *     ends the call with BX_ERR_LIMIT right after it returns, and proc.run
 *     is killed (child process group) with E901 when the script budget runs
 *     out.  Without a time limit proc.run uses the instance's default timeout
 *     (BX_PROC_DEFAULT_TIMEOUT_MS, bloomx_set_proc_timeout): a catchable
 *     runtime error, instance usable afterwards.
 *   - Fork: a child that calls into a limited instance gets its own watchdog
 *     budget; a child whose parent forked in the middle of a limited call
 *     aborts that call at the next checkpoint (stop flag set by the atfork
 *     child handler).  A child may call bloomx_after_fork() explicitly
 *     (idempotent when libc already ran pthread_atfork handlers).
 *
 * Built and run by `make test-embed` (plain) and `make test-embed-tsan`.
 * Fork tests and the exact thread-count checks run only in non-sanitized
 * builds (ThreadSanitizer cannot fork; sanitizer runtimes add threads).
 */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
#define BX_LIM_SANITIZED 0
#include <sys/wait.h>
#else
#define BX_LIM_SANITIZED 1
#endif

#include "../src/embed.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("    FAIL %s:%d: %s\n", __func__, __LINE__, #cond); \
        ok = 0; \
    } \
} while (0)

#define LIMIT_CODE "E901"

static double mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Threads count of this process from /proc/self/status (Linux); -1 if n/a. */
static int thread_count(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    int n = -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "Threads:", 8) == 0) {
            n = atoi(line + 8);
            break;
        }
    }
    fclose(f);
    return n;
}

/* add(a, b) + spin() (infinite while) + spin_n(n) (bounded, JIT times loop) */
static const char *SRC_SPIN =
    "func add(a, b) -> int: [ <~ a + b ]\n"
    "func spin() -> int: [\n"
    "    letx t: 0\n"
    "    cycle while true: [\n"
    "        t = t + 1\n"
    "    ]\n"
    "    <~ t\n"
    "]\n"
    "func spin_n(n) -> int: [\n"
    "    letx t: 0\n"
    "    cycle n: [\n"
    "        t = t + 1\n"
    "    ]\n"
    "    <~ t\n"
    "]\n";

/* Create an instance, set a time limit, load source.  NULL on any failure. */
static BloomXInstance *make_limited(uint64_t ms, const char *src) {
    BloomXInstance *in = bloomx_create(NULL);
    if (!in) return NULL;
    /* Time-limit tests: these scripts deliberately allocate more than the
       64 MiB default memory budget (e.g. the 1.3M-element list in t_jit_each
       that makes the loop slow enough to time), so opt out of the memory
       limit here.  Memory limits have their own tests. */
    BxLimits lim = { ms, BX_MEM_UNLIMITED };
    if (bloomx_set_limits(in, &lim) != BX_OK) {
        printf("    set_limits failed: %s\n", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return NULL;
    }
    int st = bloomx_load_source(in, src, "limit");
    if (st != BX_OK) {
        printf("    load failed: st=%d %s (%s)\n", st,
               bloomx_last_error(in, NULL, NULL), bloomx_error_code(in));
        bloomx_destroy(in);
        return NULL;
    }
    return in;
}

/* Call fn and require BX_ERR_LIMIT, code E901, the "(N ms)" text and a
   plausible elapsed time (lower bound slop for timer granularity). */
static int call_expect_limit(BloomXInstance *in, const char *fn, int argc,
                             const BxValue *argv, double min_ms, double max_ms,
                             int want_line, const char *ms_text) {
    BxValue r = bxv_int(-1);
    double t0 = mono_ms();
    int st = bloomx_call(in, fn, argc, argv, &r);
    double el = mono_ms() - t0;
    int ok = 1;
    if (st != BX_ERR_LIMIT) {
        printf("    FAIL %s: st=%d want BX_ERR_LIMIT (%d) err=[%s] code=[%s]\n",
               fn, st, BX_ERR_LIMIT, bloomx_last_error(in, NULL, NULL),
               bloomx_error_code(in));
        return 0;
    }
    int line = 0, col = 0;
    const char *msg = bloomx_last_error(in, &line, &col);
    if (strcmp(bloomx_error_code(in), LIMIT_CODE) != 0) {
        printf("    FAIL %s: code=[%s] want %s\n", fn, bloomx_error_code(in),
               LIMIT_CODE);
        ok = 0;
    }
    if (!strstr(msg, "execution time limit exceeded") ||
        !strstr(msg, ms_text)) {
        printf("    FAIL %s: message=[%s] want ...execution time limit exceeded...%s...\n",
               fn, msg, ms_text);
        ok = 0;
    }
    if (want_line && line <= 0) {
        printf("    FAIL %s: line=%d want > 0\n", fn, line);
        ok = 0;
    }
    if (!(el >= min_ms && el < max_ms)) {
        printf("    FAIL %s: elapsed %.1f ms not in [%.0f, %.0f)\n",
               fn, el, min_ms, max_ms);
        ok = 0;
    }
    return ok;
}

/* ── 1. unlimited instance: no watchdog thread, zeroed limits OK ─────────── */

static int t_unlimited_no_watchdog(void) {
    int ok = 1;
#if !BX_LIM_SANITIZED
    int before = thread_count();
    CHECK(before == 1);              /* must run before any limited instance */
#endif
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;

    /* {0, 0}: no time limit (watchdog never starts) + the 64 MiB automatic
       memory default; this script allocates far less. */
    BxLimits zero = { 0, 0 };
    CHECK(bloomx_set_limits(in, &zero) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_SPIN, "unlimited") == BX_OK);

    BxValue a[2] = { bxv_int(20), bxv_int(22) }, r = bxv_none();
    CHECK(bloomx_call(in, "add", 2, a, &r) == BX_OK &&
          r.type == BX_INT && r.v.i == 42);
    BxValue n = bxv_int(2000000);
    CHECK(bloomx_call(in, "spin_n", 1, &n, &r) == BX_OK && r.v.i == 2000000);

#if !BX_LIM_SANITIZED
    int after = thread_count();
    CHECK(after == before);          /* the watchdog was never started */
#endif
    bloomx_destroy(in);
    return ok;
}

/* ── 2. bloomx_set_limits argument / timing rules ────────────────────────── */

static int t_set_limits_rules(void) {
    int ok = 1;
    BxLimits lim = { 40, 0 };
    CHECK(bloomx_set_limits(NULL, &lim) == BX_ERR_ARGUMENT);

    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    CHECK(bloomx_set_limits(in, NULL) == BX_ERR_ARGUMENT);
    BxLimits huge = { UINT64_MAX, 0 };
    CHECK(bloomx_set_limits(in, &huge) == BX_ERR_ARGUMENT);
    /* D20: the largest budget that passes time_ms*1e6 <= UINT64_MAX (~584
       years) would still wrap now + budget -> rejected too; 10 years is fine */
    BxLimits warp = { UINT64_MAX / 1000000ULL, 0 };
    CHECK(bloomx_set_limits(in, &warp) == BX_ERR_ARGUMENT);
    BxLimits ten_years = { 10ULL * 365 * 24 * 3600 * 1000, 0 };
    CHECK(bloomx_set_limits(in, &ten_years) == BX_OK);
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);          /* set ... */
    BxLimits zero = { 0, 0 };
    CHECK(bloomx_set_limits(in, &zero) == BX_OK);         /* ... and cleared:
                                       no time limit, 64 MiB memory default */
    /* mem_bytes alone (time_ms 0): no time limit, manual 1 MiB budget */
    BxLimits memonly = { 0, 1024ULL * 1024ULL };
    CHECK(bloomx_set_limits(in, &memonly) == BX_OK);

    CHECK(bloomx_load_source(in, SRC_SPIN, "rules") == BX_OK);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) != 0);
    BxValue n = bxv_int(200000), r = bxv_int(-1);
    CHECK(bloomx_call(in, "spin_n", 1, &n, &r) == BX_OK && r.v.i == 200000);

    /* after the first load the limits are locked */
    CHECK(bloomx_set_limits(in, &lim) == BX_ERR_ARGUMENT);
    CHECK(bloomx_set_limits(in, &zero) == BX_ERR_ARGUMENT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) != 0);
    /* ... and the instance still works unlimited */
    CHECK(bloomx_call(in, "spin_n", 1, &n, &r) == BX_OK && r.v.i == 200000);
    bloomx_destroy(in);

    /* get/set before the first load do not lock the limits or start anything */
    BloomXInstance *in2 = bloomx_create(NULL);
    CHECK(in2 != NULL);
    if (!in2) return ok;
    BxValue v = bxv_int(7), out = bxv_none();
    CHECK(bloomx_set(in2, "x", &v) == BX_OK);
    CHECK(bloomx_get(in2, "x", &out) == BX_OK && out.v.i == 7);
    CHECK(bloomx_set_limits(in2, &lim) == BX_OK);
    CHECK(bloomx_load_source(in2, "func noop() -> int: [ <~ 1 ]\n", "rules2") == BX_OK);
    CHECK(bloomx_set_limits(in2, &lim) == BX_ERR_ARGUMENT);
    bloomx_destroy(in2);
    return ok;
}

/* ── 3. JIT while loop: limit fires, instance is dead afterwards ─────────── */

static int t_jit_while_dead(void) {
    int ok = 1;
    BloomXInstance *in = make_limited(40, SRC_SPIN);
    CHECK(in != NULL);
    if (!in) return 0;

    CHECK(call_expect_limit(in, "spin", 0, NULL, 30.0, 3000.0, 1, "(40 ms)"));
    char first_msg[512];
    snprintf(first_msg, sizeof first_msg, "%s", bloomx_last_error(in, NULL, NULL));
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
#if !BX_LIM_SANITIZED
    CHECK(thread_count() >= 2);      /* the lazy watchdog thread is up now */
#endif

    /* Dead: every later call / load fails with BX_ERR_LIMIT and the first text. */
    BxValue a[2] = { bxv_int(1), bxv_int(2) }, r = bxv_none();
    CHECK(bloomx_call(in, "add", 2, a, &r) == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strcmp(bloomx_last_error(in, NULL, NULL), first_msg) == 0);
    CHECK(bloomx_call(in, "spin", 0, NULL, NULL) == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_last_error(in, NULL, NULL), first_msg) == 0);
    CHECK(bloomx_load_source(in, "letx z: 1\n", "dead") == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(bloomx_load_file(in, "/nonexistent/limit_test_dead.bx") == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    /* get/set still work on a dead instance */
    CHECK(bloomx_set(in, "after", &a[0]) == BX_OK);
    BloomXInstance *keep = in; (void)keep;
    bloomx_destroy(in);              /* destroy is safe after a limit */
    return ok;
}

/* ── 4. try/catch does not catch the limit ───────────────────────────────── */

static int t_try_catch(void) {
    int ok = 1;
    /* spin_try: try body is JIT-able (the loop runs in the JIT and the try
       runs in the interpreter).
       spin_try_list: the list store keeps the loop body out of the JIT
       subset, so both the loop and the try run in the interpreter.
       spin_try_nested: two interpreted try blocks around the loop. */
    static const char *src =
        "func catch_ok() -> int: [\n"
        "    letx caught: 0\n"
        "    try: [\n"
        "        assert(false, \"ordinary\")\n"
        "    ] catch e: [\n"
        "        caught = 1\n"
        "    ]\n"
        "    <~ caught\n"
        "]\n"
        "func spin_try() -> int: [\n"
        "    letx t: 0\n"
        "    letx caught: 0\n"
        "    try: [\n"
        "        cycle while true: [\n"
        "            t = t + 1\n"
        "        ]\n"
        "    ] catch e: [\n"
        "        caught = 1\n"
        "    ]\n"
        "    <~ caught\n"
        "]\n"
        "func spin_try_list() -> int: [\n"
        "    letx t: 0\n"
        "    letx caught: 0\n"
        "    letx l: /[0]\n"
        "    try: [\n"
        "        cycle while true: [\n"
        "            t = t + 1\n"
        "            l[0] = t\n"
        "        ]\n"
        "    ] catch e: [\n"
        "        caught = 1\n"
        "    ]\n"
        "    <~ caught\n"
        "]\n"
        "func spin_try_nested() -> int: [\n"
        "    letx t: 0\n"
        "    letx caught: 0\n"
        "    letx l: /[0]\n"
        "    try: [\n"
        "        try: [\n"
        "            cycle while true: [\n"
        "                t = t + 1\n"
        "                l[0] = t\n"
        "            ]\n"
        "        ] catch e1: [\n"
        "            caught = 1\n"
        "        ]\n"
        "    ] catch e2: [\n"
        "        caught = 2\n"
        "    ]\n"
        "    <~ caught\n"
        "]\n";
    /* Ordinary errors must still be caught by an ordinary try (the guard is
       only special for the uncatchable limit error). */
    BloomXInstance *in = make_limited(1000, src);
    CHECK(in != NULL);
    if (!in) return 0;
    BxValue r = bxv_int(-1);
    CHECK(bloomx_call(in, "catch_ok", 0, NULL, &r) == BX_OK && r.v.i == 1);
    bloomx_destroy(in);

    /* A caught limit would have made the call return OK with 1 or 2.  One
       fresh instance per function: the instance dies on the first E901. */
    static const char *fns[] = { "spin_try", "spin_try_list", "spin_try_nested" };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        in = make_limited(40, src);
        CHECK(in != NULL);
        if (!in) continue;
        CHECK(call_expect_limit(in, fns[i], 0, NULL, 30.0, 3000.0, 0, "(40 ms)"));
        bloomx_destroy(in);
    }
    return ok;
}

/* ── 5. JIT `cycle n` (times loop) ───────────────────────────────────────── */

static int t_jit_times(void) {
    int ok = 1;
    BloomXInstance *in = make_limited(40, SRC_SPIN);
    CHECK(in != NULL);
    if (!in) return 0;
    BxValue n = bxv_int(1000000000000LL);
    CHECK(call_expect_limit(in, "spin_n", 1, &n, 30.0, 3000.0, 1, "(40 ms)"));
    bloomx_destroy(in);
    return ok;
}

/* ── 6. JIT `cycle each` over a large literal list ───────────────────────── */

/* List literals are capped at 255 elements, so the list is grown by doubling
   with list.merge (a native builtin), then walked by one `cycle each` loop
   whose body is slow enough (a serial `% 7` chain) that the loop dominates
   the call.  The budget is calibrated from an unlimited run: T/4 lands the
   deadline about a quarter of the way in, i.e. at the each-loop header
   checkpoint while the loop is running. */
static int t_jit_each(void) {
    int ok = 1;
    enum { MERGES = 17, ELEMS = 10 << MERGES };     /* 1,310,720 */
    char src[4096];
    int p = snprintf(src, sizeof src,
        "func sum_all() -> int: [\n"
        "    letx xs: /[1,1,1,1,1,1,1,1,1,1]\n");
    for (int i = 0; i < MERGES; i++)
        p += snprintf(src + p, sizeof src - (size_t)p,
                      "    xs = list.merge(xs, xs)\n");
    snprintf(src + p, sizeof src - (size_t)p,
        "    letx total: 0\n"
        "    cycle each x in xs: [\n"
        "        total = total + (x * 3) / 2 + (total %% 7)\n"
        "    ]\n"
        "    <~ total\n"
        "]\n");

    /* Reference result of the same recurrence over the same element count. */
    int64_t want = 0;
    for (int i = 0; i < ELEMS; i++) want = want + (1 * 3) / 2 + want % 7;

    /* Calibration run: unlimited instance, one full call = T ms. */
    BloomXInstance *cal = bloomx_create(NULL);
    CHECK(cal != NULL);
    if (!cal) return 0;
    BxLimits cal_lim = { 0, BX_MEM_UNLIMITED };   /* see make_limited() */
    CHECK(bloomx_set_limits(cal, &cal_lim) == BX_OK);
    int st = bloomx_load_source(cal, src, "each");
    CHECK(st == BX_OK);
    if (st != BX_OK)
        printf("    load: %s\n", bloomx_last_error(cal, NULL, NULL));
    BxValue r = bxv_int(-1);
    double t0 = mono_ms();
    st = bloomx_call(cal, "sum_all", 0, NULL, &r);
    double full = mono_ms() - t0;
    CHECK(st == BX_OK);
    if (st == BX_OK) CHECK(r.type == BX_INT && r.v.i == want);
    bloomx_destroy(cal);

    uint64_t ms = (uint64_t)(full / 4.0);
    if (ms < 2) ms = 2;
    printf("    each: full call %.1f ms (total %lld), limit %llu ms\n",
           full, (long long)want, (unsigned long long)ms);

    BloomXInstance *in = make_limited(ms, src);
    CHECK(in != NULL);
    if (!in) return 0;
    char ms_text[48];
    snprintf(ms_text, sizeof ms_text, "(%llu ms)", (unsigned long long)ms);
    CHECK(call_expect_limit(in, "sum_all", 0, NULL, (double)ms * 0.6,
                            3000.0, 1, ms_text));
    bloomx_destroy(in);
    return ok;
}

/* ── 7. function entry checkpoint: recursive fib(40) ─────────────────────── */

static int t_func_entry(void) {
    int ok = 1;
    static const char *src =
        "func fib(n: int) -> int: [\n"
        "    if n <= 1: [\n"
        "        <~ n\n"
        "    ]\n"
        "    <~ fib(n - 1) + fib(n - 2)\n"
        "]\n";
    BloomXInstance *in = make_limited(30, src);
    CHECK(in != NULL);
    if (!in) return 0;
    BxValue n = bxv_int(40);
    CHECK(call_expect_limit(in, "fib", 1, &n, 20.0, 3000.0, 1, "(30 ms)"));
    bloomx_destroy(in);
    return ok;
}

/* ── 8. top-level loop during bloomx_load_source ─────────────────────────── */

static int t_top_loop(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 40, 0 };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    static const char *src =
        "letx i: 0\n"
        "cycle while true: [\n"
        "    i = i + 1\n"
        "]\n";
    double t0 = mono_ms();
    int st = bloomx_load_source(in, src, "toploop");
    double el = mono_ms() - t0;
    CHECK(st == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                 "execution time limit exceeded (40 ms)") != NULL);
    CHECK(el >= 30.0 && el < 3000.0);
    /* dead after a limit hit during load */
    CHECK(bloomx_load_source(in, "letx j: 2\n", "toploop2") == BX_ERR_LIMIT);
    CHECK(bloomx_call(in, "nothere", 0, NULL, NULL) == BX_ERR_LIMIT);
    bloomx_destroy(in);
    return ok;
}

/* ── 9. interpreter path: loop body calls a host function ────────────────── */

static int host_tick(BloomXInstance *in, void *ud, int argc,
                     const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv;
    *ret = bxv_int(1);
    return 0;
}

static int t_interp(void) {
    int ok = 1;
    static const char *src =
        "func spin_host() -> int: [\n"
        "    letx n: 0\n"
        "    cycle while true: [\n"
        "        n = n + host_tick()\n"
        "    ]\n"
        "    <~ n\n"
        "]\n";
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 40, 0 };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_register(in, "host_tick", host_tick, NULL) == BX_OK);
    CHECK(bloomx_load_source(in, src, "interp") == BX_OK);
    CHECK(call_expect_limit(in, "spin_host", 0, NULL, 30.0, 3000.0, 1, "(40 ms)"));
    bloomx_destroy(in);
    return ok;
}

/* ── 10. a limited instance on one thread never affects another instance ─── */

typedef struct {
    int    st;          /* atomic: 0 while running, then bloomx_call status */
    char   code[16];
    double el;
} LimitWorkerArg;

static void *limit_worker(void *p) {
    LimitWorkerArg *a = (LimitWorkerArg *)p;
    BloomXInstance *in = make_limited(50, SRC_SPIN);
    if (!in) {
        __atomic_store_n(&a->st, -1, __ATOMIC_RELEASE);
        return NULL;
    }
    BxValue r = bxv_int(-1);
    double t0 = mono_ms();
    int st = bloomx_call(in, "spin", 0, NULL, &r);
    a->el = mono_ms() - t0;
    snprintf(a->code, sizeof a->code, "%s", bloomx_error_code(in));
    __atomic_store_n(&a->st, st, __ATOMIC_RELEASE);
    bloomx_destroy(in);
    return NULL;
}

static int t_independent(void) {
    int ok = 1;
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(B != NULL);
    if (!B) return 0;
    CHECK(bloomx_load_source(B, SRC_SPIN, "independent") == BX_OK);

    LimitWorkerArg wa;
    memset(&wa, 0, sizeof wa);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, limit_worker, &wa) == 0);

    int calls = 0, bad = 0;
    double t0 = mono_ms();
    BxValue a[2], r = bxv_none();
    while (__atomic_load_n(&wa.st, __ATOMIC_ACQUIRE) == 0 &&
           mono_ms() - t0 < 3000.0) {
        a[0] = bxv_int(calls);
        a[1] = bxv_int(1);
        int st = bloomx_call(B, "add", 2, a, &r);
        if (st != BX_OK || r.type != BX_INT || r.v.i != calls + 1) bad++;
        calls++;
    }
    pthread_join(th, NULL);

    CHECK(wa.st == BX_ERR_LIMIT);
    CHECK(strcmp(wa.code, LIMIT_CODE) == 0);
    CHECK(wa.el >= 40.0 && wa.el < 3000.0);
    CHECK(calls > 0 && bad == 0);
    /* B is unaffected: still unlimited and alive */
    a[0] = bxv_int(40);
    a[1] = bxv_int(2);
    CHECK(bloomx_call(B, "add", 2, a, &r) == BX_OK && r.v.i == 42);
    bloomx_destroy(B);
    return ok;
}

/* ── 11. fork: child between calls, parent and child both limited ────────── */

#if !BX_LIM_SANITIZED

static int wait_child_ok(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) {
        printf("    waitpid failed\n");
        return 0;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 1;
    printf("    child failed: %s %d\n", WIFEXITED(st) ? "exit" : "signal",
           WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
    return 0;
}

static int t_fork_between_calls(void) {
    int ok = 1;
    for (int variant = 0; variant < 2; variant++) {
        BloomXInstance *in = make_limited(60, SRC_SPIN);
        CHECK(in != NULL);
        if (!in) return 0;
        BxValue a[2] = { bxv_int(2), bxv_int(5) }, r = bxv_none();
        CHECK(bloomx_call(in, "add", 2, a, &r) == BX_OK && r.v.i == 7);

        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            /* variant 0: explicit bloomx_after_fork(); variant 1: rely on the
               pthread_atfork child handler alone. */
            if (variant == 0) bloomx_after_fork();
            BxValue cr = bxv_int(-1);
            int st = bloomx_call(in, "spin", 0, NULL, &cr);
            int good = (st == BX_ERR_LIMIT) &&
                       strcmp(bloomx_error_code(in), LIMIT_CODE) == 0;
            if (!good)
                printf("    child: st=%d code=[%s] err=[%s]\n", st,
                       bloomx_error_code(in), bloomx_last_error(in, NULL, NULL));
            bloomx_destroy(in);
            fflush(NULL);
            _exit(good ? 0 : 3);
        }
        CHECK(pid > 0);
        if (pid > 0) CHECK(wait_child_ok(pid));

        /* the parent's instance is untouched by the child and still limited */
        CHECK(bloomx_call(in, "add", 2, a, &r) == BX_OK && r.v.i == 7);
        CHECK(call_expect_limit(in, "spin", 0, NULL, 45.0, 3000.0, 1, "(60 ms)"));
        bloomx_destroy(in);
    }
    return ok;
}

/* ── 12. fork in the middle of a limited call ────────────────────────────────
   The forking thread is inside a limited, interpreted loop (host_step is a
   host function).  The atfork child handler sets stop=1 on the active entry,
   so the child aborts the interrupted call at its next checkpoint instead of
   running without a watchdog.  The parent keeps going until its own deadline. */

static volatile int g_fork_at = 0;        /* host_step call number that forks */
static int          g_step_calls = 0;
static int          g_in_child = 0;
static pid_t        g_child_pid = 0;

static int host_step(BloomXInstance *in, void *ud, int argc,
                     const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv;
    *ret = bxv_int(1);
    g_step_calls++;
    if (g_fork_at > 0 && g_step_calls == g_fork_at) {
        g_fork_at = 0;
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            g_in_child = 1;               /* child: keep running the script */
        } else {
            g_child_pid = pid;
        }
    }
    return 0;
}

static int t_fork_during_call(void) {
    int ok = 1;
    static const char *src =
        "func spin_fork() -> int: [\n"
        "    letx n: 0\n"
        "    cycle while true: [\n"
        "        n = n + host_step()\n"
        "    ]\n"
        "    <~ n\n"
        "]\n";
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 60, 0 };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_register(in, "host_step", host_step, NULL) == BX_OK);
    CHECK(bloomx_load_source(in, src, "forkcall") == BX_OK);

    g_step_calls = 0;
    g_in_child = 0;
    g_child_pid = 0;
    g_fork_at = 2000;

    BxValue r = bxv_none();
    double t0 = mono_ms();
    int st = bloomx_call(in, "spin_fork", 0, NULL, &r);
    double el = mono_ms() - t0;

    if (g_in_child) {
        /* Child: the stop flag set at fork must abort the call (no watchdog
           thread exists in this child yet). */
        int good = (st == BX_ERR_LIMIT) &&
                   strcmp(bloomx_error_code(in), LIMIT_CODE) == 0;
        if (!good)
            printf("    child: st=%d code=[%s] err=[%s]\n", st,
                   bloomx_error_code(in), bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        fflush(NULL);
        _exit(good ? 0 : 3);
    }

    CHECK(st == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(el >= 45.0 && el < 3000.0);
    CHECK(g_child_pid > 0);
    if (g_child_pid > 0) CHECK(wait_child_ok(g_child_pid));
    bloomx_destroy(in);
    return ok;
}

#endif /* !BX_LIM_SANITIZED */

/* ── 13-18. round 4: per-instance memory budget ──────────────────────────── */

/* Script used by the memory tests.  grow_double doubles a string until the
   budget stops it; grow_global appends 64-byte chunks to a global (the budget
   ends the loop); temp allocates and drops; keep stores a string in a global;
   drop_keep releases it.  `grow_catch` wraps the growing loop in try/catch to
   prove the limit error is uncatchable. */
#define SRC_MEM_PLAIN \
    "letx g_s: \"\"\n" \
    "letx caught: 0\n" \
    "func grow_double() -> int: [\n" \
    "    letx s: str.repeat(\"x\", 1024)\n" \
    "    cycle while true: [\n" \
    "        s = s + s\n" \
    "    ]\n" \
    "    <~ str.len(s)\n" \
    "]\n" \
    "func grow_global(n) -> int: [\n" \
    "    letx chunk: str.repeat(\"x\", 64)\n" \
    "    cycle n: [\n" \
    "        g_s = g_s + chunk\n" \
    "    ]\n" \
    "    <~ str.len(g_s)\n" \
    "]\n" \
    "func small() -> int: [ <~ 7 ]\n" \
    "func ping() -> int: [ <~ 42 ]\n" \
    "func temp(n) -> int: [\n" \
    "    letx s: str.repeat(\"x\", n)\n" \
    "    <~ str.len(s)\n" \
    "]\n" \
    "func keep(n) -> int: [\n" \
    "    g_s = str.repeat(\"y\", n)\n" \
    "    <~ str.len(g_s)\n" \
    "]\n" \
    "func drop_keep() -> int: [\n" \
    "    g_s = \"\"\n" \
    "    <~ 0\n" \
    "]\n" \
    "func huge() -> int: [\n" \
    "    letx s: str.repeat(\"x\", 1048576)\n" \
    "    cycle 7: [\n" \
    "        s = s + s\n" \
    "    ]\n" \
    "    <~ str.len(s)\n" \
    "]\n" \
    "func grow_catch() -> int: [\n" \
    "    try: [\n" \
    "        letx s: str.repeat(\"x\", 1024)\n" \
    "        cycle while true: [\n" \
    "            s = s + s\n" \
    "        ]\n" \
    "    ] catch e: [\n" \
    "        caught = 1\n" \
    "    ]\n" \
    "    <~ 0\n" \
    "]\n"

/* Extra functions for the host-function tests (host_fill is registered from
   C before the load). */
#define SRC_MEM_HOST_EXTRA \
    "func call_host_fill() -> int: [\n" \
    "    letx rc: host_fill()\n" \
    "    <~ rc + 100\n" \
    "]\n" \
    "func call_host_fill_catch() -> int: [\n" \
    "    try: [\n" \
    "        letx rc: host_fill()\n" \
    "    ] catch e: [\n" \
    "        caught = 1\n" \
    "    ]\n" \
    "    <~ 5\n" \
    "]\n"

/* Minimal script (small compile baseline) for the tight 256 KiB budget. */
static const char *SRC_MEM_CATCH =
    "letx caught: 0\n"
    "func ping() -> int: [ <~ 42 ]\n"
    "func grow_catch() -> int: [\n"
    "    try: [\n"
    "        letx s: str.repeat(\"x\", 1024)\n"
    "        cycle while true: [\n"
    "            s = s + s\n"
    "        ]\n"
    "    ] catch e: [\n"
    "        caught = 1\n"
    "    ]\n"
    "    <~ 0\n"
    "]\n";

static const char *SRC_MEM      = SRC_MEM_PLAIN;
static const char *SRC_MEM_HOST = SRC_MEM_PLAIN SRC_MEM_HOST_EXTRA;

/* Call fn and require BX_ERR_LIMIT, code E901 and the "memory limit exceeded
   (N bytes)" message with N == bytes; the caller's result value must be left
   untouched. */
static int call_expect_mem_limit(BloomXInstance *in, const char *fn, int argc,
                                 const BxValue *argv, unsigned long long bytes) {
    int ok = 1;
    char want[64];
    snprintf(want, sizeof want, "memory limit exceeded (%llu bytes)", bytes);
    BxValue r = bxv_int(-1);
    int st = bloomx_call(in, fn, argc, argv, &r);
    if (st != BX_ERR_LIMIT || r.type != BX_INT || r.v.i != -1) {
        printf("    FAIL %s: status %d (want %d), ret type %d\n", fn, st,
               BX_ERR_LIMIT, (int)r.type);
        ok = 0;
    }
    if (strcmp(bloomx_error_code(in), LIMIT_CODE) != 0) {
        printf("    FAIL %s: code %s (want %s)\n", fn, bloomx_error_code(in), LIMIT_CODE);
        ok = 0;
    }
    const char *msg = bloomx_last_error(in, NULL, NULL);
    if (!strstr(msg, want)) {
        printf("    FAIL %s: message \"%s\" lacks \"%s\"\n", fn, msg, want);
        ok = 0;
    }
    return ok;
}

/* ── 13. automatic default: 64 MiB per instance, no set_limits call ──────── */

static int t_mem_default(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    CHECK(bloomx_load_source(in, SRC_MEM, "mem") == BX_OK);
    /* No bloomx_set_limits call: the 64 MiB default applies. */
    ok = call_expect_mem_limit(in, "grow_double", 0, NULL, 67108864ULL) && ok;

    /* Dead afterwards: every call / load reports the same limit, and the
       caller's result value is left alone. */
    BxValue r = bxv_int(-1);
    CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "(67108864 bytes)") != NULL);
    CHECK(r.type == BX_INT && r.v.i == -1);
    CHECK(bloomx_load_source(in, "func f() -> int: [ <~ 1 ]\n", "dead") == BX_ERR_LIMIT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL), "(67108864 bytes)") != NULL);
    bloomx_destroy(in);

    /* A second fresh instance is independent: it runs, then hits its own
       default budget. */
    BloomXInstance *b = bloomx_create(NULL);
    CHECK(b != NULL);
    if (!b) return 0;
    CHECK(bloomx_load_source(b, SRC_MEM, "mem") == BX_OK);
    r = bxv_int(-1);
    CHECK(bloomx_call(b, "ping", 0, NULL, &r) == BX_OK && r.v.i == 42);
    ok = call_expect_mem_limit(b, "grow_double", 0, NULL, 67108864ULL) && ok;
    bloomx_destroy(b);
    return ok;
}

/* ── 14. manual budget: a 1 MiB instance dies when a loop outgrows it ────── */

static int t_mem_manual(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 0, 1048576ULL };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_MEM, "mem") == BX_OK);
    BxValue r = bxv_int(-1);
    CHECK(bloomx_call(in, "small", 0, NULL, &r) == BX_OK && r.v.i == 7);

    BxValue n = bxv_int(1000000);
    r = bxv_int(-1);
    int st = bloomx_call(in, "grow_global", 1, &n, &r);
    CHECK(st == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                 "memory limit exceeded (1048576 bytes)") != NULL);
    CHECK(r.type == BX_INT && r.v.i == -1);

    /* dead afterwards, still the same message */
    r = bxv_int(-1);
    CHECK(bloomx_call(in, "small", 0, NULL, &r) == BX_ERR_LIMIT);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                 "memory limit exceeded (1048576 bytes)") != NULL);
    bloomx_destroy(in);
    return ok;
}

/* ── 15. temporary allocations are uncharged when they are released ──────── */

static int t_mem_uncharge(void) {
    int ok = 1;
    /* 3 MiB budget; the compiled script itself is ~86 KiB.  str.repeat(n)
       briefly holds 2n bytes (raw buffer + string copy), so temp(1.1 MB)
       peaks at ~2.3 MiB and fits, while temp(1.2 MB) on top of a held 1.1 MB
       global peaks at ~3.6 MiB and does not. */
    const unsigned long long lim3 = 3ULL * 1024 * 1024;
    BxLimits lim = { 0, lim3 };
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_MEM, "mem") == BX_OK);

    /* 1.1 MB allocated and released five times: the bytes come back each time */
    BxValue r = bxv_int(-1);
    BxValue n = bxv_int(1100000);
    for (int k = 0; k < 5; k++) {
        r = bxv_int(-1);
        CHECK(bloomx_call(in, "temp", 1, &n, &r) == BX_OK && r.v.i == 1100000);
    }
    /* a persistent global keeps its bytes, so a second large string no
       longer fits */
    r = bxv_int(-1);
    CHECK(bloomx_call(in, "keep", 1, &n, &r) == BX_OK && r.v.i == 1100000);
    BxValue n2 = bxv_int(1200000);
    ok = call_expect_mem_limit(in, "temp", 1, &n2, lim3) && ok;
    bloomx_destroy(in);

    /* dropping the global releases its bytes again */
    BloomXInstance *b = bloomx_create(NULL);
    CHECK(b != NULL);
    if (!b) return 0;
    CHECK(bloomx_set_limits(b, &lim) == BX_OK);
    CHECK(bloomx_load_source(b, SRC_MEM, "mem") == BX_OK);
    r = bxv_int(-1);
    CHECK(bloomx_call(b, "keep", 1, &n, &r) == BX_OK && r.v.i == 1100000);
    r = bxv_int(-1);
    CHECK(bloomx_call(b, "drop_keep", 0, NULL, &r) == BX_OK && r.v.i == 0);
    BxValue m = bxv_int(1300000);
    r = bxv_int(-1);
    CHECK(bloomx_call(b, "temp", 1, &m, &r) == BX_OK && r.v.i == 1300000);
    bloomx_destroy(b);
    return ok;
}

/* ── 16. script try/catch cannot catch the memory limit ─────────────────── */

static int t_mem_try_catch(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 0, 256ULL * 1024 };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_MEM_CATCH, "memcatch") == BX_OK);
    ok = call_expect_mem_limit(in, "grow_catch", 0, NULL, 256ULL * 1024) && ok;
    BxValue c = bxv_int(-1);
    CHECK(bloomx_get(in, "caught", &c) == BX_OK && c.type == BX_INT && c.v.i == 0);
    BxValue r = bxv_int(-1);
    CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_ERR_LIMIT);
    bloomx_destroy(in);
    return ok;
}

/* ── 17. BX_MEM_UNLIMITED opts out of the automatic default ─────────────── */

static int t_mem_unlimited(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 0, BX_MEM_UNLIMITED };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_MEM, "mem") == BX_OK);
    BxValue r = bxv_int(-1);
    /* 128 MiB string (1 MiB doubled 7 times): above the 64 MiB default */
    CHECK(bloomx_call(in, "huge", 0, NULL, &r) == BX_OK && r.type == BX_INT &&
          r.v.i == 134217728);
    r = bxv_int(-1);
    CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_OK && r.v.i == 42);
    bloomx_destroy(in);
    return ok;
}

/* ── 18. bloomx_set charges the instance: soft failure, nested rethrow ───── */

typedef struct {
    const BxValue  *big;       /* value handed to bloomx_set                 */
    BloomXInstance *target;    /* NULL: the instance the host function is in */
    int             rc;        /* bloomx_set status (only if it returned)    */
} HostFillArg;

static int host_fill(BloomXInstance *in, void *ud, int argc,
                     const BxValue *argv, BxValue *ret) {
    HostFillArg *h = (HostFillArg *)ud;
    (void)argc; (void)argv;
    BloomXInstance *t = h->target ? h->target : in;
    h->rc = bloomx_set(t, "blob", h->big);
    *ret = bxv_int(h->rc);
    return 0;
}

static int t_mem_set(void) {
    int ok = 1;
    const size_t bigsz = 2 * 1024 * 1024;
    char *big = (char *)malloc(bigsz + 1);
    CHECK(big != NULL);
    if (!big) return 0;
    memset(big, 'z', bigsz);
    big[bigsz] = '\0';
    BxValue bvbig = bxv_str(big);
    BxLimits lim = { 0, 1048576ULL };

    /* host-side bloomx_set that does not fit: rejected, nothing stored, the
       instance stays usable (not dead) */
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) { free(big); return 0; }
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_load_source(in, SRC_MEM, "mem") == BX_OK);
    int st = bloomx_set(in, "blob", &bvbig);
    CHECK(st == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                 "memory limit exceeded (1048576 bytes)") != NULL);
    BxValue r = bxv_int(-1);
    CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_OK && r.v.i == 42);
    BxValue g = bxv_none();
    CHECK(bloomx_get(in, "blob", &g) == BX_ERR_ARGUMENT);
    BxValue smallv = bxv_str("hello");
    CHECK(bloomx_set(in, "blob", &smallv) == BX_OK);
    g = bxv_none();
    CHECK(bloomx_get(in, "blob", &g) == BX_OK && g.type == BX_STR &&
          strcmp(g.v.s, "hello") == 0);
    /* a later script allocation still has the full budget (no drift: a
       charged 2 MiB blob would make even this small temp fail) */
    BxValue m = bxv_int(400000);
    r = bxv_int(-1);
    CHECK(bloomx_call(in, "temp", 1, &m, &r) == BX_OK && r.v.i == 400000);

    /* nested, same instance: a host function of the instance stores a value
       that does not fit while the instance's script is running -> the
       uncatchable limit ends the whole call and the script does not continue */
    BloomXInstance *n = bloomx_create(NULL);
    CHECK(n != NULL);
    if (n) {
        CHECK(bloomx_set_limits(n, &lim) == BX_OK);
        HostFillArg h = { &bvbig, NULL, -999 };
        CHECK(bloomx_register(n, "host_fill", host_fill, &h) == BX_OK);
        CHECK(bloomx_load_source(n, SRC_MEM_HOST, "memhost") == BX_OK);
        r = bxv_int(-1);
        st = bloomx_call(n, "call_host_fill", 0, NULL, &r);
        CHECK(st == BX_ERR_LIMIT);
        CHECK(strcmp(bloomx_error_code(n), LIMIT_CODE) == 0);
        CHECK(strstr(bloomx_last_error(n, NULL, NULL),
                     "memory limit exceeded (1048576 bytes)") != NULL);
        CHECK(r.type == BX_INT && r.v.i == -1);
        CHECK(h.rc == -999);                  /* bloomx_set never returned */
        g = bxv_none();
        CHECK(bloomx_get(n, "blob", &g) == BX_ERR_ARGUMENT);
        r = bxv_int(-1);
        CHECK(bloomx_call(n, "ping", 0, NULL, &r) == BX_ERR_LIMIT);   /* dead */
        bloomx_destroy(n);

        /* the same inside try/catch: still uncatchable */
        n = bloomx_create(NULL);
        CHECK(n != NULL);
        if (n) {
            CHECK(bloomx_set_limits(n, &lim) == BX_OK);
            HostFillArg h2 = { &bvbig, NULL, -999 };
            CHECK(bloomx_register(n, "host_fill", host_fill, &h2) == BX_OK);
            CHECK(bloomx_load_source(n, SRC_MEM_HOST, "memhost") == BX_OK);
            r = bxv_int(-1);
            CHECK(bloomx_call(n, "call_host_fill_catch", 0, NULL, &r) == BX_ERR_LIMIT);
            CHECK(r.type == BX_INT && r.v.i == -1);
            g = bxv_none();
            CHECK(bloomx_get(n, "caught", &g) == BX_OK && g.type == BX_INT &&
                  g.v.i == 0);
            bloomx_destroy(n);
        }
    }

    /* host function of instance A storing into a DIFFERENT instance B: the
       soft failure is reported to C, A keeps running, B is not dead */
    BloomXInstance *A = bloomx_create(NULL), *B = bloomx_create(NULL);
    CHECK(A != NULL && B != NULL);
    if (A && B) {
        static const char *src_a =
            "func fill() -> int: [\n"
            "    letx rc: host_fill()\n"
            "    <~ rc + 100\n"
            "]\n";
        CHECK(bloomx_set_limits(B, &lim) == BX_OK);
        CHECK(bloomx_load_source(B, SRC_MEM, "memb") == BX_OK);
        HostFillArg hb = { &bvbig, B, -999 };
        CHECK(bloomx_register(A, "host_fill", host_fill, &hb) == BX_OK);
        CHECK(bloomx_load_source(A, src_a, "a") == BX_OK);
        r = bxv_int(-1);
        st = bloomx_call(A, "fill", 0, NULL, &r);
        CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 105);   /* 5 + 100 */
        CHECK(hb.rc == BX_ERR_LIMIT);
        CHECK(strcmp(bloomx_error_code(B), LIMIT_CODE) == 0);
        CHECK(strstr(bloomx_last_error(B, NULL, NULL),
                     "memory limit exceeded (1048576 bytes)") != NULL);
        r = bxv_int(-1);
        CHECK(bloomx_call(B, "ping", 0, NULL, &r) == BX_OK && r.v.i == 42);
        g = bxv_none();
        CHECK(bloomx_get(B, "blob", &g) == BX_ERR_ARGUMENT);
        /* B still enforces its budget for script allocations */
        ok = call_expect_mem_limit(B, "grow_double", 0, NULL, 1048576ULL) && ok;
        bloomx_destroy(A);
        bloomx_destroy(B);
    }

    /* destroying the same instance twice is a safe no-op */
    bloomx_destroy(in);
    bloomx_destroy(in);
    free(big);
    return ok;
}

/* ── 19. D3: time-only limit, host callback re-enters and ignores the ──────
   nested BX_ERR_LIMIT; the outer call must still end with BX_ERR_LIMIT ──── */

static int host_spin(BloomXInstance *in, void *ud, int argc,
                     const BxValue *argv, BxValue *ret) {
    BxValue r = bxv_int(-1);
    (void)ud; (void)argc; (void)argv;
    /* In the dead case the nested limit does not return here (uncatchable
       rethrow), so nothing after this call may be relied on. */
    int s = bloomx_call(in, "spin", 0, NULL, &r);
    *ret = bxv_int(s);
    return 0;
}

static int t_d3_unlimited_time_dead(void) {
    int ok = 1;
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (!in) return 0;
    BxLimits lim = { 300, BX_MEM_UNLIMITED };
    CHECK(bloomx_set_limits(in, &lim) == BX_OK);
    CHECK(bloomx_register(in, "host_spin", host_spin, NULL) == BX_OK);
    char src[1024];
    int n = snprintf(src, sizeof src,
                     "%s"
                     "func outer_spin() -> int: [ <~ host_spin() ]\n"
                     "func pingx() -> int: [ <~ 42 ]\n", SRC_SPIN);
    CHECK(n > 0 && (size_t)n < sizeof src);
    CHECK(bloomx_load_source(in, src, "d3") == BX_OK);

    BxValue r = bxv_int(-1);
    double t0 = mono_ms();
    int st = bloomx_call(in, "outer_spin", 0, NULL, &r);
    double el = mono_ms() - t0;
    const char *msg = bloomx_last_error(in, NULL, NULL);
    CHECK(st == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strstr(msg, "execution time limit exceeded") != NULL);
    CHECK(el >= 200.0 && el < 5000.0);
    if (!(el >= 200.0 && el < 5000.0))
        printf("    FAIL outer_spin elapsed %.1f ms\n", el);
    CHECK(r.type == BX_INT && r.v.i == -1);          /* caller result untouched */

    /* the instance is dead: a plain script call and another outer_spin both
       report the same limit error */
    r = bxv_int(-1);
    CHECK(bloomx_call(in, "pingx", 0, NULL, &r) == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                 "execution time limit exceeded") != NULL);
    CHECK(r.type == BX_INT && r.v.i == -1);
    r = bxv_int(-1);
    CHECK(bloomx_call(in, "outer_spin", 0, NULL, &r) == BX_ERR_LIMIT);
    CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
    CHECK(r.type == BX_INT && r.v.i == -1);
    bloomx_destroy(in);
    return ok;
}

/* ── 20. D9: a memory limit cannot be applied retroactively ───────────────── */

static int h_noop(BloomXInstance *in, void *ud, int argc,
                  const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv;
    *ret = bxv_none();
    return 0;
}

static int t_d9_limit_after_unlimited(void) {
    int ok = 1;
    BxLimits unl = { 0, BX_MEM_UNLIMITED };
    BxLimits lim = { 0, 1048576ULL };

    /* a. fresh unlimited instance with nothing stored: switching is OK and
       the budget then applies normally */
    BloomXInstance *a = bloomx_create(NULL);
    CHECK(a != NULL);
    if (a) {
        CHECK(bloomx_set_limits(a, &unl) == BX_OK);
        CHECK(bloomx_set_limits(a, &lim) == BX_OK);
        CHECK(bloomx_load_source(a, SRC_MEM, "d9a") == BX_OK);
        BxValue r = bxv_int(-1);
        CHECK(bloomx_call(a, "ping", 0, NULL, &r) == BX_OK &&
              r.type == BX_INT && r.v.i == 42);
        bloomx_destroy(a);
    }

    /* b. a global stored while unlimited: the switch is refused, the
       instance stays unlimited and the stored value is kept */
    BloomXInstance *in = bloomx_create(NULL);
    CHECK(in != NULL);
    if (in) {
        BxValue v = bxv_int(5), g = bxv_none(), r = bxv_int(-1);
        CHECK(bloomx_set_limits(in, &unl) == BX_OK);
        CHECK(bloomx_set(in, "v", &v) == BX_OK);
        CHECK(bloomx_set_limits(in, &lim) == BX_ERR_ARGUMENT);
        CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                     "cannot set a memory limit") != NULL);
        CHECK(bloomx_load_source(in, SRC_MEM, "d9b") == BX_OK);
        CHECK(bloomx_get(in, "v", &g) == BX_OK && g.type == BX_INT && g.v.i == 5);
        /* 128 MiB string: only possible while there is no memory budget */
        r = bxv_int(-1);
        CHECK(bloomx_call(in, "huge", 0, NULL, &r) == BX_OK &&
              r.type == BX_INT && r.v.i == 134217728);
        CHECK(bloomx_set_limits(in, &lim) == BX_ERR_ARGUMENT);
        bloomx_destroy(in);
    }

    /* c. host-built containers stored while unlimited: switch refused, the
       rejected call does not invalidate the scratch tokens */
    BloomXInstance *b = bloomx_create(NULL);
    CHECK(b != NULL);
    if (b) {
        BxValue L = bxv_none(), M = bxv_none();
        int64_t cnt = -1;
        CHECK(bloomx_set_limits(b, &unl) == BX_OK);
        CHECK(bloomx_list_new(b, &L) == BX_OK);
        CHECK(bloomx_list_push(b, L, bxv_int(1)) == BX_OK);
        CHECK(bloomx_set_limits(b, &lim) == BX_ERR_ARGUMENT);
        CHECK(strstr(bloomx_last_error(b, NULL, NULL),
                     "cannot set a memory limit") != NULL);
        CHECK(bloomx_list_len(b, L, &cnt) == BX_OK && cnt == 1);
        CHECK(bloomx_map_new(b, &M) == BX_OK);
        CHECK(bloomx_map_set(b, M, bxv_str("k"), bxv_int(2)) == BX_OK);
        CHECK(bloomx_set_limits(b, &lim) == BX_ERR_ARGUMENT);
        CHECK(strstr(bloomx_last_error(b, NULL, NULL),
                     "cannot set a memory limit") != NULL);
        cnt = -1;
        CHECK(bloomx_map_len(b, M, &cnt) == BX_OK && cnt == 1);
        bloomx_destroy(b);
    }

    /* d. a host function registered while unlimited: switch refused */
    BloomXInstance *d = bloomx_create(NULL);
    CHECK(d != NULL);
    if (d) {
        CHECK(bloomx_set_limits(d, &unl) == BX_OK);
        CHECK(bloomx_register(d, "h", h_noop, NULL) == BX_OK);
        CHECK(bloomx_set_limits(d, &lim) == BX_ERR_ARGUMENT);
        CHECK(strstr(bloomx_last_error(d, NULL, NULL),
                     "cannot set a memory limit") != NULL);
        bloomx_destroy(d);
    }
    return ok;
}

/* ── 21. D13: bloomx_error() on a dead instance is a no-op ────────────────── */

typedef struct {
    BloomXInstance *target;   /* dead instance handed to bloomx_error() */
    int             rc;       /* return value of bloomx_error()          */
} HostErrorArg;

static int host_override(BloomXInstance *in, void *ud, int argc,
                         const BxValue *argv, BxValue *ret) {
    HostErrorArg *h = (HostErrorArg *)ud;
    (void)in; (void)argc; (void)argv;
    h->rc = bloomx_error(h->target, "host override");
    *ret = bxv_int(7);
    return 0;
}

static int t_d13_error_keeps_limit_error(void) {
    int ok = 1;
    BxLimits lim = { 0, 1048576ULL };

    /* Part 1: direct host call on the dead instance */
    BloomXInstance *B = bloomx_create(NULL);
    CHECK(B != NULL);
    if (!B) return 0;
    CHECK(bloomx_set_limits(B, &lim) == BX_OK);
    CHECK(bloomx_load_source(B, SRC_MEM, "d13b") == BX_OK);
    ok = call_expect_mem_limit(B, "grow_double", 0, NULL, 1048576ULL) && ok;
    char msg[512];
    int line0 = -1, col0 = -1;
    snprintf(msg, sizeof msg, "%s", bloomx_last_error(B, &line0, &col0));
    CHECK(strstr(msg, "memory limit exceeded") != NULL);
    CHECK(bloomx_error(B, "host override") == 1);
    {
        int line1 = -2, col1 = -2;
        const char *m = bloomx_last_error(B, &line1, &col1);
        CHECK(strcmp(bloomx_error_code(B), LIMIT_CODE) == 0);
        CHECK(strstr(m, "memory limit exceeded") != NULL);
        CHECK(strstr(m, "host override") == NULL);
        CHECK(strcmp(m, msg) == 0);
        CHECK(line1 == line0 && col1 == col0);
    }

    /* Part 2: called from a host function of a different, healthy instance */
    static const char *src_a = "func go() -> int: [ <~ host_override() ]\n";
    BloomXInstance *A = bloomx_create(NULL);
    CHECK(A != NULL);
    if (A) {
        HostErrorArg h = { B, -1 };
        BxValue r = bxv_int(-1);
        CHECK(bloomx_register(A, "host_override", host_override, &h) == BX_OK);
        CHECK(bloomx_load_source(A, src_a, "d13a") == BX_OK);
        CHECK(bloomx_call(A, "go", 0, NULL, &r) == BX_OK &&
              r.type == BX_INT && r.v.i == 7);
        CHECK(h.rc == 1);
        CHECK(strcmp(bloomx_error_code(B), LIMIT_CODE) == 0);
        CHECK(strstr(bloomx_last_error(B, NULL, NULL),
                     "memory limit exceeded (1048576 bytes)") != NULL);
        CHECK(strstr(bloomx_last_error(B, NULL, NULL), "host override") == NULL);
        bloomx_destroy(A);
    }
    bloomx_destroy(B);
    return ok;
}

/* ── 22. D4: memory-limit abort inside proc.run leaves no child / fd ─────── */

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.') n++;
    closedir(d);
    return n - 1;               /* the descriptor opendir() itself held */
}

static int read_pid_file(const char *path) {
    for (int i = 0; i < 100; i++) {          /* up to ~2 s for the shell */
        FILE *f = fopen(path, "r");
        if (f) {
            long v = -1;
            int got = fscanf(f, "%ld", &v);
            fclose(f);
            if (got == 1 && v > 0) return (int)v;
        }
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return -1;
}

static int pid_gone(int pid) {
    for (int i = 0; i < 100; i++) {          /* up to ~2 s (reap by init) */
        if (kill(pid, 0) != 0 && errno == ESRCH) return 1;
        /* A killed grandchild is reparented and becomes a zombie; in a
           container whose PID 1 does not reap, it stays a zombie, and
           kill(pid, 0) still succeeds for a zombie.  State 'Z' = dead. */
        char path[64], buf[256];
        snprintf(path, sizeof path, "/proc/%d/stat", pid);
        FILE *f = fopen(path, "r");
        if (f) {
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = '\0';
            char *rp = strrchr(buf, ')');
            if (rp && rp[1] == ' ' && rp[2] == 'Z') return 1;
        }
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return 0;
}

static int t_proc_abort_cleanup(void) {
    int ok = 1;
    char dir[256], sh[320], pidf[320], gcf[320];
    snprintf(dir, sizeof dir, "/tmp/bx_d4_proc_%ld", (long)getpid());
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) { CHECK(0); return 0; }
    snprintf(sh, sizeof sh, "%s/run.sh", dir);
    snprintf(pidf, sizeof pidf, "%s/pid", dir);
    snprintf(gcf, sizeof gcf, "%s/gc", dir);

    /* The shell records its own pid (it execs yes, same pid), starts a
       grandchild in the same process group, then floods stdout until the
       capture buffer hits the instance's 500000-byte memory budget. */
    {
        FILE *f = fopen(sh, "w");
        CHECK(f != NULL);
        if (!f) return 0;
        fprintf(f, "#!/bin/sh\necho $$ > '%s'\nsleep 1000 &\necho $! > '%s'\nexec yes\n",
                pidf, gcf);
        fclose(f);
    }

    char src[2048];
    snprintf(src, sizeof src,
             "%s"
             "func run_yes() -> any: [ <~ proc.run(\"/bin/sh\", /[\"%s\"]) ]\n"
             "func run_yes_catch() -> int: [\n"
             "    letx c: 0\n"
             "    try: [ letx r: proc.run(\"/bin/sh\", /[\"%s\"]) ] catch e: [ c = 1 ]\n"
             "    <~ c\n"
             "]\n",
             SRC_MEM, sh, sh);
    CHECK(strlen(src) < sizeof src - 1);

    BxLimits lim = { 0, 500000ULL };
    int fds_before = count_open_fds();
    const char *fns[2] = { "run_yes", "run_yes_catch" };
    for (int round = 0; round < 2; round++) {
        unlink(pidf);
        unlink(gcf);
        BloomXInstance *in = bloomx_create(NULL);
        CHECK(in != NULL);
        if (!in) break;
        /* D1: the script calls proc.run. */
        CHECK(bloomx_set_capabilities(in, BX_CAP_PROC) == BX_OK);
        CHECK(bloomx_set_limits(in, &lim) == BX_OK);
        int ld = bloomx_load_source(in, src, "d4");
        if (ld != BX_OK) printf("    d4 load: %s\n", bloomx_last_error(in, NULL, NULL));
        CHECK(ld == BX_OK);
        BxValue r = bxv_int(-1);
        double t0 = mono_ms();
        int st = bloomx_call(in, fns[round], 0, NULL, &r);
        double el = mono_ms() - t0;
        if (st != BX_ERR_LIMIT)
            printf("    %s: st=%d want %d msg=[%s]\n", fns[round], st,
                   BX_ERR_LIMIT, bloomx_last_error(in, NULL, NULL));
        CHECK(st == BX_ERR_LIMIT);
        CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
        CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                     "memory limit exceeded (500000 bytes)") != NULL);
        CHECK(r.type == BX_INT && r.v.i == -1);       /* result untouched */
        CHECK(el < 8000.0);
        if (!(el < 8000.0)) printf("    %s: elapsed %.0f ms\n", fns[round], el);

        /* both the direct child and the grandchild are gone (killed as a
           process group; the child was reaped before the call returned) */
        int cpid = read_pid_file(pidf);
        int gpid = read_pid_file(gcf);
        CHECK(cpid > 0 && gpid > 0);
        if (cpid > 0 && !pid_gone(cpid)) {
            printf("    %s: child %d still alive\n", fns[round], cpid);
            kill(cpid, SIGKILL);
            ok = 0;
        }
        if (gpid > 0 && !pid_gone(gpid)) {
            printf("    %s: grandchild %d still alive\n", fns[round], gpid);
            kill(gpid, SIGKILL);
            ok = 0;
        }
        bloomx_destroy(in);
    }
    int fds_after = count_open_fds();
    if (fds_before < 0 || fds_after != fds_before)
        printf("    open fds %d -> %d\n", fds_before, fds_after);
    CHECK(fds_before >= 0 && fds_after == fds_before);

    unlink(pidf); unlink(gcf); unlink(sh); rmdir(dir);
    return ok;
}

/* ── 23. D2: sys.sleep is clamped to the remaining budget ────────────────── */

static int t_d2_sleep_clamp(void) {
    int ok = 1;
    static const char *src =
        "func nap() -> int: [\n"
        "    sys.sleep(5000)\n"
        "    <~ 1\n"
        "]\n"
        "func nap_catch() -> int: [\n"
        "    letx c: 0\n"
        "    try: [ sys.sleep(5000) ] catch e: [ c = 1 ]\n"
        "    <~ c\n"
        "]\n"
        "func nap_short() -> int: [\n"
        "    sys.sleep(60)\n"
        "    <~ 7\n"
        "]\n";
    /* budget 150 ms: a 5000 ms sleep ends at ~150 ms with E901 */
    BxLimits lim = { 150, BX_MEM_UNLIMITED };
    for (int round = 0; round < 2; round++) {
        BloomXInstance *in = bloomx_create(NULL);
        CHECK(in != NULL);
        if (!in) return 0;
        CHECK(bloomx_set_limits(in, &lim) == BX_OK);
        CHECK(bloomx_load_source(in, src, "d2sleep") == BX_OK);
        const char *fn = round == 0 ? "nap" : "nap_catch";
        ok = call_expect_limit(in, fn, 0, NULL, 120.0, 1500.0, 0, "(150 ms)") && ok;
        BxValue r = bxv_int(-1);
        CHECK(bloomx_call(in, "nap", 0, NULL, &r) == BX_ERR_LIMIT);   /* dead */
        bloomx_destroy(in);
    }
    /* an ordinary sleep inside the budget still works */
    {
        BxLimits big = { 2000, BX_MEM_UNLIMITED };
        BloomXInstance *in = bloomx_create(NULL);
        CHECK(in != NULL);
        if (!in) return 0;
        CHECK(bloomx_set_limits(in, &big) == BX_OK);
        CHECK(bloomx_load_source(in, src, "d2sleep2") == BX_OK);
        BxValue r = bxv_int(-1);
        double t0 = mono_ms();
        int st = bloomx_call(in, "nap_short", 0, NULL, &r);
        double el = mono_ms() - t0;
        CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 7);
        CHECK(el >= 40.0 && el < 1500.0);
        bloomx_destroy(in);
    }
    return ok;
}

/* ── 24. D2: a slow host callback reports the limit when it returns ──────── */

static int host_nap(BloomXInstance *in, void *ud, int argc,
                    const BxValue *argv, BxValue *ret) {
    (void)in; (void)ud; (void)argc; (void)argv;
    struct timespec ts = { 0, 600 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    *ret = bxv_int(7);
    return 0;
}

static int t_d2_host_callback(void) {
    int ok = 1;
    static const char *src =
        "func call_nap() -> int: [ <~ host_nap() ]\n"
        "func call_nap_catch() -> int: [\n"
        "    letx c: 0\n"
        "    try: [ letx x: host_nap() ] catch e: [ c = 1 ]\n"
        "    <~ c\n"
        "]\n";
    BxLimits lim = { 100, BX_MEM_UNLIMITED };
    for (int round = 0; round < 2; round++) {
        BloomXInstance *in = bloomx_create(NULL);
        CHECK(in != NULL);
        if (!in) return 0;
        CHECK(bloomx_set_limits(in, &lim) == BX_OK);
        CHECK(bloomx_register(in, "host_nap", host_nap, NULL) == BX_OK);
        CHECK(bloomx_load_source(in, src, "d2host") == BX_OK);
        const char *fn = round == 0 ? "call_nap" : "call_nap_catch";
        BxValue r = bxv_int(-1);
        double t0 = mono_ms();
        int st = bloomx_call(in, fn, 0, NULL, &r);
        double el = mono_ms() - t0;
        if (st != BX_ERR_LIMIT)
            printf("    %s: st=%d msg=[%s]\n", fn, st, bloomx_last_error(in, NULL, NULL));
        CHECK(st == BX_ERR_LIMIT);
        CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
        CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                     "execution time limit exceeded (100 ms)") != NULL);
        CHECK(r.type == BX_INT && r.v.i == -1);   /* result untouched */
        CHECK(el >= 100.0 && el < 5000.0);
        if (!(el >= 100.0 && el < 5000.0))
            printf("    %s: elapsed %.1f ms\n", fn, el);
        bloomx_destroy(in);
    }
    return ok;
}

/* ── 25. D2: proc.run timeout — script budget and host default timeout ───── */

static int host_set_tmo(BloomXInstance *in, void *ud, int argc,
                        const BxValue *argv, BxValue *ret) {
    (void)ud; (void)argc; (void)argv;
    *ret = bxv_int(bloomx_set_proc_timeout(in, 5));
    return 0;
}

static int t_d2_proc_timeout(void) {
    int ok = 1;
    char dir[256], sh[320], pidf[320];
    snprintf(dir, sizeof dir, "/tmp/bx_d2_proc_%ld", (long)getpid());
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) { CHECK(0); return 0; }
    snprintf(sh, sizeof sh, "%s/run.sh", dir);
    snprintf(pidf, sizeof pidf, "%s/pid", dir);
    {
        FILE *f = fopen(sh, "w");
        CHECK(f != NULL);
        if (!f) return 0;
        fprintf(f, "#!/bin/sh\necho $$ > '%s'\nexec sleep 30\n", pidf);
        fclose(f);
    }
    char src[2048];
    snprintf(src, sizeof src,
        "func run_sleep() -> any: [ <~ proc.run(\"/bin/sh\", /[\"%s\"]) ]\n"
        "func run_sleep_catch() -> int: [\n"
        "    letx c: 0\n"
        "    try: [ letx r: proc.run(\"/bin/sh\", /[\"%s\"]) ] catch e: [ c = 1 ]\n"
        "    <~ c\n"
        "]\n"
        "func ping() -> int: [ <~ 42 ]\n"
        "func try_set() -> int: [ <~ host_set_tmo() ]\n", sh, sh);
    CHECK(strlen(src) < sizeof src - 1);

    /* (a) script time budget 200 ms: E901, child killed, elapsed near 200 ms */
    for (int round = 0; round < 2; round++) {
        unlink(pidf);
        BloomXInstance *in = bloomx_create(NULL);
        CHECK(in != NULL);
        if (!in) break;
        /* D1: the script calls proc.run. */
        CHECK(bloomx_set_capabilities(in, BX_CAP_PROC) == BX_OK);
        BxLimits lim = { 200, BX_MEM_UNLIMITED };
        CHECK(bloomx_set_limits(in, &lim) == BX_OK);
        CHECK(bloomx_register(in, "host_set_tmo", host_set_tmo, NULL) == BX_OK);
        int ld = bloomx_load_source(in, src, "d2proc");
        if (ld != BX_OK) printf("    d2proc load: %s\n", bloomx_last_error(in, NULL, NULL));
        CHECK(ld == BX_OK);
        const char *fn = round == 0 ? "run_sleep" : "run_sleep_catch";
        BxValue r = bxv_int(-1);
        double t0 = mono_ms();
        int st = bloomx_call(in, fn, 0, NULL, &r);
        double el = mono_ms() - t0;
        if (st != BX_ERR_LIMIT)
            printf("    %s: st=%d msg=[%s]\n", fn, st, bloomx_last_error(in, NULL, NULL));
        CHECK(st == BX_ERR_LIMIT);
        CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) == 0);
        CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                     "execution time limit exceeded (200 ms)") != NULL);
        CHECK(r.type == BX_INT && r.v.i == -1);
        CHECK(el >= 150.0 && el < 3000.0);
        if (!(el >= 150.0 && el < 3000.0))
            printf("    %s: elapsed %.1f ms\n", fn, el);
        int cpid = read_pid_file(pidf);
        CHECK(cpid > 0);
        if (cpid > 0 && !pid_gone(cpid)) {
            printf("    %s: child %d still alive\n", fn, cpid);
            kill(cpid, SIGKILL);
            ok = 0;
        }
        bloomx_destroy(in);
    }

    /* (b) no time limit: the host-configured proc timeout (250 ms) kills the
       child and raises a CATCHABLE runtime error; the instance stays usable */
    {
        unlink(pidf);
        BloomXInstance *in = bloomx_create(NULL);
        CHECK(in != NULL);
        if (!in) { unlink(pidf); unlink(sh); rmdir(dir); return ok; }
        /* D1: the script calls proc.run. */
        CHECK(bloomx_set_capabilities(in, BX_CAP_PROC) == BX_OK);
        CHECK(bloomx_proc_timeout(in) == BX_PROC_DEFAULT_TIMEOUT_MS);
        CHECK(bloomx_set_proc_timeout(in, 250) == BX_OK);
        CHECK(bloomx_proc_timeout(in) == 250);
        CHECK(bloomx_register(in, "host_set_tmo", host_set_tmo, NULL) == BX_OK);
        CHECK(bloomx_load_source(in, src, "d2proc2") == BX_OK);

        BxValue r = bxv_int(-1);
        double t0 = mono_ms();
        int st = bloomx_call(in, "run_sleep_catch", 0, NULL, &r);
        double el = mono_ms() - t0;
        CHECK(st == BX_OK && r.type == BX_INT && r.v.i == 1);    /* caught */
        CHECK(el >= 200.0 && el < 3000.0);
        if (!(el >= 200.0 && el < 3000.0))
            printf("    default-timeout catch elapsed %.1f ms\n", el);
        int cpid = read_pid_file(pidf);
        CHECK(cpid > 0);
        if (cpid > 0 && !pid_gone(cpid)) {
            printf("    child %d still alive (caught timeout)\n", cpid);
            kill(cpid, SIGKILL);
            ok = 0;
        }
        r = bxv_int(-1);
        CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_OK &&
              r.type == BX_INT && r.v.i == 42);

        /* uncaught: ordinary runtime error, not a limit error */
        unlink(pidf);
        r = bxv_int(-1);
        t0 = mono_ms();
        st = bloomx_call(in, "run_sleep", 0, NULL, &r);
        el = mono_ms() - t0;
        if (st != BX_ERR_RUNTIME)
            printf("    run_sleep uncaught: st=%d msg=[%s] code=[%s]\n", st,
                   bloomx_last_error(in, NULL, NULL), bloomx_error_code(in));
        CHECK(st == BX_ERR_RUNTIME);
        CHECK(strcmp(bloomx_error_code(in), LIMIT_CODE) != 0);
        CHECK(strstr(bloomx_last_error(in, NULL, NULL),
                     "timed out after 250 ms") != NULL);
        CHECK(el >= 200.0 && el < 3000.0);
        cpid = read_pid_file(pidf);
        CHECK(cpid > 0);
        if (cpid > 0 && !pid_gone(cpid)) {
            printf("    child %d still alive (uncaught timeout)\n", cpid);
            kill(cpid, SIGKILL);
            ok = 0;
        }
        r = bxv_int(-1);
        CHECK(bloomx_call(in, "ping", 0, NULL, &r) == BX_OK &&
              r.type == BX_INT && r.v.i == 42);

        /* changing the timeout while the instance is running is refused */
        r = bxv_int(-1);
        CHECK(bloomx_call(in, "try_set", 0, NULL, &r) == BX_OK &&
              r.type == BX_INT && r.v.i == BX_ERR_ARGUMENT);
        CHECK(bloomx_proc_timeout(in) == 250);
        /* 0 = no default timeout (waits for the child as before) */
        CHECK(bloomx_set_proc_timeout(in, 0) == BX_OK);
        CHECK(bloomx_proc_timeout(in) == 0);
        bloomx_destroy(in);
    }
    CHECK(bloomx_set_proc_timeout(NULL, 1000) == BX_ERR_ARGUMENT);
    CHECK(bloomx_proc_timeout(NULL) == 0);
    unlink(pidf); unlink(sh); rmdir(dir);
    return ok;
}

int main(void) {
    struct { const char *name; int (*fn)(void); } tests[] = {
        /* must run first: no limited instance has existed yet */
        { "t_unlimited_no_watchdog", t_unlimited_no_watchdog },
        { "t_set_limits_rules",      t_set_limits_rules      },
        { "t_jit_while_dead",        t_jit_while_dead        },
        { "t_try_catch",             t_try_catch             },
        { "t_jit_times",             t_jit_times             },
        { "t_jit_each",              t_jit_each              },
        { "t_func_entry",            t_func_entry            },
        { "t_top_loop",              t_top_loop              },
        { "t_interp",                t_interp                },
        { "t_independent",           t_independent           },
        { "t_mem_default",           t_mem_default           },
        { "t_mem_manual",            t_mem_manual            },
        { "t_mem_uncharge",          t_mem_uncharge          },
        { "t_mem_try_catch",         t_mem_try_catch         },
        { "t_mem_unlimited",         t_mem_unlimited         },
        { "t_mem_set",               t_mem_set               },
        { "t_d3_unlimited_time_dead", t_d3_unlimited_time_dead },
        { "t_d9_limit_after_unlimited", t_d9_limit_after_unlimited },
        { "t_d13_error_keeps_limit_error", t_d13_error_keeps_limit_error },
        { "t_proc_abort_cleanup",    t_proc_abort_cleanup    },
        { "t_d2_sleep_clamp",        t_d2_sleep_clamp        },
        { "t_d2_host_callback",      t_d2_host_callback      },
        { "t_d2_proc_timeout",       t_d2_proc_timeout       },
#if !BX_LIM_SANITIZED
        { "t_fork_between_calls",    t_fork_between_calls    },
        { "t_fork_during_call",      t_fork_during_call      },
#endif
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int ok = tests[i].fn();
        printf("%s  %s\n", ok ? "PASS" : "FAIL", tests[i].name);
        if (ok) g_pass++; else g_fail++;
    }
    printf("\n  Embed limit results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
