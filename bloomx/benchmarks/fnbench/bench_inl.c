#include <stdio.h>
static long long imax(long long a, long long b) { return a > b ? a : b; }
static long long imin(long long a, long long b) { return a < b ? a : b; }
static double fmax2(double a, double b) { return a > b ? a : b; }
static double fmin2(double a, double b) { return a < b ? a : b; }
static double clamp(double x, double lo, double hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}
int main(void) {
    long long i = 0, s = 0;
    double f = 0.0;
    for (long long k = 0; k < 2000000; k++) {
        i = i + 1;
        s = s + imax(i, 1000000) + imin(i * 2, 1500000);
        f = f + fmax2((double)i * 0.5, 100000.0) + fmin2((double)i, 250000.0)
              + 1.5 * 1.5 + clamp((double)i * 0.25, 0.0, 100000.0);
    }
    printf("%lld %.17g %lld\n", s, f, i);
    return 0;
}
