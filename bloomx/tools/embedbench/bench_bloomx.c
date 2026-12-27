/*
 * tools/embedbench/bench_bloomx.c — BloomX driver for the cross-language
 * embedding benchmark (see tools/embedbench/run.sh).
 *
 * Uses libbloomx.a through the public embed.h API exactly as a C host would:
 *   - call functions by name (bloomx_call), arguments/result as BxValue
 *   - read / write a script global (bloomx_get / bloomx_set)
 *   - a script function calling a registered C host function (bloomx_register)
 *   - a pure script loop (the engine itself, no host boundary)
 *   - create + register + load + destroy (startup)
 *
 * Prints (one per line):  CALL_ADD / CALL_NOP / CALL_JOIN / CALL_CB /
 *   GET_INT / SET_INT / GET_INT_UNLIM / SET_INT_UNLIM / LOOP / STARTUP
 *   <iters> <seconds>   and  CHECK <0|1>
 * (GET_INT_UNLIM / SET_INT_UNLIM use a second instance created with
 *  BxLimits.mem_bytes = BX_MEM_UNLIMITED — BloomX-only rows.)
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "embed.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* host_add1(x) -> x + 1, the C function the script calls in CALL_CB */
static int host_add1(BloomXInstance *in, void *ud, int argc, const BxValue *argv, BxValue *ret) {
    (void)ud;
    if (argc != 1 || argv[0].type != BX_INT)
        return bloomx_error(in, "host_add1 wants one int");
    *ret = bxv_int(argv[0].v.i + 1);
    return 0;
}

static const char *SRC =
    "letx g: 0\n"
    "func add(a, b) -> any: [\n"
    "    <~ a + b\n"
    "]\n"
    "func nop() -> any: [\n"
    "    <~ 1\n"
    "]\n"
    "func cat2(a, b) -> str: [\n"
    "    <~ a + b\n"
    "]\n"
    "func via_host(x) -> any: [\n"
    "    <~ host_add1(x)\n"
    "]\n"
    "func loop_sum(n) -> any: [\n"
    "    letx s: 0\n"
    "    letx i: 0\n"
    "    cycle while i <| n: [\n"
    "        s = s + i\n"
    "        i = i + 1\n"
    "    ]\n"
    "    <~ s\n"
    "]\n";

