/* bench_stress.c — C direct baseline for the BloomX stress benchmark.
 *
 * Usage: bench_stress_c <workload> [n]
 * Prints one line: "c_<workload> <n> <seconds> <checksum...>"
 * Compiled together with stresslib.c so the ffi_mixed workload calls the
 * same functions through a direct link-time call (no bridge).
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* From stresslib.c (compiled in the same binary). */
int64_t sl_mix6(int32_t a, int64_t b, double x, float y, bool flag, int64_t c);
double  sl_fmix4(double a, double b, double c, double d);
int32_t sl_imix3(int32_t a, int32_t b, int32_t c);
bool    sl_pred2(int32_t a, int32_t b);
float   sl_f32mix2(float a, float b);

static int64_t fib(int64_t n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

static int64_t mix4(int64_t a, int64_t b, int64_t c, int64_t d) {
    return (a * 7 + b * 13 + c * 17 + d * 19) % 1000003;
}

static int64_t grid(int64_t nn) {
    int64_t t = 0;
    for (int64_t i = 0; i < nn; i++) {
        int64_t j = 0;
        while (j < nn) {
            if (j == nn - 1) {
                t = t + i;
                j++;
                continue;
            }
            t = t + (i * 3 + j * 5) % 1009;
            if (t > 900000000) break;
            j++;
        }
    }
    return t % 1000000007;
}

int main(int argc, char **argv) {
    const char *wl = argc > 1 ? argv[1] : "ffi_libm";
    long long n = argc > 2 ? atoll(argv[2]) : 1000000;

    if (strcmp(wl, "ffi_libm") == 0) {
        double x = 0.5, y = 1.25, acc = 0.0, t0 = now_s();
        for (long long i = 0; i < n; i++) {
            acc = acc + cos(x) + sin(y) + sqrt(x + 1.0) + exp(y * 0.01) + log(x + 2.0);
            acc = acc + pow(x + 0.5, 1.5) + atan2(y, x + 1.0) + fmod(x * 7.0, 1.25) + hypot(x, y);
            x = x + 0.000001;
            y = y + 0.0000005;
        }
        double dt = now_s() - t0;
        printf("c_ffi_libm %lld %.9f %.17g\n", n, dt, acc);
    } else if (strcmp(wl, "ffi_mixed") == 0) {
        long long i = 0;
        double fx = 0.5, fy = 0.25, af = 0.0, t0 = now_s();
        int64_t ai = 0, hits = 0;
        for (; i < n; i++) {
            bool flag = (i % 2) == 0;
            int64_t m = sl_mix6((int32_t)i, i * 3, fx, fy, flag, i + 7);
            double f = sl_fmix4(fx, fy, 1.5, 0.25);
            int32_t q = sl_imix3((int32_t)i, (int32_t)(i + 1), (int32_t)(i + 2));
            bool p = sl_pred2((int32_t)i, (int32_t)(i + 3));
            float r = sl_f32mix2((float)fx, (float)fy);
            ai = (ai + m + q) % 1000000007;
            af = af + f + r;
            if (p) hits = hits + 1;
            fx = fx + 0.0000005;
            fy = fy + 0.00000025;
        }
        double dt = now_s() - t0;
        printf("c_ffi_mixed %lld %.9f %lld %.17g %lld\n", n, dt, (long long)ai, af, (long long)hits);
    } else if (strcmp(wl, "float_kernel") == 0) {
        double a = 0.1, b = 0.2, c = 0.3, d = 0.4, e = 0.5;
        double f = 0.6, g = 0.7, h = 0.8, x = 0.5, acc = 0.0, t0 = now_s();
        for (long long i = 0; i < n; i++) {
            a = a + 0.000001 * (b - a);
            b = b + 0.000001 * (c - b);
            c = c + 0.000001 * (d - c);
            d = d + 0.000001 * (e - d);
            e = e + 0.000001 * (f - e);
            f = f + 0.000001 * (g - f);
            g = g + 0.000001 * (h - g);
            h = h + 0.000001 * (a - h);
            x = x * 0.999999 + 0.0000005;
            double p = ((((a * x + b) * x + c) * x + d) * x + e) * x + f;
            if (p > g) acc = acc + p + h; else acc = acc - p * 0.5;
        }
        double dt = now_s() - t0;
        printf("c_float_kernel %lld %.9f %.17g\n", n, dt, acc);
    } else if (strcmp(wl, "int_kernel") == 0) {
        int64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, acc = 0, t0 = 0;
        double ts = now_s();
        for (long long i = 0; i < n; i++) {
            a = (a * 48271 + 11) % 1000003;
            b = (b * 16807 + 7) % 1000033;
            c = (c * 69621 + 13) % 1000037;
            d = (a + b) / 7;
            e = (c + d) % 997;
            if (a > b) f = f + e + 1; else f = (f + a) % 999983;
            acc = (acc + a + b + c + d + e + f) % 1000000007;
        }
        double dt = now_s() - ts;
        (void)t0;
        printf("c_int_kernel %lld %.9f %lld\n", n, dt, (long long)acc);
    } else if (strcmp(wl, "calls") == 0) {
        int64_t acc = 0;
        double t0 = now_s();
        for (long long i = 0; i < n; i++) {
            acc = (acc + mix4(i, i + 1, i + 2, i + 3)) % 1000000007;
            if ((i % 100000) == 0) acc = (acc + grid(12)) % 1000000007;
        }
        double dt = now_s() - t0;
        printf("c_calls %lld %.9f %lld\n", n, dt, (long long)acc);
    } else if (strcmp(wl, "rec_fib") == 0) {
        double t0 = now_s();
        int64_t r = fib(n);
        double dt = now_s() - t0;
        printf("c_rec_fib %lld %.9f %lld\n", n, dt, (long long)r);
    } else {
        fprintf(stderr, "unknown workload: %s\n", wl);
        return 2;
    }
    return 0;
}
