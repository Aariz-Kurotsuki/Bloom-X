#include <stdio.h>
static long long g(long long x) { return x * 3 + 1; }
static long long f(long long x) { return g(x) + g(x + 1); }
int main(void) {
    long long s = 0, n = 400000;
    for (long long i = 0; i < n; i++) s += f(i);
    printf("%lld\n", s);
    return 0;
}
