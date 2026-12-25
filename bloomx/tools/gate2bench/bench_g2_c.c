/* bench_g2_c.c — C direct-call baseline for the Gate 2 FFI benchmark.
 *
 * Usage: bench_g2_c <workload> [n]
 * Prints one line: "c <workload> <n> <seconds> <checksums...>"
 * Compiled together with g2lib.c so every workload calls the same helper
 * functions through a direct link-time call (no FFI bridge, no VM).
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *g2_greet(void);
const char *g2_offset(const char *s, int64_t off);
const char *g2_maybe(int64_t which);
int64_t g2_strlen(const char *s);
void g2_bump(int64_t n);
int64_t g2_counter_get(void);
int64_t g2_set_errno(int64_t code);
int64_t g2_ok(void);
int32_t g2_imix3(int32_t a, int32_t b, int32_t c);
int64_t g2_echo_i64(int64_t x);
double g2_echo_f64(double x);
int64_t g2_is_nan(double x);
double g2_from_bits64(int64_t b);

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    const char *wl = argc > 1 ? argv[1] : "str_arg";
    int64_t n = argc > 2 ? atoll(argv[2]) : 500000;
    const char *s = "abcdefghijklmnopqrstuvwxyz0123456789";

    if (strcmp(wl, "str_arg") == 0) {
        int64_t acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) { acc = (acc + g2_strlen(s)) % 1000000007; i++; }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "str_return_static") == 0) {
        int64_t acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            const char *r = g2_greet();
            acc = (acc + (int64_t)strlen(r)) % 1000000007;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "str_return_offset") == 0) {
        int64_t acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            const char *r = g2_offset(s, 5);
            acc = (acc + (int64_t)strlen(r)) % 1000000007;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "str_return_null") == 0) {
        int64_t hits = 0, nones = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            const char *r = g2_maybe(i % 2);
            if (r == NULL) nones++; else hits++;
            i++;
        }
        printf("c %s %lld %.9f %lld %lld\n", wl, (long long)n, now_s() - t0,
               (long long)hits, (long long)nones);
    } else if (strcmp(wl, "none_return") == 0) {
        int64_t nones = 0, i = 0;
        double t0 = now_s();
        while (i < n) { g2_bump(1); nones++; i++; }
        double dt = now_s() - t0;
        int64_t c = g2_counter_get() % 1000000007;
        printf("c %s %lld %.9f %lld %lld\n", wl, (long long)n, dt,
               (long long)nones, (long long)c);
    } else if (strcmp(wl, "errno_set") == 0) {
        int64_t acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            int64_t r = g2_set_errno(22);
            int64_t e = errno;
            acc = (acc + r + e) % 1000000007;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "errno_clean") == 0) {
        int64_t acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            errno = 0;
            int64_t r = g2_ok();
            int64_t e = errno;
            acc = (acc + r + e) % 1000000007;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "native_int3") == 0) {
        int64_t acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            int32_t r = g2_imix3((int32_t)(i % 1000000), (int32_t)((i + 1) % 1000000),
                                 (int32_t)((i + 2) % 1000000));
            acc = (acc + r) % 1000000007;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "native_float") == 0) {
        double x = 0.5, acc = 0.0;
        int64_t i = 0;
        double t0 = now_s();
        while (i < n) {
            acc = acc + g2_echo_f64(x);
            x = x + 0.5;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "edge_i64") == 0) {
        int64_t base = 9007199254740993LL, acc = 0, i = 0;
        double t0 = now_s();
        while (i < n) {
            int64_t v = g2_echo_i64(base + (i % 7));
            acc = (acc + (v % 1000003)) % 1000000007;
            i++;
        }
        printf("c %s %lld %.9f %lld\n", wl, (long long)n, now_s() - t0, (long long)acc);
    } else if (strcmp(wl, "edge_f64") == 0) {
        double nanv = g2_from_bits64(9221120237041090560LL);
        double infv = g2_from_bits64(9218868437227405312LL);
        int64_t nacc = 0, iacc = 0, i = 0;
        double facc = 0.0;
        double t0 = now_s();
        while (i < n) {
            nacc += g2_is_nan(nanv);
            iacc += g2_is_nan(infv);
            facc += g2_echo_f64(1.5);
            i++;
        }
        printf("c %s %lld %.9f %lld %lld %lld\n", wl, (long long)n, now_s() - t0,
               (long long)nacc, (long long)iacc, (long long)facc);
    } else {
        fprintf(stderr, "unknown workload: %s\n", wl);
        return 2;
    }
    return 0;
}
