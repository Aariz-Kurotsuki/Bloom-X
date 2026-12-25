#include <stdio.h>
int main(void) {
    long long s = 0;
    for (long long i = 0; i < 2000000; i++) s = s + 1;
    printf("%lld\n", s);
    return 0;
}
