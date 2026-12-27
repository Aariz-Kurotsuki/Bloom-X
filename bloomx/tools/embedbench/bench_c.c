/*
 * tools/embedbench/bench_c.c — C baseline for the cross-language embedding
 * benchmark (see tools/embedbench/run.sh).
 *
 * Not an embedder: it calls plain C functions through function pointers, the
 * "no runtime at all" lower bound for the same workloads (two-int add, nop and
 * a one-int task performed through a callback pointer).  Everything else in
 * the table adds a language runtime on top of this.
 *
 * Prints (one per line):  CALL_ADD / CALL_NOP / CALL_CB  <iters> <seconds>
 *                         CHECK <0|1>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>

static volatile long long sink;

static long long c_add(long long a, long long b) { return a + b; }
static long long c_nop(void)                    { return 1; }
static long long c_cb(long long x)              { return x + 1; }

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(void) {
    const long N = 1000000;
    /* volatile pointers: the calls must really happen once per iteration and
       must not be inlined or hoisted out of the loop */
    long long (*volatile add)(long long, long long) = c_add;
    long long (*volatile nop)(void)                 = c_nop;
    long long (*volatile cb)(long long)             = c_cb;
    long long sum = 0;
    int ok = 1;

    for (long i = 0; i < 1000; i++) sink = add(i, 1);

    double t0 = now_s();
    for (long i = 0; i < N; i++) sum += add(i, 1);
    double t_add = now_s() - t0;
    if (sum != N * (N + 1) / 2) ok = 0;

    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) sum += nop();
    double t_nop = now_s() - t0;
    if (sum != N) ok = 0;

    sum = 0;
    t0 = now_s();
    for (long i = 0; i < N; i++) sum += cb(i);
    double t_cb = now_s() - t0;
    if (sum != N * (N + 1) / 2) ok = 0;

    printf("CALL_ADD %ld %.6f\n", N, t_add);
    printf("CALL_NOP %ld %.6f\n", N, t_nop);
    printf("CALL_CB %ld %.6f\n", N, t_cb);
    printf("CHECK %d\n", ok);
    return ok ? 0 : 1;
}
