/*
 * bloomx/error.c
 * Rust-style error reporting with source snippets and caret indicators.
 */

#include "error.h"
#include "lexer.h"
#include "vm.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>

jmp_buf g_bx_err_jmp;
jmp_buf *g_bx_try_jmps = NULL;
int      g_bx_try_depth = -1;
int      g_bx_error_print_suppress = 0;
char     g_bx_last_error[512] = {0};
int      g_bx_last_error_line = 0;
int      g_bx_last_error_col  = 0;
char     g_bx_last_error_code[16] = {0};
int     g_bx_had_error = 0;
Lexer  *g_last_lexer   = NULL;

static ErrorGuard *g_err_guard_top = NULL;

void error_guard_push(ErrorGuard *g) {
    if (!g) return;
    g->prev = g_err_guard_top;
    g_err_guard_top = g;
}

void error_guard_pop(ErrorGuard *g) {
    if (!g) return;
    if (g_err_guard_top == g) {
        g_err_guard_top = (g->prev == g) ? NULL : g->prev;
        return;
    }
    for (ErrorGuard **pp = &g_err_guard_top; *pp; pp = &(*pp)->prev) {
        if (*pp == g) {
            *pp = (g->prev == g) ? NULL : g->prev;
            return;
        }
    }
}

/* ─── Checked allocation helpers ──────────────────────────────────────────── */

static BX_NORETURN void bx_alloc_fail(size_t n, const char *what) {
    if (n > (size_t)BX_MAX_ALLOC_BYTES) {
        error_runtime(NULL, 0, 0,
            "memory request too large in %s(): %zu bytes (limit is %u MB)",
            what, n, BX_MAX_ALLOC_BYTES / (1024u * 1024u));
    }
    error_runtime(NULL, 0, 0,
        "out of memory in %s(): could not allocate %zu bytes", what, n);
}

void *bx_malloc(size_t n) {
    if (n > (size_t)BX_MAX_ALLOC_BYTES) bx_alloc_fail(n, "malloc");
    void *p = malloc(n ? n : 1);
    if (!p) bx_alloc_fail(n, "malloc");
    return p;
}

void *bx_calloc(size_t n, size_t size) {
    if (n != 0 && size > (size_t)BX_MAX_ALLOC_BYTES / n)
        bx_alloc_fail((size_t)BX_MAX_ALLOC_BYTES + 1u, "calloc");
    size_t total = n * size;
    if (total > (size_t)BX_MAX_ALLOC_BYTES) bx_alloc_fail(total, "calloc");
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p) bx_alloc_fail(total, "calloc");
    return p;
}

void *bx_realloc(void *ptr, size_t n) {
    if (n > (size_t)BX_MAX_ALLOC_BYTES) bx_alloc_fail(n, "realloc");
    void *p = realloc(ptr, n ? n : 1);
    if (!p) bx_alloc_fail(n, "realloc");
    return p;
}

char *bx_strdup(const char *s) {
    size_t len = strlen(s);
    char *p = (char *)bx_malloc(len + 1);
    memcpy(p, s, len + 1);
    return p;
}

static BX_NORETURN void error_dispatch(void) {
    if (g_err_guard_top)
        longjmp(g_err_guard_top->jmp, 1);
    if (g_bx_try_depth >= 0 && g_bx_try_jmps)
        longjmp(g_bx_try_jmps[g_bx_try_depth], 1);
    longjmp(g_bx_err_jmp, 1);
}

void error_rethrow(void) {
    error_dispatch();
}

/* ANSI colour codes */
#define RED    "\033[1;31m"
#define YELLOW "\033[1;33m"
#define BOLD   "\033[1m"
#define DIM    "\033[2m"
#define RESET  "\033[0m"

