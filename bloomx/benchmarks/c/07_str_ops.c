/* 07_str_ops — 200,000 x (replace a word + substring search) */
#include <stdio.h>
#include <string.h>
static void replace_world(const char *s, char *out) {
    const char *p = strstr(s, "world");
    size_t pre = (size_t)(p - s);
    memcpy(out, s, pre);
    memcpy(out + pre, "earth", 5);
    strcpy(out + pre + 5, p + 5);
}
int main(void) {
    const long long n = 200000;
    const char *t = "hello world bloomx";
    char tmp[64];
    long long hits = 0, i = 0;
    while (i < n) {
        replace_world(t, tmp);
        if (strstr(tmp, "earth")) hits++;
        i++;
    }
    printf("%lld\n", hits);
    return 0;
}
