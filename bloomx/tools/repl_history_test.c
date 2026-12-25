/* repl_history_test.c — unit tests for the custom REPL history store.
 *
 * Build/run: make test-repl-history
 * Covers: add/get ordering, blank + consecutive-dup skip, erase-old-duplicates
 * move-to-newest, slot-pool eviction at capacity, long-line cap, hash table
 * growth + tombstone-free deletion under a randomized model check, and
 * load/save round-trip with CRLF, over-long lines, and bad paths.
 */
#include "repl_history.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_fail++; \
    } else { g_pass++; } \
} while (0)

static int same_history(const ReplHistory *h, const char **want, int n) {
    if (repl_history_count(h) != n) return 0;
    for (int i = 0; i < n; i++) {
        const char *got = repl_history_get(h, i);
        if (!got || strcmp(got, want[i]) != 0) return 0;
    }
    return 1;
}

static void test_basic(void) {
    ReplHistory *h = repl_history_new(8);
    CHECK(h != NULL);
    CHECK(repl_history_count(h) == 0);
    CHECK(repl_history_get(h, 0) == NULL);
    CHECK(repl_history_get(h, -1) == NULL);

    repl_history_add(h, "a");
    repl_history_add(h, "b");
    repl_history_add(h, "c");
    const char *want[] = { "a", "b", "c" };
    CHECK(repl_history_count(h) == 3);
    CHECK(same_history(h, want, 3));
    CHECK(repl_history_get(h, 3) == NULL);

    /* Blank / whitespace-only lines are ignored. */
    repl_history_add(h, "");
    repl_history_add(h, "   \t  ");
    CHECK(repl_history_count(h) == 3);

    /* Consecutive duplicate is skipped. */
    repl_history_add(h, "c");
    CHECK(same_history(h, want, 3));

    /* Older duplicate is erased and re-appended as newest. */
    repl_history_add(h, "a");
    const char *want2[] = { "b", "c", "a" };
    CHECK(same_history(h, want2, 3));

    /* NULL arguments are harmless. */
    repl_history_add(NULL, "x");
    repl_history_add(h, NULL);
    CHECK(repl_history_count(NULL) == 0);
    CHECK(repl_history_get(NULL, 0) == NULL);
    repl_history_free(NULL);
    repl_history_free(h);
}

static void test_eviction(void) {
    ReplHistory *h = repl_history_new(4);
    for (int i = 0; i < 10; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "line-%d", i);
        repl_history_add(h, buf);
    }
    const char *want[] = { "line-6", "line-7", "line-8", "line-9" };
    CHECK(same_history(h, want, 4));

    /* Duplicate at the oldest surviving slot, moved to newest. */
    repl_history_add(h, "line-6");
    const char *want2[] = { "line-7", "line-8", "line-9", "line-6" };
    CHECK(same_history(h, want2, 4));

    /* Consecutive duplicate at capacity does not evict anything. */
    repl_history_add(h, "line-6");
    CHECK(same_history(h, want2, 4));

    /* New line evicts oldest (line-7). */
    repl_history_add(h, "new");
    const char *want3[] = { "line-8", "line-9", "line-6", "new" };
    CHECK(same_history(h, want3, 4));
    repl_history_free(h);
}

static void test_long_lines(void) {
    ReplHistory *h = repl_history_new(16);
    char *exact = (char *)malloc(4100);
    memset(exact, 'x', 4096);
    exact[4096] = '\0';
    repl_history_add(h, exact);
    CHECK(repl_history_count(h) == 1);
    CHECK(repl_history_get(h, 0) && strlen(repl_history_get(h, 0)) == 4096);

    char *toolong = (char *)malloc(4200);
    memset(toolong, 'y', 4097);
    toolong[4097] = '\0';
    repl_history_add(h, toolong);
    CHECK(repl_history_count(h) == 1);

    /* Adding the same over-long line does not disturb the stored history. */
    repl_history_add(h, toolong);
    CHECK(repl_history_count(h) == 1);
    CHECK(repl_history_get(h, 0) && strcmp(repl_history_get(h, 0), exact) == 0);
    free(exact);
    free(toolong);
    repl_history_free(h);
}

static void test_rehash_many(void) {
    ReplHistory *h = repl_history_new(500);
    char buf[64];
    for (int i = 0; i < 4000; i++) {
        snprintf(buf, sizeof(buf), "cmd %d", i);
        repl_history_add(h, buf);
    }
    CHECK(repl_history_count(h) == 500);
    CHECK(strcmp(repl_history_get(h, 0), "cmd 3500") == 0);
    CHECK(strcmp(repl_history_get(h, 499), "cmd 3999") == 0);
    /* Oldest entries are gone; newer ones still resolve through the hash. */
    repl_history_add(h, "cmd 3500");
    CHECK(repl_history_count(h) == 500);
    CHECK(strcmp(repl_history_get(h, 0), "cmd 3501") == 0);
    CHECK(strcmp(repl_history_get(h, 499), "cmd 3500") == 0);
    repl_history_add(h, "cmd 100");
    CHECK(repl_history_count(h) == 500);
    CHECK(strcmp(repl_history_get(h, 0), "cmd 3502") == 0); /* evicted on cap */
    CHECK(strcmp(repl_history_get(h, 499), "cmd 100") == 0);
    repl_history_free(h);
}

