/* 08_list_ops — 800K push then 800K pop */
#include <stdio.h>
#include <stdlib.h>
int main(void) {
    const long long n = 800000;
    long long *lst = malloc((size_t)n * sizeof *lst);
    if (!lst) return 1;
    long long len = 0, i = 0, tot = 0;
    while (i < n) { lst[len++] = i; i++; }
    i = 0;
    while (i < n) { tot += lst[--len]; i++; }
    printf("%lld %lld\n", tot, len);
    free(lst);
    return 0;
}
