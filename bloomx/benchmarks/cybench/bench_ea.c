#include <stdio.h>
int main(void) {
    long long xs[1000];
    for (long long i = 0; i < 1000; i++) xs[i] = i + 1;
    long long s = 0, r = 0;
    for (long long p = 0; p < 2000; p++) {
        r = r + 1;
        for (long long i = 0; i < 1000; i++) s = s + xs[i];
    }
    printf("%lld %lld\n", s, r);
    return 0;
}
