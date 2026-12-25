#include <stdio.h>
#include <math.h>
int main(void) {
    long long i = 0, a = 0;
    double f = 0.0;
    for (long long k = 0; k < 2000000; k++) {
        i = i + 1;
        a = a + (i - 1000000 < 0 ? 1000000 - i : i - 1000000)
              + llround((double)(i % 17) + 0.5)
              + (long long)floor((double)(i % 13) + 0.25);
        f = f + sqrt((double)i) + fabs(-(double)i * 0.5);
        if (i % 16 == 0) f = f + pow(1.5, 2.0);
    }
    printf("%lld %.17g %lld\n", a, f, i);
    return 0;
}
