/* 10_quicksort — in-language quicksort (Hoare partition) of 20,000 LCG ints */
#include <stdio.h>
#include <stdlib.h>
static long long *arr;
static void qsort_h(long long lo, long long hi) {
    if (lo >= hi) return;
    long long pivot = arr[(lo + hi) / 2];
    long long i = lo, j = hi;
    while (i <= j) {
        while (arr[i] < pivot) i++;
        while (arr[j] > pivot) j--;
        if (i <= j) {
            long long t = arr[i]; arr[i] = arr[j]; arr[j] = t;
            i++; j--;
        }
    }
    if (lo < j) qsort_h(lo, j);
    if (i < hi) qsort_h(i, hi);
}
int main(void) {
    const long long n = 20000;
    arr = malloc((size_t)n * sizeof *arr);
    if (!arr) return 1;
    long long x = 42, i = 0, acc = 0;
    while (i < n) { x = (x * 48271) % 2147483647; arr[i] = x; i++; }
    qsort_h(0, n - 1);
    i = 0;
    while (i < n) {
        acc = (acc + arr[i] * (i % 7 + 1)) % 1000000007;
        i++;
    }
    printf("%lld\n", acc);
    free(arr);
    return 0;
}
