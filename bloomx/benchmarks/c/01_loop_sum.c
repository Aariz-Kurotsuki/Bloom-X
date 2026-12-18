/* 01_loop_sum — 10M iterations of integer arithmetic in a while loop */
#include <stdio.h>
int main(void) {
    long long n = 10000000, i = 0, acc = 0;
    while (i < n) { acc = acc + i * 2; i++; }
    printf("%lld\n", acc);
    return 0;
}
