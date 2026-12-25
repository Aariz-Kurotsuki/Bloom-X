#include <stdio.h>
int main(void) {
    long long s = 0;
    for (double c = 2000000.0; c > 0.0; c -= 1.0) s = s + 1;
    printf("%lld\n", s);
    return 0;
}
