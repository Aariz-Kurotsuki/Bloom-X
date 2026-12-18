/*
 * bloomx/error.h
 * Centralised error reporting for all BloomX subsystems.
 *
 * Usage
 * -----
 *   Before running any BloomX code, call:
 *       if (setjmp(g_bx_err_jmp) != 0) { ... handle error ... }
 *
 *   error_lexer / error_parser / error_runtime call longjmp so control
 *   returns to that setjmp site.  The REPL uses this to recover without
 *   exiting; the file runner uses it to exit(1) cleanly.
 */

#ifndef ERROR_H
#define ERROR_H

#include <setjmp.h>
#include <stddef.h>
#include "lexer.h"

/* ─── Checked allocation ─────────────────────────────────────────────────────
 * Single-request safety ceiling: no allocation may request more than this.
 * Any allocation failure or oversized request raises a normal BloomX runtime
 * error (catchable with try/catch) instead of calling exit(1).
 */
#define BX_MAX_ALLOC_BYTES (64u * 1024u * 1024u)
void *bx_malloc (size_t n);
void *bx_calloc (size_t n, size_t size);
void *bx_realloc(void *ptr, size_t n);
char *bx_strdup (const char *s);

/* Jump target set by main.c before each execution. */
extern jmp_buf g_bx_err_jmp;

/* Nested cleanup contexts.  The innermost pushed guard receives the next
   error; after freeing its resources it calls error_rethrow() to continue
   unwinding to the next guard / active try block / top-level target. */
typedef struct ErrorGuard {
    jmp_buf jmp;
    struct ErrorGuard *prev;
} ErrorGuard;
#if defined(__GNUC__) || defined(__clang__)
#define BX_NORETURN __attribute__((noreturn))
#else
#define BX_NORETURN
#endif
void error_guard_push(ErrorGuard *g);
void error_guard_pop (ErrorGuard *g);
BX_NORETURN void error_rethrow(void);
extern jmp_buf *g_bx_try_jmps;   /* active VM try frame stack (if any) */
extern int     g_bx_try_depth;   /* top try depth, -1 when none */
extern int     g_bx_error_print_suppress; /* >0 while a nested run has an outer try */
extern char    g_bx_last_error[512];
/* Location and code of the last reported error (for tooling such as the
   language server; the REPL/runtime paths only use g_bx_last_error). */
extern int     g_bx_last_error_line;
extern int     g_bx_last_error_col;
extern char    g_bx_last_error_code[16];

/* Forward declaration for VM */
#ifndef VM_FORWARD_DECLARED
#define VM_FORWARD_DECLARED
typedef struct VM VM;
#endif

/* Global error state */
extern int g_bx_had_error;

/* Last lexer used — set by main.c after every lexer_new() call. */
extern Lexer *g_last_lexer;

/* ─── Error handling ────────────────────────────────────────────────────────── */

/* Lexer error with source location. */
BX_NORETURN void error_lexer  (int line, int col, const char *fmt, ...);

/* Parser error with source location. */
BX_NORETURN void error_parser (int line, int col, const char *fmt, ...);

/* Runtime error with source location and VM pointer for source lines. */
BX_NORETURN void error_runtime(VM *vm, int line, int col, const char *fmt, ...);

/* Compile-time error with source location (compiler stage). */
BX_NORETURN void error_compile(int line, int col, const char *fmt, ...);

/* Print one additional compile-time diagnostic in the same E200 format
   without unwinding; used when several independent compile errors (all
   undeclared-name uses) are collected in one pass before the final
   error_compile() aborts. */
void error_compile_note(int line, int col, const char *fmt, ...);

#endif /* ERROR_H */
