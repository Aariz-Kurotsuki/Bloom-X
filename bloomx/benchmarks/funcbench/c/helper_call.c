#include <stdio.h>
static long long helper(long long a, long long b) {
    long long x = a * 3 + b;
    if (x % 2 == 0) x = x - 1;
    switch (x % 3) {
        case 0: x = x + 7; break;
        case 1: x = x - 5; break;
        default: x = x + 1; break;
    }
    return x + a;
}
int main(void) {
    long long s = 0;
    long long n = 300000;
    for (long long i = 0; i < n; i++) s = s + helper(i, 7) - helper(i, 3) % 5;
    printf("%lld\n", s);
    return 0;
}
