/* 12_matmul — 100x100 matrix multiply with half-integer valued floats */
#include <stdio.h>
#include <stdlib.h>
int main(void) {
    const int n = 100;
    double *A = malloc((size_t)n * n * sizeof *A);
    double *B = malloc((size_t)n * n * sizeof *B);
    double *C = malloc((size_t)n * n * sizeof *C);
    if (!A || !B || !C) return 1;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            A[i * n + j] = ((i * 7 + j * 3) % 10) * 0.5;
            B[i * n + j] = ((i * 5 + j * 2) % 10) * 0.5;
        }
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            double s = 0.0;
            for (int k = 0; k < n; k++) s = s + A[i * n + k] * B[k * n + j];
            C[i * n + j] = s;
        }
    printf("%lld %lld %lld\n", (long long)(C[0] * 2), (long long)(C[1 * n + 12] * 2),
           (long long)(C[(n - 1) * n + (n - 1)] * 2));
    free(A); free(B); free(C);
    return 0;
}
