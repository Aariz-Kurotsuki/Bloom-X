/* sjit/sjit.h — SJIT (Stage 1: string functions).
 *
 * SJIT is the second native engine after JIT, with the built-in VM as its
 * fallback.  Stage 1 owns whole functions whose bodies are in the typed
 * string subset (see sjit_compile.c): the compiler attaches a site descriptor
 * to the function's chunk and emits an OP_SJIT_FUNC marker; the first call
 * compiles a native specialization for the observed argument types; every
 * later call is checked against the specialization's entry guard (one tag
 * check per argument) and runs native code, or falls back to the VM.
 *
 * Everything is off unless BLOOMX_SJIT=1 (master switch).  BLOOMX_SJIT=0 or
 * unset leaves the pre-SJIT path untouched.  BLOOMX_SJIT_MARK=1 keeps the
 * Stage 0 "markers only, always decline" test mode.  BLOOMX_SJIT_STATS=1
 * prints the counters line at exit.
 *
 * Errors raised inside native code are returned to the VM hook and raised
 * through the VM's own error_runtime() with the failing operation's
 * line:column, so try/catch and the printed message stay byte-identical.
 */
#ifndef BLOOMX_SJIT_H
#define BLOOMX_SJIT_H

#include <stddef.h>
#include "../value.h"

typedef enum {
    SJIT_SITE_BLOCK = 0,
    SJIT_SITE_LOOP  = 1,
    SJIT_SITE_FUNC  = 2,
    SJIT_SITE_TOPBLOCK = 3   /* Stage 6c: top-level if/elif/else block */
} SjitSiteKind;

typedef struct SjitExec {
    const BloomValue *args;   /* arguments of the current native call */
    BloomValue *caps;         /* Stage 5c: runtime-owned capture snapshot
                                 array (one BloomValue per spec capture, in
                                 spec order); written captures are exported
                                 back into it by the native epilogue, NULL
                                 when the spec has no captures */
    void *frame_base;         /* U1b: rbp of the active native frame, stored
                                 by the prologue (NULL before entry); the
                                 run_spec abort handler reads owned cells
                                 relative to it after a helper longjmp */
    BloomValue ret;           /* native return value */
    char err[256];            /* native error message */
    int err_line;
    int err_col;
} SjitExec;

/* Master switch: BLOOMX_SJIT is set (non-empty, not "0"). */
int sjit_enabled(void);
/* Markers on: BLOOMX_SJIT or the legacy BLOOMX_SJIT_MARK test mode. */
int sjit_mark_enabled(void);

/* Stage 0-compatible body/loop entry hook, called by the marker opcodes.
   Returns 1 when native code ran the site (the VM skips the fallback).
   With SJIT enabled, function bodies are executed from the OP_CALL hook
   instead (so no frame/env is pushed on the native path); the in-body marker
   only carries the site descriptor for --debug and the disassembler. */
int sjit_enter(SjitSiteKind kind, int line, int col);

/* Compile-time site construction (called by the compiler for a function body
   when sjit_enabled()).  Returns NULL when the body shape is declined.
   The returned descriptor is owned by the chunk and freed by sjit_site_free. */
void *sjit_site_new_func(ASTNode *fn_ast);
/* Stage 6b + Polish 3: compile-time loop site constructor.  Clones and owns
   `loop_ast` (NODE_LOOP_WHILE, NODE_LOOP_TIMES, or NODE_LOOP_EACH) when the
   whole-loop shape is accepted; unsupported shapes decline (NULL). */
void *sjit_site_new_loop(ASTNode *loop_ast);
/* Stage 6c: top-level block site.  Clones and owns an accepted NODE_IF. */
void *sjit_site_new_block(ASTNode *if_ast);
void  sjit_site_free(void *site);
const char *sjit_site_label(const void *site);
/* Stage 6a ownership stamp: set at compile time when the compiler already
   knows JIT's function runner cannot take the body (shape declined or the
   native fast path is compiled out).  Calls to an owned site skip the
   per-call JIT probe and go straight to SJIT; the site's entry guards and
   fallback to the VM are unchanged. */
void  sjit_site_set_owned(void *site);
int   sjit_site_owned(const void *site);

/* Function-call hook (called from OP_CALL with the stack arguments).
   `lookup_env` is the env the called function's body resolves free names in
   (its closure_env when set, else the caller's current env) — the same
   parent env the VM would use for the callee's frame; Stage 5a validates
   inlined-callee entry requirements against it.
   Returns 1 = native result in *ex->ret, -1 = runtime error in *ex (raise it
   with error_runtime using ex->err_line/err_col), 0 = fall back to the VM. */
int sjit_func_call(void *site, const BloomValue *args, int argc,
                   Env *lookup_env, SjitExec *ex);

/* Stage 6b: whole-loop entry hook (called from OP_SJIT_LOOP).
   `lookup_env` is the env the loop's captured bindings resolve in.  Returns
   1 = the whole loop ran natively (written bindings exported to their env
   slots), -1 = runtime error in *ex (bindings already exported; raise with
   error_runtime using ex->err_line/err_col), 0 = nothing ran, the VM must
   execute the ordinary loop bytecode from the start. */
int sjit_loop_call(void *site, Env *lookup_env, SjitExec *ex);

/* Stage 6c: top-level block entry hook (called from OP_SJIT_BLOCK).
   Same return contract as sjit_loop_call: 1 = the whole if-block ran
   natively (written bindings exported), -1 = runtime error in *ex (bindings
   already exported), 0 = nothing ran, the VM runs the ordinary if bytecode
   from the start. */
int sjit_block_call(void *site, Env *lookup_env, SjitExec *ex);

/* Counters (BLOOMX_SJIT_STATS=1 prints them at exit). */
void sjit_stats(unsigned long *entries, unsigned long *native,
                unsigned long *deopt, unsigned long *errors,
                unsigned long *declined, unsigned long *compiled);

#endif /* BLOOMX_SJIT_H */
