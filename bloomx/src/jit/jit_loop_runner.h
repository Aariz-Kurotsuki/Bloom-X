/*
 * bloomx/jit/jit_loop_runner.h — the middle man for whole-loop JIT (B2).
 *
 * A `cycle while cond: [body]` loop is compiled to one OP_JIT_LOOP
 * instruction whose ordinary bytecode follows it as the fallback.  The loop
 * runner mirrors JitRunner:
 *
 *   1. Checks the loop shape once, at compile time: only blocks, assignments
 *      to existing variables, `if`/`elif`/`else` and math/bool expression
 *      statements are accepted.  Anything else (calls, closures, letx,
 *      break/continue/return, try/catch, nested loops, ...) makes
 *      jit_loop_runner_new() return NULL, so the compiler emits no
 *      OP_JIT_LOOP at all and the loop stays ordinary bytecode.
 *   2. At run time resolves every variable the loop mentions to its env slot
 *      (direct-slot cache, revalidated on every entry) and reads the current
 *      type signature (int/float per variable).
 *   3. Compiles and caches one JitLoop specialization per observed signature.
 *      A loop that is unsupported for a signature (type-changing assignment,
 *      float '%', ...) is cached as NULL and simply falls back.
 *   4. Runs the native loop with the slot pointers.  The native code guards
 *      every slot type before mutating anything and writes the final values
 *      back to the env slots on normal exit or error.
 *
 * Result codes match jit_runner.h (JIT_RUN_OK / JIT_RUN_ERROR /
 * JIT_RUN_FALLBACK).  "Can't do yet" is always a fallback; genuine runtime
 * mistakes (div/mod by zero, overflow, ...) carry the exact VM message and
 * source line, and the VM raises them through error_runtime() so try/catch
 * sees exactly what it sees without the JIT.
 */

#ifndef BLOOMX_JIT_LOOP_RUNNER_H
#define BLOOMX_JIT_LOOP_RUNNER_H

#include "../parser.h"
#include "../env.h"
#include "jit_runner.h"      /* JIT_RUN_OK / JIT_RUN_ERROR / JIT_RUN_FALLBACK */

typedef struct JitLoopRunner JitLoopRunner;

/* Validate + clone a NODE_LOOP_WHILE for the loop JIT.  Returns NULL when the
   loop is outside the supported subset or has more than JIT_MAX_PARAMS
   distinct variables. */
JitLoopRunner *jit_loop_runner_new(const ASTNode *loop);
/* Same, with the compiler's slot resolver (depth, ordinal hints). */
JitLoopRunner *jit_loop_runner_new_ex(const ASTNode *loop,
                                      JitResolveFn resolve, void *ctx);
void           jit_loop_runner_free(JitLoopRunner *r);

/* Run the whole loop against `env`.  On JIT_RUN_OK the loop has finished and
   the env slots hold the final values.  On JIT_RUN_ERROR the caller raises
   jit_loop_runner_error() at jit_loop_runner_error_line() through the normal
   VM error path.  On JIT_RUN_FALLBACK nothing was mutated and the ordinary
   loop bytecode must run. */
int jit_loop_runner_eval(JitLoopRunner *r, Env *env);

const char *jit_loop_runner_error(const JitLoopRunner *r);
int         jit_loop_runner_error_line(const JitLoopRunner *r);
int         jit_loop_runner_error_col(const JitLoopRunner *r);

/* Diagnostics. */
int jit_loop_runner_var_count(const JitLoopRunner *r);
int jit_loop_runner_spec_count(const JitLoopRunner *r);
int jit_loop_runner_last_was_jit(const JitLoopRunner *r);

/* Global process counters (used by the differential fuzzer and the
   BLOOMX_JIT_LOOP_STATS diagnostic; any pointer may be NULL). */
void jit_loop_runner_stats(unsigned long *entries, unsigned long *native,
                           unsigned long *errors, unsigned long *fallback,
                           unsigned long *compiled);

#endif /* BLOOMX_JIT_LOOP_RUNNER_H */
