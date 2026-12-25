#include <stdio.h>
static long long bias = 17;
static long long weighted(const long long *xs, int n, long long w) {
    long long s = 0;
    for (int i = 0; i < n; i++) s += (long long)i * xs[i] * w;
    return s + bias;
}
int main(void) {
    long long xs[20];
    for (int i = 0; i < 20; i++) xs[i] = i + 1;
    long long k = 0, t = 0;
    while (k < 20000) { t += weighted(xs, 20, k % 4 + 1); k++; }
    printf("%lld\n", t);
    return 0;
}
