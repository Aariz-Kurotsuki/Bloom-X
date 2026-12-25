#include <stdio.h>
static long long fib(long long n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}
int main(void) {
    long long s = 0;
    for (long long i = 0; i < 1; i++) s += fib(32);
    printf("%lld\n", s);
    return 0;
}
