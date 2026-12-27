/*
 * bloomx/proc.h — run a child process once and collect its output.
 *
 * Design (see LANGUAGE.md "proc.*"):
 *  - POSIX/Linux only (#ifdef __linux__); other platforms get a clean
 *    "not supported" error.
 *  - The program and its arguments are always separate strings.  There is no
 *    shell: proc.c calls posix_spawnp directly, so pipes, globs, variables
 *    and quotes in the arguments are ordinary characters handed to the
 *    program.  Shell behaviour is available only by running a shell
 *    explicitly — proc.run("sh", ["-c", "..."]) — and there is deliberately
 *    no convenience wrapper for that.
 *  - "Run and wait" only.  The child's stdin is /dev/null, stdout and stderr
 *    are captured into memory while the child runs (both pipes are drained
 *    together, so neither can fill up and deadlock), and the result is built
 *    only after the child has exited and been reaped.  No OS handle of any
 *    kind is handed to BloomX code.
 *  - Every failure returns 0 with a message in err and the VM turns that into
 *    a catchable runtime error (a timeout or a stop-flag hit returns -1 / -2,
 *    see bx_proc_run).  A non-zero exit status is NOT a failure — it is
 *    reported in *out_exit.  A child killed by signal N is reported as
 *    exit_code 128 + N.  The only longjmp is the D4 cleanup guard inside
 *    bx_proc_run (memory-limit abort while capturing).
 *  - Captured output is capped at BX_PROC_MAX_OUTPUT bytes per stream; a
 *    child that exceeds it is killed and the call fails with a clean error
 *    instead of growing memory without bound.
 *  - Output is copied byte for byte (NUL bytes included); the returned
 *    buffers are malloc'd, NUL-terminated and have an explicit length.
 */

#ifndef BX_PROC_H
#define BX_PROC_H

#include <stddef.h>
#include <stdint.h>

#define BX_PROC_MAX_OUTPUT (64u * 1024u * 1024u) /* bytes per stream (stdout / stderr) */
#define BX_PROC_MAX_ARGS   65536                  /* arguments per call (not counting program) */

/* Run `prog` with `argc` arguments `argv[0..argc-1]` (the program itself is
   not part of argv), wait for it to exit, and collect stdout, stderr and the
   exit code.

   On success returns 1 and stores pointers into two malloc'd, NUL-terminated
   buffers in *out_stdout / *out_stderr with their byte lengths in
   *out_stdout_len / *out_stderr_len and the exit code in *out_exit.  Each
   buffer has `out_prefix` bytes reserved immediately before the returned
   pointer (allocation base = returned pointer - out_prefix), so the caller
   can wrap the captured bytes in its own string header and take ownership
   without copying — or free(buf - out_prefix) to discard it.  An empty
   stream still returns a valid allocation holding just a NUL.

   On failure returns 0 with a message in err; the out parameters are set to
   NULL / 0 and nothing needs to be freed.  A non-zero exit status is NOT a
   failure.  prog and argv[] must be NUL-terminated C strings (the VM rejects
   BloomX strings containing NUL bytes before calling).

   D2 — bounded wait.  `timeout_ms` (0 = wait as long as the child runs) caps
   the whole call: when it elapses the child's process group is killed and
   reaped, the pipes are closed, the buffers freed and the call returns -1
   with a "timed out" message in err.  `stop_flag` (NULL = none) is the
   entered instance's limit stop byte: if the byte becomes non-zero while
   waiting (the time limit fired), the child's process group is killed and
   reaped the same way and the call returns -2 with a "stopped" message in
   err (the VM raises E901 for it).  The wait after both pipes reached EOF is
   bounded the same way: the child is polled with waitpid(WNOHANG) so a
   child that closed stdout/stderr and keeps running cannot block past the
   timeout or the stop flag.  Without a timeout, a stop flag, or a limit the
   call waits for the child as before.

   The child is started as the leader of its own process group, and the
   capture-limit / abort paths kill that whole group (not only the direct
   child).  If a memory-limit abort is raised while bx_proc_run is growing its
   capture buffers (bx_realloc / bx_malloc), bx_proc_run cleans up first —
   kills and reaps the group, closes its pipe ends, frees its buffers — and
   then re-raises the same error; the out parameters stay NULL / 0 as on any
   failure (D4). */
int bx_proc_run(const char *prog, const char *const *argv, int argc,
                size_t out_prefix,
                char **out_stdout, size_t *out_stdout_len,
                char **out_stderr, size_t *out_stderr_len,
                int *out_exit, char *err, size_t err_cap,
                uint64_t timeout_ms, const volatile unsigned char *stop_flag);

#endif /* BX_PROC_H */
