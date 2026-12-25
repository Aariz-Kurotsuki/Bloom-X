#include <stdio.h>
int main(void) {
    long long i = 0, s = 0;
    while (i < 2000000) {
        switch (i % 3) {
            case 0: s = s + 1; break;
            case 1: s = s + 2; break;
            default: s = s + 3; break;
        }
        i = i + 1;
    }
    printf("%lld\n", s);
    return 0;
}
