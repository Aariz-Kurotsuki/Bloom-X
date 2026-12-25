#include <stdio.h>
static long long sum(long long n, long long acc) {
    if (n == 0) return acc;
    return sum(n - 1, acc + n);
}
int main(void) {
    long long s = 0;
    for (long long i = 0; i < 200; i++) s += sum(4000, 0);
    printf("%lld\n", s);
    return 0;
}