/* Randomized model check: run the same policy on a plain array and compare
   the whole history after every operation. Exercises hash-table deletion,
   backward-shift, rehash, and FIFO ring/index alignment together. */
static unsigned long long g_rng = 88172645463325252ULL;
static unsigned long long rng_next(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

static void test_model_random(void) {
    enum { CAP = 16, KEYS = 24, OPS = 6000 };
    ReplHistory *h = repl_history_new(CAP);
    const char *model[CAP];
    int mcount = 0;
    char keys[KEYS][16];
    for (int i = 0; i < KEYS; i++) snprintf(keys[i], sizeof(keys[i]), "k%d", i);
    /* A few keys share hash-table neighbourhoods to stress probing. */
    int ok = 1;
    for (int op = 0; op < OPS && ok; op++) {
        const char *line = keys[rng_next() % KEYS];
        if (rng_next() % 17 == 0) line = "";             /* blank line       */
        repl_history_add(h, line);
        if (line[0] == '\0') continue;
        /* Model policy. */
        if (mcount > 0 && strcmp(model[mcount - 1], line) == 0) continue;
        int found = -1;
        for (int i = 0; i < mcount; i++)
            if (strcmp(model[i], line) == 0) { found = i; break; }
        if (found >= 0) {
            for (int i = found; i + 1 < mcount; i++) model[i] = model[i + 1];
            mcount--;
        } else if (mcount == CAP) {
            for (int i = 0; i + 1 < mcount; i++) model[i] = model[i + 1];
            mcount--;
        }
        model[mcount++] = line;
        if (repl_history_count(h) != mcount) { ok = 0; break; }
        for (int i = 0; i < mcount; i++) {
            const char *got = repl_history_get(h, i);
            if (!got || strcmp(got, model[i]) != 0) { ok = 0; break; }
        }
    }
    CHECK(ok);
    CHECK(repl_history_count(h) == mcount);
    repl_history_free(h);
}

static void test_load_save(void) {
    char dir[] = "/tmp/bx_hist_test_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[512], tmp_path[512];
    snprintf(path, sizeof(path), "%s/history.txt", dir);
    snprintf(tmp_path, sizeof(tmp_path), "%s/history.txt.tmp", dir);

    /* Missing file loads as zero entries; bad saves fail cleanly. */
    ReplHistory *h = repl_history_new(8);
    CHECK(repl_history_load(h, path) == 0);
    CHECK(repl_history_count(h) == 0);
    CHECK(repl_history_save(h, path) == 1);
    CHECK(access(path, F_OK) == 0);
    CHECK(access(tmp_path, F_OK) != 0);
    remove(path);

    /* Write a file with CRLF line endings, blanks, and an over-long line. */
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    fputs("alpha\r\n", f);
    fputs("beta\n", f);
    fputs("\n", f);
    fputs("gamma\n", f);
    fputs("beta\n", f);              /* duplicate of older entry */
    for (int i = 0; i < 5000; i++) fputc('z', f);
    fputc('\n', f);
    fputs("delta-no-newline", f);
    fclose(f);

    CHECK(repl_history_load(h, path) == 5);
    const char *want[] = { "alpha", "gamma", "beta", "delta-no-newline" };
    CHECK(same_history(h, want, 4));

    /* Save uses temp+rename and round-trips through load. */
    CHECK(repl_history_save(h, path) == 1);
    CHECK(access(tmp_path, F_OK) != 0);
    ReplHistory *h2 = repl_history_new(8);
    CHECK(repl_history_load(h2, path) == 4);
    CHECK(same_history(h2, want, 4));

    /* Save to an unwritable directory fails without crashing. */
    char bad[512];
    snprintf(bad, sizeof(bad), "%s/no_such_dir/hist", dir);
    CHECK(repl_history_save(h2, bad) == 0);
    CHECK(repl_history_save(h2, "") == 0);
    CHECK(repl_history_save(NULL, path) == 0);
    CHECK(repl_history_load(NULL, path) == 0);
    CHECK(repl_history_load(h2, NULL) == 0);
    CHECK(repl_history_load(h2, bad) == 0);

    char cleanup[600];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", dir);
    if (system(cleanup) != 0) { /* best effort */ }
    repl_history_free(h);
    repl_history_free(h2);
}

static void test_cap_edge(void) {
    /* cap <= 0 falls back to the default (500). */
    ReplHistory *h = repl_history_new(0);
    CHECK(h != NULL);
    for (int i = 0; i < 600; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "n%d", i);
        repl_history_add(h, buf);
    }
    CHECK(repl_history_count(h) == 500);
    CHECK(strcmp(repl_history_get(h, 0), "n100") == 0);
    CHECK(strcmp(repl_history_get(h, 499), "n599") == 0);
    repl_history_free(h);

    /* Capacity of one keeps only the newest line. */
    h = repl_history_new(1);
    repl_history_add(h, "one");
    repl_history_add(h, "two");
    repl_history_add(h, "three");
    CHECK(repl_history_count(h) == 1);
    CHECK(strcmp(repl_history_get(h, 0), "three") == 0);
    repl_history_free(h);
}

int main(void) {
    test_basic();
    test_eviction();
    test_long_lines();
    test_rehash_many();
    test_model_random();
    test_load_save();
    test_cap_edge();
    printf("repl_history_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
