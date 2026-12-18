/* 15_dispatch — 1,000,000 indirect calls through a table of function pointers */
#include <stdio.h>
static long long f0(long long x) { return x + 1; }
static long long f1(long long x) { return x * 2; }
static long long f2(long long x) { return x + 7; }
int main(void) {
    long long (*table[3])(long long) = { f0, f1, f2 };
    const long long n = 1000000;
    long long acc = 1, i = 0;
    while (i < n) {
        long long (*fn)(long long) = table[i % 3];
        acc = fn(acc % 1009) % 1000003;
        i++;
    }
    printf("%lld\n", acc);
    return 0;
}
