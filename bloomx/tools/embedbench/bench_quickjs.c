/*
 * tools/embedbench/bench_quickjs.c — QuickJS (2025-09-13) driver for the
 * cross-language embedding benchmark (see tools/embedbench/run.sh).
 *
 * Same workloads as bench_bloomx.c through the QuickJS C API: the script runs
 * in the global object; functions are fetched by name (JS_GetPropertyStr) on
 * every call and invoked with JS_Call; the C function is a JS_NewCFunction in
 * the global object; the pure JS loop measures the engine alone.  The
 * CALL_JOIN result is read with JS_ToCStringLen (QuickJS copies it out) and
 * released with JS_FreeCString.
 *
 * Prints (one per line):  CALL_ADD / CALL_NOP / CALL_JOIN / CALL_CB /
 *   GET_INT / SET_INT / LOOP / STARTUP  <iters> <seconds>   and  CHECK <0|1>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "quickjs.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* host_add1(x) -> x + 1, the C function the script calls in CALL_CB */
static JSValue js_add1(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    int64_t x = 0;
    if (argc < 1 || JS_ToInt64(ctx, &x, argv[0])) return JS_EXCEPTION;
    return JS_NewInt64(ctx, x + 1);
}

static const char *SRC =
    "let g = 0;\n"
    "function add(a, b) { return a + b; }\n"
    "function nop() { return 1; }\n"
    "function cat2(a, b) { return a + b; }\n"
    "function via_host(x) { return host_add1(x); }\n"
    "function loop_sum(n) { let s = 0; for (let i = 0; i < n; i++) s += i; return s; }\n";

static void die(JSContext *ctx, const char *what) {
    JSValue e = JS_GetException(ctx);
    const char *s = JS_ToCString(ctx, e);
    fprintf(stderr, "quickjs: %s failed: %s\n", what, s ? s : "(no message)");
    if (s) JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, e);
    exit(1);
}

static JSValue setup_context(JSContext *ctx) {
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "host_add1",
                      JS_NewCFunction(ctx, js_add1, "host_add1", 1));
    JSValue r = JS_Eval(ctx, SRC, strlen(SRC), "bench.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) die(ctx, "eval");
    JS_FreeValue(ctx, r);
    return global;
}

