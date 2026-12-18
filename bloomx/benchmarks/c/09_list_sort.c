/* 09_list_sort — sort 200,000 LCG pseudo-random ints with the C library qsort */
#include <stdio.h>
#include <stdlib.h>
static int cmp(const void *pa, const void *pb) {
    long long a = *(const long long *)pa, b = *(const long long *)pb;
    return (a > b) - (a < b);
}
int main(void) {
    const long long n = 200000;
    long long *lst = malloc((size_t)n * sizeof *lst);
    if (!lst) return 1;
    long long x = 42, i = 0, acc = 0;
    while (i < n) {
        x = (x * 48271) % 2147483647;
        lst[i] = x;
        i++;
    }
    qsort(lst, (size_t)n, sizeof *lst, cmp);
    i = 0;
    while (i < n) {
        acc = (acc + lst[i] * (i % 7 + 1)) % 1000000007;
        i++;
    }
    printf("%lld\n", acc);
    free(lst);
    return 0;
}
