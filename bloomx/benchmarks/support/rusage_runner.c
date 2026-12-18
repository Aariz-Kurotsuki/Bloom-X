/* rusage_runner.c — tiny launcher used by benchmarks/run.py.
 *
 * Runs a command and reports its peak RSS, CPU time and exit code on stderr:
 *     RUSAGE <maxrss_kb> <cpu_us> <exit_code>
 * Keeping the parent tiny (a ~1.5 MB C program instead of the Python harness)
 * makes ru_maxrss from wait4() reflect the child's own memory use rather than
 * the harness's.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <signal.h>

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: rusage_runner TIMEOUT_SEC COMMAND [ARGS...]\n");
        return 2;
    }
    double timeout = atof(argv[1]);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 2; }
    if (pid == 0) {
        execvp(argv[2], argv + 2);
        fprintf(stderr, "exec failed: %s\n", argv[2]);
        _exit(127);
    }
    int status = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof ru);
    long waited_us = 0;
    int done = 0;
    while (!done) {
        pid_t r = wait4(pid, &status, WNOHANG, &ru);
        if (r == pid) { done = 1; break; }
        if (r < 0) break;
        usleep(1000);
        waited_us += 1000;
        if (timeout > 0 && waited_us > (long)(timeout * 1e6)) {
            kill(pid, SIGKILL);
            wait4(pid, &status, 0, &ru);
            fprintf(stderr, "TIMEOUT\n");
            return 124;
        }
    }
    long cpu_us = ru.ru_utime.tv_sec * 1000000L + ru.ru_utime.tv_usec
                + ru.ru_stime.tv_sec * 1000000L + ru.ru_stime.tv_usec;
    int code;
    if (WIFEXITED(status)) code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
    else code = 1;
    fprintf(stderr, "RUSAGE %ld %ld %d\n", ru.ru_maxrss, cpu_us, code);
    return code;
}
