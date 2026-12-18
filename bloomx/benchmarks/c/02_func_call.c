/* 02_func_call — 5M calls to a small function */
#include <stdio.h>
static long long step(long long x) { return x * 3 + 1; }
int main(void) {
    long long n = 5000000, i = 0, acc = 0;
    while (i < n) { acc = (acc + step(i)) % 1000000007; i++; }
    printf("%lld\n", acc);
    return 0;
}
