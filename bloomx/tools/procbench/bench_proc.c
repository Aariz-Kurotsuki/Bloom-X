/*
 * tools/procbench/bench_proc.c — C baseline for the cross-language subprocess
 * benchmark (see tools/procbench/run.sh).
 *
 * Hand-written posix_spawnp + poll-drain + waitpid with stdin from /dev/null
 * and stdout/stderr captured into reusable buffers — the "as fast as a
 * subprocess gets" reference the other drivers are compared against.  No
 * argument parsing beyond the four positional values, no shell.
 *
 * Usage: bench_proc <iters> <cat_iters> <bigfile> <bigfile_bytes>
 * Prints:  SPAWN <n> <seconds> / ECHO <n> <seconds> / CAT <n> <bytes> <seconds>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct { unsigned char *data; size_t len, cap; } Buf;

extern char **environ;

static void buf_add(Buf *b, const unsigned char *p, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap : 65536;
        while (nc < b->len + n) nc *= 2;
        unsigned char *np = realloc(b->data, nc);
        if (!np) { perror("realloc"); exit(1); }
        b->data = np;
        b->cap = nc;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

/* Run argv[0] once; return its exit code (128 + signal), output in out/err. */
static int run_capture(char *const argv[], Buf *out, Buf *err) {
    int op[2], ep[2];
    if (pipe(op) != 0 || pipe(ep) != 0) { perror("pipe"); exit(1); }
    fcntl(op[0], F_SETFD, FD_CLOEXEC); fcntl(op[1], F_SETFD, FD_CLOEXEC);
    fcntl(ep[0], F_SETFD, FD_CLOEXEC); fcntl(ep[1], F_SETFD, FD_CLOEXEC);

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, op[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, ep[1], STDERR_FILENO);
    pid_t pid;
    int se = posix_spawnp(&pid, argv[0], &fa, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (se != 0) { fprintf(stderr, "posix_spawnp: %s\n", strerror(se)); exit(1); }
    close(op[1]); close(ep[1]);

    int ofd = op[0], efd = ep[0];
    unsigned char chunk[65536];
    out->len = 0;
    err->len = 0;
    while (ofd >= 0 || efd >= 0) {
        struct pollfd pfd[2];
        int nf = 0;
        if (ofd >= 0) { pfd[nf].fd = ofd; pfd[nf].events = POLLIN; pfd[nf].revents = 0; nf++; }
        if (efd >= 0) { pfd[nf].fd = efd; pfd[nf].events = POLLIN; pfd[nf].revents = 0; nf++; }
        if (poll(pfd, (nfds_t)nf, -1) < 0) {
            if (errno == EINTR) continue;
            perror("poll"); exit(1);
        }
        int i = 0;
        if (ofd >= 0) {
            if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r;
                do { r = read(ofd, chunk, sizeof chunk); } while (r < 0 && errno == EINTR);
                if (r > 0) buf_add(out, chunk, (size_t)r);
                else { close(ofd); ofd = -1; }
            }
            i++;
        }
        if (efd >= 0 && (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t r;
            do { r = read(efd, chunk, sizeof chunk); } while (r < 0 && errno == EINTR);
            if (r > 0) buf_add(err, chunk, (size_t)r);
            else { close(efd); efd = -1; }
        }
    }

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 1;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s <iters> <cat_iters> <bigfile> <bigfile_bytes>\n", argv[0]);
        return 2;
    }
    int iters = atoi(argv[1]), citers = atoi(argv[2]);
    const char *big = argv[3];
    size_t want = (size_t)strtoull(argv[4], NULL, 10);
    if (iters < 1 || citers < 1) { fprintf(stderr, "bad counts\n"); return 2; }

    char *spawn_argv[] = { "/bin/true", NULL };
    char *echo_argv[]  = { "/bin/echo", "hello", NULL };
    char *cat_argv[]   = { "/bin/cat", (char *)big, NULL };
    Buf out = { NULL, 0, 0 }, err = { NULL, 0, 0 };

    /* Warm-up (not timed). */
    if (run_capture(spawn_argv, &out, &err) != 0) return 5;
    if (run_capture(echo_argv, &out, &err) != 0 || out.len != 6 ||
        memcmp(out.data, "hello\n", 6) != 0) return 5;
    if (run_capture(cat_argv, &out, &err) != 0 || out.len != want) return 5;

    double t0 = now();
    for (int i = 0; i < iters; i++) {
        if (run_capture(spawn_argv, &out, &err) != 0 || out.len != 0 || err.len != 0) return 2;
    }
    double t1 = now();
    printf("SPAWN %d %.6f\n", iters, t1 - t0);

    t0 = now();
    for (int i = 0; i < iters; i++) {
        if (run_capture(echo_argv, &out, &err) != 0 || out.len != 6 ||
            memcmp(out.data, "hello\n", 6) != 0 || err.len != 0) return 3;
    }
    t1 = now();
    printf("ECHO %d %.6f\n", iters, t1 - t0);

    t0 = now();
    for (int i = 0; i < citers; i++) {
        if (run_capture(cat_argv, &out, &err) != 0 || out.len != want || err.len != 0) return 4;
    }
    t1 = now();
    printf("CAT %d %zu %.6f\n", citers, want, t1 - t0);

    free(out.data);
    free(err.data);
    return 0;
}
