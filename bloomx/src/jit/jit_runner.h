/*
 * bloomx/jit/jit_runner.h — the "middle man" between the compiler and the JIT.
 *
 * The runner is handed a compiled expression AST and, at call time, the
 * current scope (Env).  It does the safety work the native code must not:
 *
 *   1. Checks the shape: only the math subset is accepted; anything else is
 *      "not handled" and the caller falls back to the bytecode VM.
 *   2. Resolves the free variables in the live environment.  A missing name
 *      or a non-numeric value is a fallback, not a JIT error: the VM reports
 *      it with its usual message.
 *   3. Picks a native specialization for the observed argument types
 *      (int/float per variable), compiling and caching it on first use.
 *   4. Calls the native function with raw 64-bit argument slots and converts
 *      the result back to a BloomValue.
 *   5. Maps a native failure (overflow, division by zero) to a BloomX runtime
 *      error: the same message text the VM uses, reported through the normal
 *      error path when the caller turns the runner result into an error.
 *
 * Only genuine user mistakes (overflow, division by zero, bad '%') end up as
 * errors; "the JIT can't do this yet" is always a fallback.
 */

#ifndef BLOOMX_JIT_RUNNER_H
#define BLOOMX_JIT_RUNNER_H

#include "../parser.h"
#include "../value.h"
#include "../env.h"
#include "jit_site.h"

typedef struct JitRunner JitRunner;

/* Result codes from jit_runner_eval. */
#define JIT_RUN_OK        0   /* handled: *out holds the result          */
#define JIT_RUN_ERROR     1   /* BloomX runtime error: message available */
#define JIT_RUN_FALLBACK  2   /* not handled by the JIT: use the VM      */
#define JIT_RUN_LIMIT     4   /* P1: instance time limit hit in native code */

/* Build a runner for `expr`.  The runner keeps its own compact site
   descriptor (not the AST), so the caller may free the AST afterwards.
   Returns NULL if the expression is not in the math subset at all (so
   callers can skip creating a runner). */
JitRunner *jit_runner_new(const ASTNode *expr);
/* Same, with the compiler's slot resolver: variables get a (depth, ordinal)
   hint stored in the site descriptor (used as a validated fast path; the
   name is always kept as the fallback).  Pass NULL resolver for name-only. */
JitRunner *jit_runner_new_ex(const ASTNode *expr, JitResolveFn resolve,
                             void *ctx);
void       jit_runner_free(JitRunner *r);

/* Evaluate against the bindings in `env`. */
int jit_runner_eval(JitRunner *r, Env *env, BloomValue *out);

/* Error message after JIT_RUN_ERROR (valid until the next eval/free). */
const char *jit_runner_error(const JitRunner *r);

/* Source line of the failing node after JIT_RUN_ERROR (0 if none recorded). */
int jit_runner_error_line(const JitRunner *r);
int jit_runner_error_col(const JitRunner *r);

/* Diagnostics: number of native specializations compiled so far; 1 when the
   last eval was executed as native code. */
int jit_runner_spec_count(const JitRunner *r);
int jit_runner_last_was_jit(const JitRunner *r);
int jit_runner_var_count(const JitRunner *r);

#endif /* BLOOMX_JIT_RUNNER_H */
