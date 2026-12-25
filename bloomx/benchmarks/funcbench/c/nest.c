#include <stdio.h>
static long long inc(long long x) { return x + 1; }
static long long dbl(long long x) { return x * 2; }
static long long noinline4(long long a, long long b, long long c, long long d) {
    return a * 2 + b * 3 + c * 5 + d * 7;
}
static long long outer(long long x) {
    return noinline4(inc(x), dbl(x), inc(dbl(x)), dbl(inc(x)));
}
int main(void) {
    long long s = 0, n = 200000;
    for (long long i = 0; i < n; i++) s += outer(i);
    printf("%lld\n", s);
    return 0;
}
