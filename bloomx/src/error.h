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
#include <stdint.h>
#include "lexer.h"
#include "bx_tls.h"

/* ─── Checked allocation ─────────────────────────────────────────────────────
 * Single-request safety ceiling: no allocation may request more than this.
 * Any allocation failure or oversized request raises a normal BloomX runtime
 * error (catchable with try/catch) instead of calling exit(1).
 */
/* Default single-allocation ceiling.  The effective limit is resolved once
   per process by bx_max_alloc_bytes(): the BLOOMX_MAX_ALLOC_MB environment
   variable overrides it (1..65536 MB). */
#define BX_MAX_ALLOC_BYTES (512u * 1024u * 1024u)

/* str.repeat() keeps its own fixed result ceiling (64 MB), independent of the
   general per-allocation limit above. */
#define BX_STR_REPEAT_MAX_BYTES (64u * 1024u * 1024u)
size_t bx_max_alloc_bytes(void);
/* Every block from this family carries a 16-byte header and MUST be released
   with bx_free() (not free()).  While an embedded instance is entered the
   block is also charged to its memory budget (limit.h); bx_free() uncharges
   it.  bx_realloc(NULL, n) and bx_free(NULL) behave like malloc/free. */
void *bx_malloc (size_t n);
void *bx_calloc (size_t n, size_t size);
void *bx_realloc(void *ptr, size_t n);
char *bx_strdup (const char *s);
void  bx_free   (void *ptr);

/* Jump target set by main.c before each execution. */
extern BX_TLS jmp_buf g_bx_err_jmp;

/* Nested cleanup contexts.  The innermost pushed guard receives the next
   error; after freeing its resources it calls error_rethrow() to continue
   unwinding to the next guard / active try block / top-level target. */
typedef struct ErrorGuard {
    jmp_buf jmp;
    struct ErrorGuard *prev;
    unsigned char is_try;   /* script try/catch guard (error_guard_push_try):
                               skipped by uncatchable errors such as the
                               instance time limit (E901) */
} ErrorGuard;
#if defined(__GNUC__) || defined(__clang__)
#define BX_NORETURN __attribute__((noreturn))
#else
#define BX_NORETURN
#endif
void error_guard_push(ErrorGuard *g);
void error_guard_push_try(ErrorGuard *g);   /* script try/catch: not a target
                                               for uncatchable errors */
void error_guard_pop (ErrorGuard *g);
BX_NORETURN void error_rethrow(void);
/* Uncatchable-flag save/restore for nested host entries: take() returns the
   current flag and clears it, restore() puts a saved value back, and
   rethrow_uncatchable() arms the flag again and dispatches. */
int  error_uncatchable_take(void);
void error_uncatchable_restore(int v);
BX_NORETURN void error_rethrow_uncatchable(void);
/* Clear the "pending error is uncatchable" state (set by error_limit).  Host
   entry points call this when they start a new operation. */
void error_clear_uncatchable(void);
extern BX_TLS jmp_buf *g_bx_try_jmps;   /* active VM try frame stack (if any) */
/* Round 4, item F: name of the opcode cleanup guard that caught the most
   recent memory-limit (E901) abort, e.g. "OP_STR_UPPER", or NULL when the
   abort did not pass through a guarded opcode handler (it fired while the
   operands were still being built, or in a path with no guard).  Set by the
   per-opcode ErrorGuard handlers in vm.c right before error_rethrow();
   cleared at the start of every embed entry (embed.c) and exposed to hosts
   through bloomx_last_abort_site().  The abort-location tests assert on it. */
extern BX_TLS const char *g_bx_abort_site;
extern BX_TLS int     g_bx_try_depth;   /* top try depth, -1 when none */
extern BX_TLS int     g_bx_error_print_suppress; /* >0 while a nested run has an outer try */
extern BX_TLS char    g_bx_last_error[512];
/* Location and code of the last reported error (for tooling such as the
   language server; the REPL/runtime paths only use g_bx_last_error). */
extern BX_TLS int     g_bx_last_error_line;
extern BX_TLS int     g_bx_last_error_col;
extern BX_TLS char    g_bx_last_error_code[16];

/* Forward declaration for VM */
#ifndef VM_FORWARD_DECLARED
#define VM_FORWARD_DECLARED
typedef struct VM VM;
#endif

/* Global error state */
extern BX_TLS int g_bx_had_error;

/* Error code used when an embedded script calls `</>` / exit(code) while
   exit interception is on (g_bx_exit_intercept).  The message is
   "script requested exit". */
#define BX_EXIT_ERROR_CODE "E900"

/* Error code of the P1 instance time limit (uncatchable, instance dead). */
#define BX_LIMIT_ERROR_CODE "E901"

/* Last lexer used — set by main.c after every lexer_new() call. */
extern BX_TLS Lexer *g_last_lexer;

/* Raise the "script requested exit" error (code BX_EXIT_ERROR_CODE) with the
   requested exit status recorded in g_bx_exit_code.  Used by OP_EXIT only
   when g_bx_exit_intercept is set (embedded instances). */
BX_NORETURN void error_exit_signal(VM *vm, int line, int col, int code);

/* ─── Error handling ────────────────────────────────────────────────────────── */

/* Lexer error with source location. */
BX_NORETURN void error_lexer  (int line, int col, const char *fmt, ...);

/* Parser error with source location. */
BX_NORETURN void error_parser (int line, int col, const char *fmt, ...);

/* Runtime error with source location and VM pointer for source lines. */
BX_NORETURN void error_runtime(VM *vm, int line, int col, const char *fmt, ...);

/* Instance time limit exceeded (P1): sets code E901 + message and unwinds
   directly to the nearest ErrorGuard / top-level setjmp, bypassing any VM
   try/catch frames (the limit is not catchable). */
BX_NORETURN void error_limit(VM *vm, int line, int col, uint64_t time_ms);
/* Checkpoint failure: reads time_ms from the active instance limit block
   (g_bx_limit_flag) and calls error_limit(). Called from the interpreter
   checkpoints and from the VM call sites when the JIT runners return
   JIT_RUN_LIMIT. */
BX_NORETURN void bx_limit_exceeded(VM *vm, int line, int col);

/* Compile-time error with source location (compiler stage). */
BX_NORETURN void error_compile(int line, int col, const char *fmt, ...);

/* Print one additional compile-time diagnostic in the same E200 format
   without unwinding; used when several independent compile errors (all
   undeclared-name uses) are collected in one pass before the final
   error_compile() aborts. */
void error_compile_note(int line, int col, const char *fmt, ...);

#endif /* ERROR_H */
