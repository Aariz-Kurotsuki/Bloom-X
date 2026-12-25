/* tools/ffibench/bench_cos.c — C direct-call baseline (link-time libm). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 2000000;
    double x, acc, t0, dt;

    x = 0.5; acc = 0.0; t0 = now_s();
    for (long i = 0; i < n; i++) { acc += cos(x); x += 1e-6; }
    dt = now_s() - t0;
    printf("c_direct %ld %.9f %.17g\n", n, dt, acc);

    x = 0.5; acc = 0.0; t0 = now_s();
    for (long i = 0; i < n; i++) { acc += x; x += 1e-6; }
    dt = now_s() - t0;
    printf("c_plain %ld %.9f %.17g\n", n, dt, acc);
    return 0;
}
