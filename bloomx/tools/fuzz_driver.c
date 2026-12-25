/* tools/fuzz_driver.c — standalone mutation driver for the libFuzzer harnesses
   in tools/fuzz_lexer_parser.c, fuzz_json.c and fuzz_net.c.  Clang is not
   required: build the harness + this driver with gcc -fsanitize=address,undefined
   (see tools/run_fuzz_gcc.sh) and run: driver <iterations> <seed> [corpus_dir]. */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static uint64_t rng_state = 88172645463325252ull;
static uint64_t rnd(void) {
    uint64_t x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return rng_state = x;
}

#define MAX_SEEDS 512
#define MAX_SEED_SIZE (1 << 16)
static uint8_t *seeds[MAX_SEEDS];
static size_t seed_len[MAX_SEEDS];
static int nseeds = 0;

static void load_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && nseeds < MAX_SEEDS) {
        if (e->d_name[0] == '.') continue;
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            st.st_size > MAX_SEED_SIZE) continue;
        if ((size_t)st.st_size > MAX_SEED_SIZE) continue;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        uint8_t *buf = malloc((size_t)st.st_size);
        if (!buf) { fclose(f); continue; }
        if (fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size) {
            seeds[nseeds] = buf; seed_len[nseeds] = (size_t)st.st_size; nseeds++;
        } else free(buf);
        fclose(f);
    }
    closedir(d);
}

int main(int argc, char **argv) {
    long iters = argc > 1 ? atol(argv[1]) : 10000;
    if (argc > 2) rng_state ^= (uint64_t)strtoull(argv[2], NULL, 10) * 0x9E3779B97F4A7C15ull;
    if (argc > 3) load_dir(argv[3]);
    uint8_t buf[MAX_SEED_SIZE];
    for (long i = 0; i < iters; i++) {
        size_t n = 0;
        if (nseeds > 0 && (rnd() % 100) < 85) {
            int s = (int)(rnd() % (uint64_t)nseeds);
            n = seed_len[s];
            memcpy(buf, seeds[s], n);
            int ops = 1 + (int)(rnd() % 6);
            for (int k = 0; k < ops; k++) {
                uint64_t kind = rnd() % 6;
                if (kind <= 1 && n > 0) {
                    buf[rnd() % n] = (uint8_t)rnd();
                } else if (kind == 2 && n > 0) {
                    static const uint8_t interesting[] =
                        {0, 1, '\n', '\r', '"', '\\', '[', ']', '{', '}', '(',
                         ')', ':', ',', 0x7f, 0x80, 0xff};
                    buf[rnd() % n] = interesting[rnd() % sizeof(interesting)];
                } else if (kind == 3 && n < MAX_SEED_SIZE) {
                    size_t at = n ? rnd() % (n + 1) : 0;
                    uint8_t b = (uint8_t)rnd();
                    memmove(buf + at + 1, buf + at, n - at);
                    buf[at] = b; n++;
                } else if (kind == 4 && n > 1) {
                    size_t at = rnd() % n;
                    memmove(buf + at, buf + at + 1, n - at - 1); n--;
                } else if (kind == 5 && nseeds > 1) {
                    int s = (int)(rnd() % (uint64_t)nseeds);
                    size_t take = seed_len[s];
                    if (take > MAX_SEED_SIZE - n) take = MAX_SEED_SIZE - n;
                    if (take > 0) {
                        size_t at = n ? rnd() % (n + 1) : 0;
                        if (at + take > MAX_SEED_SIZE) take = MAX_SEED_SIZE - at;
                        memcpy(buf + at, seeds[s], take); n = at + take;
                    }
                }
            }
        } else {
            n = (size_t)(rnd() % 256);
            for (size_t k = 0; k < n; k++) buf[k] = (uint8_t)rnd();
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    printf("driver: %ld iterations, %d seeds, done\n", iters, nseeds);
    return 0;
}
