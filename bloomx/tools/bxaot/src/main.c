/* main.c — bxaot command line driver.
 *
 * Usage: bxaot [-o output] input.bx
 * Compiles a typed Bloom-X subset to a static Linux x86-64 ELF executable.
 */
#define _POSIX_C_SOURCE 200809L
#include "bxaot.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static void usage(FILE *out) {
    fprintf(out,
        "usage: bxaot [-o OUTPUT] INPUT.bx\n"
        "       bxaot --version\n"
        "\n"
        "Ahead-of-time compiler for a statically typed Bloom-X subset.\n"
        "Emits a freestanding Linux x86-64 ELF executable directly (no\n"
        "assembler, linker or libc).  Default output: a.out\n"
        "See README.md for the supported subset and limits.\n");
}

static char *read_file(const char *path, size_t *out_len, const char **err) {
    FILE *f = fopen(path, "rb");
    if (!f) { *err = strerror(errno); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { *err = "cannot seek input"; fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { *err = "cannot size input"; fclose(f); return NULL; }
    if ((unsigned long)sz > (8u << 20)) { *err = "input file larger than 8 MiB"; fclose(f); return NULL; }
    rewind(f);
    char *buf = xmalloc((size_t)sz + 1);
    size_t got = fread(buf, 1, (size_t)sz, f);
    if (got != (size_t)sz && ferror(f)) { *err = "read error"; xfree(buf); fclose(f); return NULL; }
    buf[got] = 0;
    fclose(f);
    *out_len = got;
    return buf;
}

static int write_executable(const char *path, const uint8_t *data, size_t len) {
    /* atomic write: temp file in same directory, fsync, chmod 0755, rename */
    size_t plen = strlen(path);
    char *tmp = xmalloc(plen + 32);
    snprintf(tmp, plen + 32, "%s.tmp.%ld", path, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, 0755);
    if (fd < 0) {
        fprintf(stderr, "bxaot: cannot create %s: %s\n", tmp, strerror(errno));
        xfree(tmp);
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "bxaot: write %s: %s\n", tmp, strerror(errno));
            close(fd); unlink(tmp); xfree(tmp);
            return -1;
        }
        off += (size_t)n;
    }
    if (fchmod(fd, 0755) != 0) { /* non-fatal: umask may already allow exec */ }
    if (fsync(fd) != 0) { /* best effort */ }
    if (close(fd) != 0) {
        fprintf(stderr, "bxaot: close %s: %s\n", tmp, strerror(errno));
        unlink(tmp); xfree(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "bxaot: cannot rename %s to %s: %s\n", tmp, path, strerror(errno));
        unlink(tmp); xfree(tmp);
        return -1;
    }
    xfree(tmp);
    return 0;
}

int main(int argc, char **argv) {
    const char *input = NULL;
    const char *output = "a.out";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(stdout); return 0; }
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-V")) {
            printf("bxaot %s\n", BXAOT_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "-o")) {
            if (i + 1 >= argc) { usage(stderr); return BXAOT_EXIT_USAGE; }
            output = argv[++i];
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "bxaot: unknown option '%s'\n", argv[i]);
            usage(stderr);
            return BXAOT_EXIT_USAGE;
        }
        if (input) {
            fprintf(stderr, "bxaot: more than one input file\n");
            usage(stderr);
            return BXAOT_EXIT_USAGE;
        }
        input = argv[i];
    }
    if (!input) { usage(stderr); return BXAOT_EXIT_USAGE; }

    size_t len = 0;
    const char *err = NULL;
    char *src = read_file(input, &len, &err);
    if (!src) {
        fprintf(stderr, "bxaot: cannot read %s: %s\n", input, err ? err : "error");
        return BXAOT_EXIT_USAGE;
    }

    TokenList tl = lex_source(src, len, input);
    Program *prog = parse_program(&tl);
    typecheck_program(prog);
    uint8_t *img = NULL;
    size_t img_len = 0;
    if (compile_elf(prog, input, &img, &img_len) != 0) {
        fprintf(stderr, "bxaot: compilation failed for %s\n", input);
        return BXAOT_EXIT_COMPILE;
    }
    if (write_executable(output, img, img_len) != 0) return BXAOT_EXIT_COMPILE;
    xfree(img);
    xfree(src);
    tokenlist_free(&tl);
    return 0;
}
