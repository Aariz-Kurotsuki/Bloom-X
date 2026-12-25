/* jit_loops — C reference for the BloomX JIT loop benchmarks.
   Usage: loops <int_loop|float_loop|int_cmp|float_cmp>
   Each loop is 2,000,000 iterations and prints the same checksum as the
   matching .bx script. */
#include <stdio.h>
#include <string.h>

#define N 2000000

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "int_loop";
    long long i;

    if (strcmp(which, "int_loop") == 0) {
        long long s = 0;
        for (i = 0; i < N; i++) s = s + i * 3 + 7;
        printf("%lld\n", s);
    } else if (strcmp(which, "float_loop") == 0) {
        double s = 0.0;
        for (i = 0; i < N; i++) s = s + (double)i * 0.5 + 7.0;
        printf("%.1f\n", s);
    } else if (strcmp(which, "int_cmp") == 0) {
        long long n = 0;
        for (i = 0; i < N; i++)
            if (i * 3 + 7 > 1500000) n = n + 1;
        printf("%lld\n", n);
    } else if (strcmp(which, "float_cmp") == 0) {
        double s = 0.0;
        for (i = 0; i < N; i++)
            if ((double)i * 0.5 + 1.0 >= 500000.0) s = s + (double)i * 0.5 + 1.0;
        printf("%.1f\n", s);
    } else {
        return 2;
    }
    return 0;
}
