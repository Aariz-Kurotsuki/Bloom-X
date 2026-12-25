/*
 * bloomx/proc.c — run a child process once and collect its output.
 *
 * See proc.h for the contract.  In short: posix_spawnp with no shell, stdin
 * from /dev/null, stdout and stderr drained together through poll() so a
 * child writing a lot to either stream can never deadlock, waitpid() before
 * returning, and plain malloc'd result buffers that the VM adopts as BloomX
 * strings without copying (see out_prefix in proc.h).  No global state, no
 * handles, no longjmp.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "proc.h"
#include "error.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void proc_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

/* Format a program name for an error message: printable ASCII is kept,
   anything else (control bytes, newlines, 0x7f, non-ASCII) is shown as \xNN
   so a hostile or binary name cannot break up or spoof a log line. */
static const char *fmt_prog(const char *prog, char *buf, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; prog[i] && o + 5 < cap; i++) {
        unsigned char c = (unsigned char)prog[i];
        if (c >= 0x20 && c < 0x7f) buf[o++] = (char)c;
        else o += (size_t)snprintf(buf + o, cap - o, "\\x%02x", c);
    }
    if (o + 4 < cap && o == 0) { /* empty renders as '' (should not happen) */ }
    buf[o] = '\0';
    return buf;
}

#ifndef __linux__

/* Non-Linux builds: subprocesses are not supported. */
int bx_proc_run(const char *prog, const char *const *argv, int argc,
                size_t out_prefix,
                char **out_stdout, size_t *out_stdout_len,
                char **out_stderr, size_t *out_stderr_len,
                int *out_exit, char *err, size_t err_cap) {
    (void)prog; (void)argv; (void)argc; (void)out_prefix;
    (void)out_stdout; (void)out_stdout_len;
    (void)out_stderr; (void)out_stderr_len;
    (void)out_exit;
    proc_err(err, err_cap,
             "subprocesses are not supported on this platform (Linux/POSIX only)");
    return 0;
}

#else /* __linux__ */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* ── growable capture buffer ─────────────────────────────────────────────── */

/* `prefix` bytes are reserved right before the data (base[0..prefix-1]) so
   the caller can place its own string header there and adopt the buffer
   without copying.  The data always stays NUL-terminated at base[prefix+len]. */
typedef struct { char *base; size_t len, cap, prefix; } OutBuf;

/* Append n bytes.  Returns 1 on success, 0 when the result would exceed
   `max` bytes, -1 when out of memory. */
static int buf_append(OutBuf *b, const char *p, size_t n, size_t max) {
    if (n > max - b->len) return 0;
    size_t need = b->len + n;
    if (need + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 8192;
        while (nc < need + 1) {
            if (nc > max / 2) { nc = max + 1; break; }
            nc *= 2;
        }
        if (nc > max + 1) nc = max + 1;
        /* A single realloc on the whole allocation: for large captures the
           block is mmap'd, so growth is an mremap (no copy, no second
           allocation, and the pages are faulted in once — as the child's
           output is written into them). */
        /* bx_ block: the finished capture is adopted as a BloomX string
           (val_str_adopt) and released later by bx_str_release -> bx_free. */
        char *nb = (char *)bx_realloc(b->base, b->prefix + nc);
        if (!nb) return -1;
        b->base = nb;
        b->cap = nc;
    }
    memcpy(b->base + b->prefix + b->len, p, n);
    b->len = need;
    b->base[b->prefix + need] = '\0';
    return 1;
}

/* Give an empty capture a valid (prefix + NUL) allocation too, so the caller
   always receives a buffer it can adopt or free the same way. */
static int buf_finalize(OutBuf *b) {
    if (b->base) return 1;
    char *nb = (char *)bx_malloc(b->prefix + 1);
    if (!nb) return 0;
    nb[b->prefix] = '\0';
    b->base = nb;
    b->len = 0;
    b->cap = 1;
    return 1;
}

/* pipe with close-on-exec on both ends (pipe2: one syscall, no fcntl race);
   exec closes them in the child, so the parent's ends (and the child's own
   copies) never leak into the new program. */
static int make_pipe(int fds[2]) {
    if (pipe2(fds, O_CLOEXEC) != 0) return -1;
    return 0;
}

/* waitpid() that survives EINTR; returns 1 on success */
static int reap_child(pid_t pid, int *status) {
    for (;;) {
        pid_t w = waitpid(pid, status, 0);
        if (w == pid) return 1;
        if (w < 0 && errno == EINTR) continue;
        return 0;
    }
}

