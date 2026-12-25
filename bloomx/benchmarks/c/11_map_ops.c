/* 11_map_ops — 100,000 string-key inserts and lookups in an open-addressing map */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define CAP (1u << 18)
static char *keys[CAP];
static long long vals[CAP];

static uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}
static char *dup_key(const char *k) {
    size_t n = strlen(k) + 1;
    char *r = malloc(n);
    if (r) memcpy(r, k, n);
    return r;
}
static void put(const char *k, long long v) {
    uint32_t idx = fnv1a(k) & (CAP - 1);
    while (keys[idx]) {
        if (strcmp(keys[idx], k) == 0) { vals[idx] = v; return; }
        idx = (idx + 1) & (CAP - 1);
    }
    keys[idx] = dup_key(k);
    vals[idx] = v;
}
static long long get(const char *k) {
    uint32_t idx = fnv1a(k) & (CAP - 1);
    while (keys[idx]) {
        if (strcmp(keys[idx], k) == 0) return vals[idx];
        idx = (idx + 1) & (CAP - 1);
    }
    return 0;
}
int main(void) {
    const long long n = 100000;
    char buf[32];
    long long i = 0, acc = 0, len = 0;
    while (i < n) { snprintf(buf, sizeof buf, "k%lld", i); put(buf, i * 2); i++; }
    i = 0;
    while (i < n) { snprintf(buf, sizeof buf, "k%lld", i); acc += get(buf); i++; }
    for (i = 0; i < CAP; i++) if (keys[i]) len++;
    printf("%lld %lld\n", len, acc);
    return 0;
}
