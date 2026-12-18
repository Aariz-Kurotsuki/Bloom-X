/* expr.c — C reference for the JIT expression core benchmark (tools/jit_bench.c).
   Same three expressions, same inputs and iteration counts; prints ns/op. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static volatile long long sink;
static volatile double sinkf;

__attribute__((noinline)) static long long e_int1(long long a, long long b, long long c) { return a * b + c; }
__attribute__((noinline)) static long long e_int2(long long a, long long b, long long c) { return a * (b + c) - a / (b + 2) + c % 5; }
__attribute__((noinline)) static double e_flt1(double a, double b, double c) { return a * b + c * 0.5; }

int main(void) {
    const long long n1 = 3000000, n2 = 2000000;

    long long acc = 0;
    double t0 = now_s();
    for (long long i = 0; i < n1; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        acc += e_int1(a, b, c);
    }
    double t = now_s() - t0;
    sink = acc;
    printf("int1   %d   %7.2f ns/op   %lld\n", 3000000, t / (double)n1 * 1e9, acc);

    acc = 0;
    t0 = now_s();
    for (long long i = 0; i < n2; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        acc += e_int2(a, b, c);
    }
    t = now_s() - t0;
    sink = acc;
    printf("int2   %d   %7.2f ns/op   %lld\n", 2000000, t / (double)n2 * 1e9, acc);

    double facc = 0.0;
    t0 = now_s();
    for (long long i = 0; i < n2; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        facc += e_flt1((double)a, (double)b, (double)c);
    }
    t = now_s() - t0;
    sinkf = facc;
    printf("float  %d   %7.2f ns/op   %.1f\n", 2000000, t / (double)n2 * 1e9, facc);
    return 0;
}