int bx_proc_run(const char *prog, const char *const *argv, int argc,
                size_t out_prefix,
                char **out_stdout, size_t *out_stdout_len,
                char **out_stderr, size_t *out_stderr_len,
                int *out_exit, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (out_stdout) *out_stdout = NULL;
    if (out_stdout_len) *out_stdout_len = 0;
    if (out_stderr) *out_stderr = NULL;
    if (out_stderr_len) *out_stderr_len = 0;
    if (out_exit) *out_exit = -1;

    if (!prog || !prog[0]) {
        proc_err(err, err_cap, "proc.run(): program name is empty");
        return 0;
    }
    char pbuf[128];
    const char *disp = fmt_prog(prog, pbuf, sizeof(pbuf));
    if (argc < 0) {
        proc_err(err, err_cap, "proc.run(): invalid argument count");
        return 0;
    }
    if (argc > BX_PROC_MAX_ARGS) {
        proc_err(err, err_cap, "proc.run(): too many arguments (%d, limit %d)",
                 argc, BX_PROC_MAX_ARGS);
        return 0;
    }

    char **av = (char **)malloc(((size_t)argc + 2) * sizeof(char *));
    if (!av) {
        proc_err(err, err_cap, "proc.run(): out of memory");
        return 0;
    }
    av[0] = (char *)prog;
    for (int i = 0; i < argc; i++)
        av[i + 1] = (char *)((argv && argv[i]) ? argv[i] : "");
    av[argc + 1] = NULL;

    int outp[2] = { -1, -1 };
    int errp[2] = { -1, -1 };
    pid_t pid = -1;
    OutBuf ob = { NULL, 0, 0, out_prefix }, eb = { NULL, 0, 0, out_prefix };
    int ok = 0;

    if (make_pipe(outp) != 0 || make_pipe(errp) != 0) {
        proc_err(err, err_cap, "proc.run(): cannot create pipe: %s", strerror(errno));
        goto done;
    }

    /* Start the child with posix_spawn / posix_spawnp: it uses
       clone(CLONE_VM|CLONE_VFORK) instead of a full fork (no page-table
       copy) and returns the exec errno directly on failure — no error pipe
       and no round trip through the parent is needed.  posix_spawnp searches
       PATH like execvp; a name containing '/' cannot be a PATH search, so it
       goes through posix_spawn directly (skips the PATH scan).

       The child gets stdin from /dev/null, stdout/stderr on the capture
       pipes, an empty signal mask, SIGPIPE/SIGXFZ/SIGXFSZ restored to their
       defaults (exec resets handlers but keeps *ignored* signals ignored),
       and — where the C library supports it — every descriptor above 2 is
       closed before exec, so nothing the interpreter holds (an open
       io.append_file handle, a cache file, a library's fd) can leak into the
       program. */
    {
        posix_spawn_file_actions_t fa;
        posix_spawnattr_t attr;
        int have_fa = 0, have_attr = 0;
        sigset_t empty_mask, defs;
        int se = posix_spawn_file_actions_init(&fa);
        have_fa = (se == 0);
        if (se == 0) {
            se = posix_spawnattr_init(&attr);
            have_attr = (se == 0);
        }
        if (se == 0) {
            sigemptyset(&empty_mask);
            sigemptyset(&defs);
            sigaddset(&defs, SIGPIPE);
#ifdef SIGXFZ
            sigaddset(&defs, SIGXFZ);
#endif
#ifdef SIGXFSZ
            sigaddset(&defs, SIGXFSZ);
#endif
            se = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                                  POSIX_SPAWN_SETSIGDEF);
            if (se == 0) se = posix_spawnattr_setsigmask(&attr, &empty_mask);
            if (se == 0) se = posix_spawnattr_setsigdefault(&attr, &defs);
        }
        if (se == 0)
            se = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null",
                                                  O_RDONLY, 0);
        if (se == 0)
            se = posix_spawn_file_actions_adddup2(&fa, outp[1], STDOUT_FILENO);
        if (se == 0)
            se = posix_spawn_file_actions_adddup2(&fa, errp[1], STDERR_FILENO);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 34)
        /* Close every fd >= 3 in the child (after the dup2s above). */
        if (se == 0)
            se = posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
        if (se == 0) {
            if (strchr(prog, '/'))
                se = posix_spawn(&pid, prog, &fa, &attr, av, environ);
            else
                se = posix_spawnp(&pid, prog, &fa, &attr, av, environ);
        }
        if (have_attr) posix_spawnattr_destroy(&attr);
        if (have_fa) posix_spawn_file_actions_destroy(&fa);
        if (se != 0) {
            pid = -1;
            proc_err(err, err_cap, "proc.run(): cannot run '%s': %s",
                     disp, strerror(se));
            goto done;
        }
    }

    /* ── parent ── */
    close(outp[1]);
    outp[1] = -1;
    close(errp[1]);
    errp[1] = -1;

    /* Drain stdout and stderr together until both reach EOF. */
    {
        int ofd = outp[0], efd = errp[0];
        outp[0] = -1;
        errp[0] = -1;
        int failure = 0;            /* 1 = limit, 2 = OOM, 3 = read error */
        int read_errno = 0;
        const char *which = "";
        char chunk[65536];

        /* Leave the loop as soon as a failure is recorded: the failure
           handling below kills and reaps the child.  (Without the !failure
           test an unbounded writer, e.g. `yes`, would be drained forever.) */
        while (!failure && (ofd >= 0 || efd >= 0)) {
            struct pollfd pfd[2];
            int oi = -1, ei = -1, nf = 0;
            if (ofd >= 0) {
                oi = nf;
                pfd[nf].fd = ofd; pfd[nf].events = POLLIN; pfd[nf].revents = 0;
                nf++;
            }
            if (efd >= 0) {
                ei = nf;
                pfd[nf].fd = efd; pfd[nf].events = POLLIN; pfd[nf].revents = 0;
                nf++;
            }
            int pr = poll(pfd, (nfds_t)nf, -1);
            if (pr < 0) {
                if (errno == EINTR) continue;
                failure = 3; read_errno = errno; which = "output";
                break;
            }
            for (int k = 0; k < 2; k++) {
                int idx = (k == 0) ? oi : ei;
                if (idx < 0) continue;
                if (!(pfd[idx].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                int *fdp = (k == 0) ? &ofd : &efd;
                OutBuf *b = (k == 0) ? &ob : &eb;
                const char *name = (k == 0) ? "stdout" : "stderr";
                ssize_t r;
                do { r = read(*fdp, chunk, sizeof chunk); } while (r < 0 && errno == EINTR);
                if (r > 0) {
                    int a = buf_append(b, chunk, (size_t)r, BX_PROC_MAX_OUTPUT);
                    if (a != 1) { failure = (a == 0) ? 1 : 2; which = name; break; }
                } else if (r == 0) {
                    close(*fdp);
                    *fdp = -1;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    failure = 3; read_errno = errno; which = name; break;
                }
            }
        }
        if (ofd >= 0) close(ofd);
        if (efd >= 0) close(efd);

        if (failure) {
            kill(pid, SIGKILL);
            int st;
            reap_child(pid, &st);
            pid = -1;
            if (failure == 1)
                proc_err(err, err_cap,
                         "proc.run(): %s of '%s' exceeded the %u MiB capture limit",
                         which, disp, (unsigned)(BX_PROC_MAX_OUTPUT / (1024u * 1024u)));
            else if (failure == 2)
                proc_err(err, err_cap,
                         "proc.run(): out of memory capturing %s of '%s'", which, disp);
            else
                proc_err(err, err_cap, "proc.run(): cannot read %s of '%s': %s",
                         which, disp, strerror(read_errno));
            goto done;
        }
    }

    {
        int status = 0;
        if (!reap_child(pid, &status)) {
            proc_err(err, err_cap, "proc.run(): wait for '%s' failed: %s",
                     disp, strerror(errno));
            pid = -1;
            goto done;
        }
        pid = -1;
        int code = 1;
        if (WIFEXITED(status))        code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);

        /* Always hand back valid NUL-terminated buffers (prefix + data). */
        if (!buf_finalize(&ob) || !buf_finalize(&eb)) {
            proc_err(err, err_cap, "proc.run(): out of memory");
            goto done;
        }
        if (out_stdout) *out_stdout = ob.base + ob.prefix;
        if (out_stdout_len) *out_stdout_len = ob.len;
        if (out_stderr) *out_stderr = eb.base + eb.prefix;
        if (out_stderr_len) *out_stderr_len = eb.len;
        if (out_exit) *out_exit = code;
        ob.base = NULL;             /* ownership passed to the caller */
        eb.base = NULL;
        ok = 1;
    }

done:
    if (pid > 0) {
        /* A child that was never reaped (error path): never leave a zombie. */
        int st;
        reap_child(pid, &st);
        pid = -1;
    }
    if (outp[0] >= 0) close(outp[0]);
    if (outp[1] >= 0) close(outp[1]);
    if (errp[0] >= 0) close(errp[0]);
    if (errp[1] >= 0) close(errp[1]);
    bx_free(ob.base);
    bx_free(eb.base);
    free(av);
    return ok;
}

#endif /* __linux__ */
