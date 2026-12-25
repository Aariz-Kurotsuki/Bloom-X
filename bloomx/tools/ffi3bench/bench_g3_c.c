#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { int32_t x; double y; } Point;
int32_t sum4_i32(const int32_t *xs, int32_t n);
Point add_point(Point a, Point b);
double norm2_in(const Point *p);
int32_t fill_point(Point *p);
int32_t apply_bin(int32_t x, int32_t y, int32_t (*f)(int32_t, int32_t));
static int32_t cb_add(int32_t a, int32_t b) { return a + b; }

static double now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *wl = argv[1];
    long n = atol(argv[2]);
    double t0 = now();
    int64_t checksum = 0;
    if (!strcmp(wl, "in_list")) {
        const int32_t xs[4] = { 1, 2, 3, 4 };
        int64_t acc = 0;
        for (long i = 0; i < n; i++) acc = (acc + sum4_i32(xs, 4)) % 1000000007;
        checksum = acc;
    } else if (!strcmp(wl, "struct_in")) {
        Point p = { 3, 4.5 };
        double acc = 0.0;
        for (long i = 0; i < n; i++) acc += norm2_in(&p);
        printf("c %s %ld %.9f %.6f\n", wl, n, now() - t0, acc);
        return 0;
    } else if (!strcmp(wl, "struct_value")) {
        Point a = { 3, 4.5 }, b = { 1, 0.5 };
        double acc = 0.0;
        for (long i = 0; i < n; i++) { Point r = add_point(a, b); acc += r.y; }
        printf("c %s %ld %.9f %.6f\n", wl, n, now() - t0, acc);
        return 0;
    } else if (!strcmp(wl, "struct_out")) {
        Point o = { 0, 0.0 };
        int64_t acc = 0;
        for (long i = 0; i < n; i++) acc = (acc + fill_point(&o)) % 1000000007;
        checksum = acc;
    } else if (!strcmp(wl, "callback")) {
        int64_t acc = 0;
        for (long i = 0; i < n; i++) acc = (acc + apply_bin(10, 20, cb_add)) % 1000000007;
        checksum = acc;
    } else return 2;
    printf("c %s %ld %.9f %lld\n", wl, n, now() - t0, (long long)checksum);
    return 0;
}
