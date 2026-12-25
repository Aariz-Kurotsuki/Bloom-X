#include <stdio.h>
static long long od(long long n);
static long long ev(long long n) { if (n < 1) return 1; return 1 + od(n - 1); }
static long long od(long long n) { if (n < 1) return 0; return 1 + ev(n - 1); }
int main(void) {
    long long s = 0;
    for (long long i = 0; i < 2000; i++) s += ev(60);
    printf("%lld\n", s);
    return 0;
}
