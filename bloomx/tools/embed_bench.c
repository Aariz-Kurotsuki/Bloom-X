/*
 * tools/embed_bench.c — embedding experiment micro-benchmark.
 *
 * Measures the host → BloomX boundary:
 *   call  : bloomx_call("add", 2 ints) -> int
 *   call  : bloomx_call("join", 2 strs) -> str (copied out)
 *   get   : bloomx_get(int var)
 *   set   : bloomx_set(int var)
 *   get/set on a second instance created with BX_MEM_UNLIMITED (item A)
 *
 * Build + run: make bench-embed
 */

#include <stdio.h>
#include <time.h>
#include <string.h>

#include "../src/embed.h"

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

int main(void) {
    BloomXInstance *in = bloomx_create(NULL);
    if (!in) { printf("create failed\n"); return 1; }

    static const char *src =
        "letx x: 0\n"
        "func add(a, b) -> any: [\n"
        "    <~ a + b\n"
        "]\n"
        "func join(a, b) -> str: [\n"
        "    <~ a + b\n"
        "]\n"
        "func nop() -> any: [\n"
        "    <~ 1\n"
        "]\n";
    if (bloomx_load_source(in, src, "bench") != BX_OK) {
        printf("load error: %s\n", bloomx_last_error(in, NULL, NULL));
        bloomx_destroy(in);
        return 1;
    }

    const int N = 200000;
    BxValue r;

    /* warm-up */
    BxValue ia[2] = { bxv_int(1), bxv_int(2) };
    for (int i = 0; i < 1000; i++) bloomx_call(in, "add", 2, ia, &r);

    double t0 = now_ms();
    for (int i = 0; i < N; i++) {
        ia[0].v.i = i; ia[1].v.i = 1;
        bloomx_call(in, "add", 2, ia, &r);
    }
    double t_add = now_ms() - t0;
    long long last_add = (long long)r.v.i;

    t0 = now_ms();
    for (int i = 0; i < N; i++) bloomx_call(in, "nop", 0, NULL, &r);
    double t_nop = now_ms() - t0;

    BxValue sa[2] = { bxv_str("hello "), bxv_str("world") };
    for (int i = 0; i < 1000; i++) bloomx_call(in, "join", 2, sa, &r);
    t0 = now_ms();
    for (int i = 0; i < N / 2; i++) bloomx_call(in, "join", 2, sa, &r);
    double t_join = now_ms() - t0;
    char last_join[64];
    snprintf(last_join, sizeof last_join, "%s", r.v.s ? r.v.s : "");

    BxValue v = bxv_int(0);
    t0 = now_ms();
    for (int i = 0; i < N; i++) {
        v.v.i = i;
        bloomx_set(in, "x", &v);
    }
    double t_set = now_ms() - t0;

    BxValue out;
    t0 = now_ms();
    for (int i = 0; i < N; i++) bloomx_get(in, "x", &out);
    double t_get = now_ms() - t0;

    /* Item A: the same boundary on an instance with no memory budget
       (mem_bytes = BX_MEM_UNLIMITED): the limit machinery is gated off. */
    double t_set_u = 0, t_get_u = 0;
    long long last_x_u = -1;
    BloomXInstance *un = bloomx_create(NULL);
    BxLimits ulim = { 0, BX_MEM_UNLIMITED };
    if (un && bloomx_set_limits(un, &ulim) == BX_OK &&
        bloomx_load_source(un, src, "bench") == BX_OK) {
        BxValue uv = bxv_int(0), uo;
        for (int i = 0; i < 1000; i++) bloomx_set(un, "x", &uv);
        t0 = now_ms();
        for (int i = 0; i < N; i++) {
            uv.v.i = i;
            bloomx_set(un, "x", &uv);
        }
        t_set_u = now_ms() - t0;
        t0 = now_ms();
        for (int i = 0; i < N; i++) bloomx_get(un, "x", &uo);
        t_get_u = now_ms() - t0;
        last_x_u = (long long)uo.v.i;
    } else {
        printf("unlimited instance setup failed\n");
    }
    if (un) bloomx_destroy(un);

#define NS(ms, n) ((ms) * 1e6 / (double)(n))
    printf("\n  Embedding boundary (median-free single run, x86-64, -O2)\n");
    printf("    call add(int, int) -> int     %7.1f ns/op   (%d calls)\n", NS(t_add, N), N);
    printf("    call nop() -> int             %7.1f ns/op   (%d calls)\n", NS(t_nop, N), N);
    printf("    call join(str, str) -> str    %7.1f ns/op   (%d calls)\n", NS(t_join, N / 2), N / 2);
    printf("    bloomx_set(int)               %7.1f ns/op   (%d sets)\n", NS(t_set, N), N);
    printf("    bloomx_get(int)               %7.1f ns/op   (%d gets)\n", NS(t_get, N), N);
    printf("    bloomx_set(int), unlimited    %7.1f ns/op   (%d sets)\n", NS(t_set_u, N), N);
    printf("    bloomx_get(int), unlimited    %7.1f ns/op   (%d gets)\n", NS(t_get_u, N), N);
    printf("    final x = %lld, last add = %lld, last join = \"%s\", unlimited x = %lld\n",
           (long long)out.v.i, last_add, last_join, last_x_u);

    bloomx_destroy(in);
    return 0;
}
