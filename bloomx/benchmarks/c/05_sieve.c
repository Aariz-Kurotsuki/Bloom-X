/* 05_sieve — sieve of Eratosthenes up to 800,000 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void) {
    const long long n = 800000;
    unsigned char *flags = malloc((size_t)n + 1);
    if (!flags) return 1;
    long long i = 0;
    while (i <= n) { flags[i] = 1; i++; }
    i = 2;
    long long count = 0;
    while (i <= n) {
        if (flags[i]) {
            count++;
            long long j = i * i;
            while (j <= n) { flags[j] = 0; j += i; }
        }
        i++;
    }
    printf("%lld\n", count);
    free(flags);
    return 0;
}