int main(void) {
    const long N       = 1000000;
    const long N_JOIN  = 300000;
    const long N_LOOP  = 1000000;
    const int  N_START = 20;
    int ok = 1;

    /* ── startup: runtime + context + register + parse/run, then free ── */
    double t0 = now_s();
    for (int k = 0; k < N_START; k++) {
        JSRuntime *rt = JS_NewRuntime();
        if (!rt) { printf("JS_NewRuntime failed\n"); return 1; }
        JSContext *c = JS_NewContext(rt);
        JSValue g = setup_context(c);
        JS_FreeValue(c, g);
        JS_FreeContext(c);
        JS_FreeRuntime(rt);
    }
    double t_startup = now_s() - t0;

    JSRuntime *rt = JS_NewRuntime();
    if (!rt) { printf("JS_NewRuntime failed\n"); return 1; }
    JSContext *ctx = JS_NewContext(rt);
    JSValue global = setup_context(ctx);
    int64_t sum = 0;
    JSValue r;

    /* ── CALL_ADD ── */
    sum = 0;
    for (int i = 0; i < 1000; i++) {
        JSValue fn = JS_GetPropertyStr(ctx, global, "add");
        JSValue a[2] = { JS_NewInt64(ctx, i), JS_NewInt64(ctx, 1) };
        r = JS_Call(ctx, fn, global, 2, a);
        JS_FreeValue(ctx, fn); JS_FreeValue(ctx, a[0]); JS_FreeValue(ctx, a[1]);
        if (JS_IsException(r)) die(ctx, "add");
        JS_FreeValue(ctx, r);
    }
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        JSValue fn = JS_GetPropertyStr(ctx, global, "add");
        JSValue a[2] = { JS_NewInt64(ctx, i), JS_NewInt64(ctx, 1) };
        r = JS_Call(ctx, fn, global, 2, a);
        JS_FreeValue(ctx, fn); JS_FreeValue(ctx, a[0]); JS_FreeValue(ctx, a[1]);
        if (JS_IsException(r)) { ok = 0; break; }
        int64_t v = 0;
        if (JS_ToInt64(ctx, &v, r)) { ok = 0; JS_FreeValue(ctx, r); break; }
        sum += v;
        JS_FreeValue(ctx, r);
    }
    double t_add = now_s() - t0;
    if (sum != (int64_t)N * (N + 1) / 2) ok = 0;

    /* ── CALL_NOP ── */
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        JSValue fn = JS_GetPropertyStr(ctx, global, "nop");
        r = JS_Call(ctx, fn, global, 0, NULL);
        JS_FreeValue(ctx, fn);
        if (JS_IsException(r)) { ok = 0; break; }
        int64_t v = 0;
        if (JS_ToInt64(ctx, &v, r)) { ok = 0; JS_FreeValue(ctx, r); break; }
        sum += v;
        JS_FreeValue(ctx, r);
    }
    double t_nop = now_s() - t0;
    if (sum != N) ok = 0;

    /* ── CALL_JOIN: str args created once (JS_Call borrows args) ── */
    JSValue sa = JS_NewString(ctx, "hello ");
    JSValue sb = JS_NewString(ctx, "world");
    long good = 0;
    t0 = now_s();
    for (long i = 0; i < N_JOIN; i++) {
        JSValue fn = JS_GetPropertyStr(ctx, global, "cat2");
        JSValue a[2] = { sa, sb };
        r = JS_Call(ctx, fn, global, 2, a);
        JS_FreeValue(ctx, fn);
        if (JS_IsException(r)) { ok = 0; break; }
        size_t len = 0;
        const char *s = JS_ToCStringLen(ctx, &len, r);
        if (s && len == 11 && memcmp(s, "hello world", 11) == 0) good++;
        if (s) JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, r);
    }
    double t_join = now_s() - t0;
    if (good != N_JOIN) ok = 0;
    JS_FreeValue(ctx, sa);
    JS_FreeValue(ctx, sb);

    /* ── CALL_CB: via_host(x) calls the C function ── */
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        JSValue fn = JS_GetPropertyStr(ctx, global, "via_host");
        JSValue a[1] = { JS_NewInt64(ctx, i) };
        r = JS_Call(ctx, fn, global, 1, a);
        JS_FreeValue(ctx, fn); JS_FreeValue(ctx, a[0]);
        if (JS_IsException(r)) { ok = 0; break; }
        int64_t v = 0;
        if (JS_ToInt64(ctx, &v, r)) { ok = 0; JS_FreeValue(ctx, r); break; }
        sum += v;
        JS_FreeValue(ctx, r);
    }
    double t_cb = now_s() - t0;
    if (sum != (int64_t)N * (N + 1) / 2) ok = 0;

    /* ── GET_INT ── */
    JS_SetPropertyStr(ctx, global, "g", JS_NewInt64(ctx, 12345));
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        JSValue g = JS_GetPropertyStr(ctx, global, "g");
        int64_t v = 0;
        JS_ToInt64(ctx, &v, g);
        sum += v;
        JS_FreeValue(ctx, g);
    }
    double t_get = now_s() - t0;
    if (sum != 12345LL * N) ok = 0;

    /* ── SET_INT ── */
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        JS_SetPropertyStr(ctx, global, "g", JS_NewInt64(ctx, i));
    }
    double t_set = now_s() - t0;
    {
        JSValue g = JS_GetPropertyStr(ctx, global, "g");
        int64_t v = 0;
        JS_ToInt64(ctx, &v, g);
        JS_FreeValue(ctx, g);
        if (v != N - 1) ok = 0;
    }

    /* ── LOOP: pure JS loop, sum of 0..N-1 ── */
    JSValue fn = JS_GetPropertyStr(ctx, global, "loop_sum");
    JSValue a[1] = { JS_NewInt64(ctx, N_LOOP) };
    t0 = now_s();
    r = JS_Call(ctx, fn, global, 1, a);
    double t_loop = now_s() - t0;
    JS_FreeValue(ctx, fn); JS_FreeValue(ctx, a[0]);
    if (JS_IsException(r)) { ok = 0; JS_FreeValue(ctx, r); }
    else {
        int64_t v = 0;
        if (JS_ToInt64(ctx, &v, r) || v != (int64_t)N_LOOP * (N_LOOP - 1) / 2) ok = 0;
        JS_FreeValue(ctx, r);
    }

    printf("CALL_ADD %ld %.6f\n", N, t_add);
    printf("CALL_NOP %ld %.6f\n", N, t_nop);
    printf("CALL_JOIN %ld %.6f\n", N_JOIN, t_join);
    printf("CALL_CB %ld %.6f\n", N, t_cb);
    printf("GET_INT %ld %.6f\n", N, t_get);
    printf("SET_INT %ld %.6f\n", N, t_set);
    printf("LOOP %ld %.6f\n", N_LOOP, t_loop);
    printf("STARTUP %d %.6f\n", N_START, t_startup);
    printf("CHECK %d\n", ok);

    JS_FreeValue(ctx, global);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return ok ? 0 : 1;
}
