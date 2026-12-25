#include <stdio.h>
static long long sum_to(long long n) {
    long long s = 0, i = 0;
    while (i < n) { s += i; i++; }
    return s;
}
int main(void) {
    long long k = 0, t = 0;
    while (k < 100000) { t += sum_to(1000); k++; }
    printf("%lld\n", t);
    return 0;
}