static void print_source_line(VM *vm, int line, int col) {
    /* Try VM source lines first (for runtime errors) */
    if (vm && vm->source_lines && line >= 1 && line <= vm->source_line_count) {
        const char *src_line = vm->source_lines[line - 1];
        if (src_line) {
            fprintf(stderr, DIM " %4d | " RESET "%s\n", line, src_line);
            fprintf(stderr, DIM "      | " RESET );

            int pad = (col > 1) ? col - 1 : 0;
            for (int i = 0; i < pad; i++)
                fprintf(stderr, "%c", (src_line[i] == '\t') ? '\t' : ' ');
            fprintf(stderr, RED "^" RESET "\n");
            return;
        }
    }

    /* Fallback to lexer (for compile-time errors) */
    if (!g_last_lexer || line < 1) return;
    char *src_line = lexer_get_line(g_last_lexer, line);
    if (!src_line) return;

    fprintf(stderr, DIM " %4d | " RESET "%s\n", line, src_line);
    fprintf(stderr, DIM "      | " RESET );

    int pad = (col > 1) ? col - 1 : 0;
    for (int i = 0; i < pad; i++)
        fprintf(stderr, "%c", (src_line[i] == '\t') ? '\t' : ' ');
    fprintf(stderr, RED "^" RESET "\n");

    free(src_line);
}

static BX_NORETURN void do_error_msg(VM *vm, const char *stage, const char *code,
                         int line, int col,
                         const char *hint, const char *msg) {
    g_bx_had_error = 1;
    strncpy(g_bx_last_error, msg, sizeof(g_bx_last_error) - 1);
    g_bx_last_error[sizeof(g_bx_last_error) - 1] = '\0';
    g_bx_last_error_line = line;
    g_bx_last_error_col  = col;
    strncpy(g_bx_last_error_code, code, sizeof(g_bx_last_error_code) - 1);
    g_bx_last_error_code[sizeof(g_bx_last_error_code) - 1] = '\0';

    /* If inside a try frame, skip printing — the error will be caught and
       made available to the catch block as a value. */
    if (!g_bx_error_print_suppress && !(g_bx_try_depth >= 0 && g_bx_try_jmps)) {
        fprintf(stderr, RED BOLD "error[%s]" RESET BOLD " %s" RESET "\n", code, msg);
        fprintf(stderr, DIM "  --> " RESET "%s:%d:%d\n", stage, line, col > 0 ? col : 1);
        fprintf(stderr, DIM "      |\n" RESET);
        print_source_line(vm, line, col);
        fprintf(stderr, DIM "      |\n" RESET);
        if (hint)
            fprintf(stderr, YELLOW "      = hint: " RESET "%s\n", hint);
        fprintf(stderr, "\n");
    }
    error_dispatch();
}

static BX_NORETURN void do_error(VM *vm, const char *stage, const char *code,
                     int line, int col,
                     const char *hint,
                     const char *fmt, va_list ap) {
    char msg[512];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    do_error_msg(vm, stage, code, line, col, hint, msg);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void error_lexer(int line, int col, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    do_error(NULL, "lexer", "E001", line, col, NULL, fmt, ap);
    va_end(ap);
}

void error_parser(int line, int col, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    do_error(NULL, "parser", "E100", line, col, NULL, fmt, ap);
    va_end(ap);
}

void error_compile(int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    do_error_msg(NULL, "compiler", "E200", line, col, NULL, msg);
}

void error_compile_note(int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (g_bx_error_print_suppress || (g_bx_try_depth >= 0 && g_bx_try_jmps))
        return;
    fprintf(stderr, RED BOLD "error[E200]" RESET BOLD " %s" RESET "\n", msg);
    fprintf(stderr, DIM "  --> " RESET "compiler:%d:%d\n", line, col > 0 ? col : 1);
    fprintf(stderr, DIM "      |\n" RESET);
    print_source_line(NULL, line, col);
    fprintf(stderr, DIM "      |\n" RESET);
    fprintf(stderr, "\n");
}

void error_runtime(VM *vm, int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    const char *hint = NULL;
    if (strstr(msg, "undefined variable"))
        hint = "check spelling, or define the variable before this line";
    if (strstr(msg, "not a function"))
        hint = "only values defined with 'func' can be called";
    if (strstr(msg, "index out of range"))
        hint = "list indices start at 0 — check list.len() first";
    if (strstr(msg, "type"))
        hint = "use type(x) to inspect a value before operating on it";

    do_error_msg(vm, "runtime", "E300", line, col, hint, msg);
}
