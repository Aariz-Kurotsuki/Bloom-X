/*
 * bloomx/proc.c — run a child process once and collect its output.
 *
 * See proc.h for the contract.  In short: posix_spawnp with no shell, stdin
 * from /dev/null, stdout and stderr drained together through poll() so a
 * child writing a lot to either stream can never deadlock, waitpid() before
 * returning, and plain malloc'd result buffers that the VM adopts as BloomX
 * strings without copying (see out_prefix in proc.h).  No global state, no
 * handles.  The only longjmp is the D4 ErrorGuard inside bx_proc_run: a
 * memory-limit abort raised while growing the capture buffers kills and reaps
 * the child's process group, closes the pipes and frees the buffers before
 * the error is re-raised.  The child is its own process-group leader.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "proc.h"
#include "error.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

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
                int *out_exit, char *err, size_t err_cap,
                uint64_t timeout_ms, const volatile unsigned char *stop_flag) {
    (void)prog; (void)argv; (void)argc; (void)out_prefix;
    (void)out_stdout; (void)out_stdout_len;
    (void)out_stderr; (void)out_stderr_len;
    (void)out_exit; (void)timeout_ms; (void)stop_flag;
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

/* Everything one running child owns, in one heap block: the abort handler
   (ErrorGuard longjmp from a memory-limit miss in buf_append / buf_finalize)
   and the normal exit path both release it through proc_run_release().  The
   block is plain calloc (not bx_malloc), so creating or freeing it can never
   raise a memory-limit error itself. */
typedef struct ProcRun {
    char  **av;
    int     outp[2];
    int     errp[2];
    pid_t   pid;            /* child pid while it belongs to us; -1 = none */
    OutBuf  ob, eb;
} ProcRun;

/* Release everything a ProcRun still owns.  With kill_child != 0 the child's
   process group is killed first (the child is its own group leader, see
   POSIX_SPAWN_SETPGROUP below), so grandchildren in the group go too.  Safe
   to call more than once and from an abort handler: it only uses
   kill/waitpid/close/free and never allocates or raises.  Does not free the
   ProcRun itself. */
static void proc_run_release(ProcRun *r, int kill_child) {
    if (r->pid > 0) {
        if (kill_child) {
            kill(-r->pid, SIGKILL);
            kill(r->pid, SIGKILL);
        }
        int st;
        reap_child(r->pid, &st);
        r->pid = -1;
    }
    if (r->outp[0] >= 0) close(r->outp[0]);
    if (r->outp[1] >= 0) close(r->outp[1]);
    if (r->errp[0] >= 0) close(r->errp[0]);
    if (r->errp[1] >= 0) close(r->errp[1]);
    r->outp[0] = r->outp[1] = r->errp[0] = r->errp[1] = -1;
    bx_free(r->ob.base);            /* bx_free(NULL) is a no-op */
    bx_free(r->eb.base);
    r->ob.base = r->eb.base = NULL;
    free(r->av);
    r->av = NULL;
}

/* CLOCK_MONOTONIC in ns (the clock the limit deadline uses). */
static uint64_t proc_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* 1 when the limit stop byte is set (the time limit fired). */
static int proc_stopped(const volatile unsigned char *stop_flag) {
    return stop_flag && __atomic_load_n(stop_flag, __ATOMIC_ACQUIRE);
}

