/* 06_str_concat — build a string by repeated concatenation (30,000 appends) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void) {
    long long n = 30000, i;
    size_t len = 0, cap = 1;
    char *s = malloc(cap);
    if (!s) return 1;
    s[0] = '\0';
    for (i = 0; i < n; i++) {
        if (len + 3 > cap) { cap *= 2; s = realloc(s, cap); if (!s) return 1; }
        memcpy(s + len, "ab", 2);
        len += 2;
        s[len] = '\0';
    }
    printf("%zu\n", len);
    free(s);
    return 0;
}