int main(void) {
    const long N      = 1000000;   /* calls / get / set                */
    const long N_JOIN = 300000;    /* string calls                     */
    const long N_LOOP = 1000000;   /* script-side loop length          */
    const int  N_START = 20;       /* create + load + destroy runs     */
    int ok = 1;

    /* ── startup: create + register + load + destroy ── */
    double t0 = now_s();
    for (int k = 0; k < N_START; k++) {
        BloomXInstance *tmp = bloomx_create(NULL);
        if (!tmp) { printf("create failed\n"); return 1; }
        if (bloomx_register(tmp, "host_add1", host_add1, NULL) != BX_OK) ok = 0;
        if (bloomx_load_source(tmp, SRC, "bench") != BX_OK) {
            printf("load error: %s\n", bloomx_last_error(tmp, NULL, NULL));
            bloomx_destroy(tmp);
            return 1;
        }
        bloomx_destroy(tmp);
    }
    double t_startup = now_s() - t0;

    BloomXInstance *in = bloomx_create(NULL);
    if (!in) { printf("create failed\n"); return 1; }
    if (bloomx_register(in, "host_add1", host_add1, NULL) != BX_OK) ok = 0;
    if (bloomx_load_source(in, SRC, "bench") != BX_OK) {
        printf("load error: %s\n", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return 1;
    }

    BxValue r;
    long long sum = 0;

    /* ── CALL_ADD: add(int, int) -> int, function looked up by name ── */
    BxValue ia[2] = { bxv_int(0), bxv_int(1) };
    for (int i = 0; i < 1000; i++) bloomx_call(in, "add", 2, ia, &r);

    t0 = now_s();
    for (long i = 0; i < N; i++) {
        ia[0].v.i = i;
        if (bloomx_call(in, "add", 2, ia, &r) != BX_OK) { ok = 0; break; }
        sum += r.v.i;
    }
    double t_add = now_s() - t0;
    if (sum != N * (N + 1) / 2) ok = 0;

    /* ── CALL_NOP: nop() -> int ── */
    sum = 0;
    for (int i = 0; i < 1000; i++) bloomx_call(in, "nop", 0, NULL, &r);

    t0 = now_s();
    for (long i = 0; i < N; i++) {
        if (bloomx_call(in, "nop", 0, NULL, &r) != BX_OK) { ok = 0; break; }
        sum += r.v.i;
    }
    double t_nop = now_s() - t0;
    if (sum != N) ok = 0;

    /* ── CALL_JOIN: cat2(str, str) -> str (copied out to the host) ── */
    BxValue sa[2] = { bxv_str("hello "), bxv_str("world") };
    long good = 0;
    for (int i = 0; i < 1000; i++) bloomx_call(in, "cat2", 2, sa, &r);

    t0 = now_s();
    for (long i = 0; i < N_JOIN; i++) {
        if (bloomx_call(in, "cat2", 2, sa, &r) == BX_OK && r.type == BX_STR &&
            strcmp(r.v.s, "hello world") == 0)
            good++;
    }
    double t_join = now_s() - t0;
    if (good != N_JOIN) ok = 0;

    /* ── CALL_CB: via_host(x) calls the registered C function ── */
    sum = 0;
    BxValue ca[1] = { bxv_int(0) };
    for (int i = 0; i < 1000; i++) bloomx_call(in, "via_host", 1, ca, &r);

    t0 = now_s();
    for (long i = 0; i < N; i++) {
        ca[0].v.i = i;
        if (bloomx_call(in, "via_host", 1, ca, &r) != BX_OK) { ok = 0; break; }
        sum += r.v.i;
    }
    double t_cb = now_s() - t0;
    if (sum != N * (N + 1) / 2) ok = 0;

    /* ── GET_INT: read the global g ── */
    BxValue gv = bxv_int(12345);
    bloomx_set(in, "g", &gv);
    BxValue out;
    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        if (bloomx_get(in, "g", &out) != BX_OK) { ok = 0; break; }
        sum += out.v.i;
    }
    double t_get = now_s() - t0;
    if (sum != 12345LL * N) ok = 0;

    /* ── SET_INT: write the global g ── */
    gv = bxv_int(0);
    t0 = now_s();
    for (long i = 0; i < N; i++) {
        gv.v.i = i;
        if (bloomx_set(in, "g", &gv) != BX_OK) { ok = 0; break; }
    }
    double t_set = now_s() - t0;
    if (bloomx_get(in, "g", &out) != BX_OK || out.v.i != N - 1) ok = 0;

    /* ── SET_INT_UNLIM / GET_INT_UNLIM: same, on an instance with no memory
       budget (BxLimits.mem_bytes = BX_MEM_UNLIMITED): the limit machinery is
       gated off, so these should match the pre-limit cost ── */
    double t_set_unlim = 0, t_get_unlim = 0;
    {
        BloomXInstance *un = bloomx_create(NULL);
        BxLimits ulim = { 0, BX_MEM_UNLIMITED };
        if (!un || bloomx_set_limits(un, &ulim) != BX_OK ||
            bloomx_register(un, "host_add1", host_add1, NULL) != BX_OK ||
            bloomx_load_source(un, SRC, "bench") != BX_OK) {
            ok = 0;
        } else {
            gv = bxv_int(0);
            for (int i = 0; i < 1000; i++) bloomx_set(un, "g", &gv);
            t0 = now_s();
            for (long i = 0; i < N; i++) {
                gv.v.i = i;
                if (bloomx_set(un, "g", &gv) != BX_OK) { ok = 0; break; }
            }
            t_set_unlim = now_s() - t0;
            sum = 0;
            t0 = now_s();
            for (long i = 0; i < N; i++) {
                if (bloomx_get(un, "g", &out) != BX_OK) { ok = 0; break; }
                sum += out.v.i;
            }
            t_get_unlim = now_s() - t0;
            if (sum != (N - 1) * N) ok = 0;   /* g holds the last value set */
        }
        if (un) bloomx_destroy(un);
    }

    /* ── LOOP: pure script loop, sum of 0..N-1 (no host boundary) ── */
    BxValue la[1] = { bxv_int(N_LOOP) };
    t0 = now_s();
    if (bloomx_call(in, "loop_sum", 1, la, &r) != BX_OK) { ok = 0; r.v.i = 0; }
    double t_loop = now_s() - t0;
    if (r.type != BX_INT || r.v.i != (long long)N_LOOP * (N_LOOP - 1) / 2) ok = 0;

    printf("CALL_ADD %ld %.6f\n", N, t_add);
    printf("CALL_NOP %ld %.6f\n", N, t_nop);
    printf("CALL_JOIN %ld %.6f\n", N_JOIN, t_join);
    printf("CALL_CB %ld %.6f\n", N, t_cb);
    printf("GET_INT %ld %.6f\n", N, t_get);
    printf("SET_INT %ld %.6f\n", N, t_set);
    printf("GET_INT_UNLIM %ld %.6f\n", N, t_get_unlim);
    printf("SET_INT_UNLIM %ld %.6f\n", N, t_set_unlim);
    printf("LOOP %ld %.6f\n", N_LOOP, t_loop);
    printf("STARTUP %d %.6f\n", N_START, t_startup);
    printf("CHECK %d\n", ok);

    bloomx_destroy(in);
    return ok ? 0 : 1;
}