int bx_proc_run(const char *prog, const char *const *argv, int argc,
                size_t out_prefix,
                char **out_stdout, size_t *out_stdout_len,
                char **out_stderr, size_t *out_stderr_len,
                int *out_exit, char *err, size_t err_cap,
                uint64_t timeout_ms, const volatile unsigned char *stop_flag) {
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

    /* D4: all the resources that need cleaning up on a longjmp live in this
       plain-calloc block, so the guard handler below does not depend on any
       stack local modified after setjmp (the D8 lesson). */
    ProcRun *volatile rp = (ProcRun *)calloc(1, sizeof(ProcRun));
    if (!rp) {
        proc_err(err, err_cap, "proc.run(): out of memory");
        return 0;
    }
    ProcRun *r = rp;
    r->outp[0] = r->outp[1] = r->errp[0] = r->errp[1] = -1;
    r->pid = -1;
    r->ob.prefix = out_prefix;
    r->eb.prefix = out_prefix;
    r->av = (char **)malloc(((size_t)argc + 2) * sizeof(char *));
    if (!r->av) {
        proc_err(err, err_cap, "proc.run(): out of memory");
        proc_run_release(r, 0);
        free(r);
        return 0;
    }
    r->av[0] = (char *)prog;
    for (int i = 0; i < argc; i++)
        r->av[i + 1] = (char *)((argv && argv[i]) ? argv[i] : "");
    r->av[argc + 1] = NULL;

    int ok = 0;

    /* D4: buf_append() / buf_finalize() grow and allocate the capture buffers
       with bx_realloc / bx_malloc, which raise the uncatchable memory-limit
       error (E901) when the instance's budget is hit.  Without this guard the
       longjmp would leave the child running (orphan), the pipes open and the
       OutBuf leaked.  Clean up fully, then re-raise the same error to
       OP_PROC_RUN's guard (which frees argv/operands and rethrows). */
    ErrorGuard cg;
    error_guard_push(&cg);
    if (setjmp(cg.jmp) != 0) {
        ProcRun *rr = rp;
        proc_run_release(rr, 1);
        free(rr);
        error_guard_pop(&cg);
        error_rethrow();
    }
    r = rp;

    if (make_pipe(r->outp) != 0 || make_pipe(r->errp) != 0) {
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
       program.  It is also made the leader of its own process group
       (POSIX_SPAWN_SETPGROUP, pgroup 0), so a kill can reach the whole
       group: the capture-limit / abort / timeout paths kill the group, not
       just the direct child. */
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
                                                  POSIX_SPAWN_SETSIGDEF |
                                                  POSIX_SPAWN_SETPGROUP);
            if (se == 0) se = posix_spawnattr_setsigmask(&attr, &empty_mask);
            if (se == 0) se = posix_spawnattr_setsigdefault(&attr, &defs);
            if (se == 0) se = posix_spawnattr_setpgroup(&attr, 0);
        }
        if (se == 0)
            se = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null",
                                                  O_RDONLY, 0);
        if (se == 0)
            se = posix_spawn_file_actions_adddup2(&fa, r->outp[1], STDOUT_FILENO);
        if (se == 0)
            se = posix_spawn_file_actions_adddup2(&fa, r->errp[1], STDERR_FILENO);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 34)
        /* Close every fd >= 3 in the child (after the dup2s above). */
        if (se == 0)
            se = posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
        if (se == 0) {
            if (strchr(prog, '/'))
                se = posix_spawn(&r->pid, prog, &fa, &attr, r->av, environ);
            else
                se = posix_spawnp(&r->pid, prog, &fa, &attr, r->av, environ);
        }
        if (have_attr) posix_spawnattr_destroy(&attr);
        if (have_fa) posix_spawn_file_actions_destroy(&fa);
        if (se != 0) {
            r->pid = -1;
            proc_err(err, err_cap, "proc.run(): cannot run '%s': %s",
                     disp, strerror(se));
            goto done;
        }
    }

    /* ── parent ── */
    close(r->outp[1]);
    r->outp[1] = -1;
    close(r->errp[1]);
    r->errp[1] = -1;

    /* D2: the call is bounded when a timeout is given or a stop byte is
       watched.  `why`: 0 = child finished normally, 1 = capture limit,
       2 = out of memory, 3 = read error, 4 = timeout elapsed, 5 = stop byte
       set (script time limit fired). */
    uint64_t t0 = proc_mono_ns();
    int why = 0;
    int read_errno = 0;
    const char *which = "";
    int status = 0;

    /* Drain stdout and stderr together until both reach EOF.  The read ends
       stay in r->outp[0] / r->errp[0] the whole time (cleared to -1 when
       closed), so an abort inside the loop still finds them in
       proc_run_release() and closes them — no fd leak.  poll() waits in
       short slices when the call is bounded, so the stop byte and the
       timeout are checked while the child is still producing output. */
    {
        char chunk[65536];
        for (;;) {
            if (r->outp[0] < 0 && r->errp[0] < 0) break;
            if (why) break;
            int slice = -1;
            if (timeout_ms || stop_flag) {
                uint64_t el = (proc_mono_ns() - t0) / 1000000ULL;
                if (timeout_ms && el >= timeout_ms) { why = 4; break; }
                slice = 50;
                if (timeout_ms && timeout_ms - el < (uint64_t)slice)
                    slice = (int)(timeout_ms - el);
                if (slice < 1) slice = 1;
            }
            struct pollfd pfd[2];
            int oi = -1, ei = -1, nf = 0;
            if (r->outp[0] >= 0) {
                oi = nf;
                pfd[nf].fd = r->outp[0]; pfd[nf].events = POLLIN; pfd[nf].revents = 0;
                nf++;
            }
            if (r->errp[0] >= 0) {
                ei = nf;
                pfd[nf].fd = r->errp[0]; pfd[nf].events = POLLIN; pfd[nf].revents = 0;
                nf++;
            }
            int pr = poll(pfd, (nfds_t)nf, slice);
            if (pr < 0) {
                if (errno == EINTR) continue;
                why = 3; read_errno = errno; which = "output";
                break;
            }
            if (pr == 0) {
                /* slice elapsed with no data: check the stop byte */
                if (proc_stopped(stop_flag)) { why = 5; break; }
                continue;
            }
            for (int k = 0; k < 2; k++) {
                int idx = (k == 0) ? oi : ei;
                if (idx < 0) continue;
                if (!(pfd[idx].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                int *fdp = (k == 0) ? &r->outp[0] : &r->errp[0];
                OutBuf *b = (k == 0) ? &r->ob : &r->eb;
                const char *name = (k == 0) ? "stdout" : "stderr";
                ssize_t rr;
                do { rr = read(*fdp, chunk, sizeof chunk); } while (rr < 0 && errno == EINTR);
                if (rr > 0) {
                    int a = buf_append(b, chunk, (size_t)rr, BX_PROC_MAX_OUTPUT);
                    if (a != 1) { why = (a == 0) ? 1 : 2; which = name; break; }
                } else if (rr == 0) {
                    close(*fdp);
                    *fdp = -1;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    why = 3; read_errno = errno; which = name; break;
                }
                if (proc_stopped(stop_flag)) { why = 5; break; }
            }
        }
    }

    /* Both pipes reached EOF (normal case): wait for the child with
       WNOHANG so a child that closed stdout/stderr and keeps running is
       still bounded by the timeout and the stop byte. */
    if (!why) {
        for (;;) {
            pid_t w = waitpid(r->pid, &status, WNOHANG);
            if (w == r->pid) { r->pid = -1; break; }
            if (w < 0 && errno == EINTR) continue;
            if (w < 0) {
                proc_err(err, err_cap, "proc.run(): wait for '%s' failed: %s",
                         disp, strerror(errno));
                r->pid = -1;
                goto done;
            }
            if (proc_stopped(stop_flag)) { why = 5; break; }
            if (timeout_ms &&
                (proc_mono_ns() - t0) / 1000000ULL >= timeout_ms) { why = 4; break; }
            if (!timeout_ms && !stop_flag) {
                /* Unbounded call (CLI): block as before. */
                int st2 = 0;
                if (!reap_child(r->pid, &st2)) {
                    proc_err(err, err_cap, "proc.run(): wait for '%s' failed: %s",
                             disp, strerror(errno));
                    r->pid = -1;
                    goto done;
                }
                status = st2;
                r->pid = -1;
                break;
            }
            poll(NULL, 0, 5);
        }
    }

    if (why) {
        if (r->pid > 0) {
            kill(-r->pid, SIGKILL);
            kill(r->pid, SIGKILL);
            int st2;
            reap_child(r->pid, &st2);
            r->pid = -1;
        }
        if (r->outp[0] >= 0) { close(r->outp[0]); r->outp[0] = -1; }
        if (r->errp[0] >= 0) { close(r->errp[0]); r->errp[0] = -1; }
        if (why == 1)
            proc_err(err, err_cap,
                     "proc.run(): %s of '%s' exceeded the %u MiB capture limit",
                     which, disp, (unsigned)(BX_PROC_MAX_OUTPUT / (1024u * 1024u)));
        else if (why == 2)
            proc_err(err, err_cap,
                     "proc.run(): out of memory capturing %s of '%s'", which, disp);
        else if (why == 3)
            proc_err(err, err_cap, "proc.run(): cannot read %s of '%s': %s",
                     which, disp, strerror(read_errno));
        else if (why == 4) {
            proc_err(err, err_cap, "proc.run(): '%s' timed out after %llu ms",
                     disp, (unsigned long long)timeout_ms);
            ok = -1;
            goto done;
        } else {
            proc_err(err, err_cap,
                     "proc.run(): stopped ('%s' was killed: execution time limit exceeded)",
                     disp);
            ok = -2;
            goto done;
        }
        goto done;
    }

    {
        int code = 1;
        if (WIFEXITED(status))        code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);

        /* Always hand back valid NUL-terminated buffers (prefix + data). */
        if (!buf_finalize(&r->ob) || !buf_finalize(&r->eb)) {
            proc_err(err, err_cap, "proc.run(): out of memory");
            goto done;
        }
        if (out_stdout) *out_stdout = r->ob.base + r->ob.prefix;
        if (out_stdout_len) *out_stdout_len = r->ob.len;
        if (out_stderr) *out_stderr = r->eb.base + r->eb.prefix;
        if (out_stderr_len) *out_stderr_len = r->eb.len;
        if (out_exit) *out_exit = code;
        r->ob.base = NULL;          /* ownership passed to the caller */
        r->eb.base = NULL;
        ok = 1;
    }
done:
    error_guard_pop(&cg);
    proc_run_release(r, 0);
    free(r);
    return ok;
}

#endif /* __linux__ */
