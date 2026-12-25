/*
 * bloomx/jit/jit_func_runner.h — item 9c: function-body JIT runner.
 *
 * One JitFuncRunner is attached lazily to a function's Chunk (the chunk's
 * cloned definition AST, Chunk.func_ast, identifies the body).  It owns:
 *   - a JIT_SITE_FUNC site descriptor built from that AST once (a body
 *     outside the native subset — globals/captured reads, lists, try/catch,
 *     list `cycle each`, ... — leaves the site NULL, and every call simply
 *     stays on the VM);
 *   - a small LRU cache of JitFunc specializations keyed by the argument
 *     type vector (int/float/bool per parameter); an unsupported vector is
 *     cached as "declined" too, so the VM path is taken immediately.
 *
 * M1 compiles leaf bodies (parameters and body locals only).  Item 9c (M2)
 * adds native calls: a body whose calls are recorded in the site gets a
 * call graph (jit_callgraph.h) built from the live env: the root's node
 * carries the body's compiled JitFunc and its edge table, and each callee
 * is compiled the same way (recursion allowed).  The spec cache owns the
 * graph.  Every native entry re-validates the graph against the live env
 * (same callee function body/chunk/closure for every call record); a
 * reassigned or shadowed callee makes that entry fall back to the VM.
 * Item 9c (M3) compiles loops (`cycle while` / `cycle N`, nested loops,
 * `break`/`continue`, `switch`) and `exit(code)` straight into the function
 * body; `cycle each` still declines (list parameters are M4).
 *
 * The VM's OP_CALL hook calls jit_func_runner_eval() before pushing a call
 * frame.  The runner reads the argument values (never mutates them or the
 * stack), calls the native body with (ctx, args), and converts the result
 * into *out.  Any reason the call cannot run natively is JIT_RUN_FALLBACK
 * with nothing touched: the ordinary OP_CALL then runs unchanged.  A native
 * runtime error (overflow, division by zero, a callee's error, ...) is
 * JIT_RUN_ERROR with the exact VM message and the failing node's
 * line/column, which the hook raises through error_runtime() so try/catch
 * and error output are byte-identical.  A native `exit` (status 3 from a
 * callee) calls exit() with the same code the VM's OP_EXIT would use.
 *
 * BLOOMX_JIT_FUNC_STATS=1 prints on stderr:
 *   func-jit: entries=E native=N errors=R fallback=F compiled=C
 * with the invariant N == E - R - F.
 */

#ifndef BLOOMX_JIT_FUNC_RUNNER_H
#define BLOOMX_JIT_FUNC_RUNNER_H

#include "../value.h"
#include "../parser.h"
#include "../env.h"
#include "jit_runner.h"      /* JIT_RUN_OK / JIT_RUN_ERROR / JIT_RUN_FALLBACK */

typedef struct JitFuncRunner JitFuncRunner;

/* Build a runner for a function chunk from chunk->func_ast.  Never returns
   NULL unless allocation fails; a body outside the native subset produces a
   runner that always reports JIT_RUN_FALLBACK. */
JitFuncRunner *jit_func_runner_new(Chunk *chunk);
void           jit_func_runner_free(JitFuncRunner *r);

/* SJIT Stage 6a: read-only shape question asked at compile time.  Returns 1
   exactly when a runner for this function body would not be shape-declined
   (and the parameter count fits the native ABI), i.e. when a call can ever
   be taken by JIT.  Returns 0 when JIT can never run the body, so callers
   may skip the per-call JIT probe.  Never touches runtime state or the env. */
int            jit_func_shape_supported(const ASTNode *fn);

/* Evaluate one call.  `frame_count` is vm->frame_count at the OP_CALL
   (before the call's own frame would be pushed): it sets the native
   recursion budget so the depth guard rejects exactly the calls where the
   VM would raise "call stack overflow".  `closure_env` is the callee's
   fn.func.closure_env and `caller_env` the caller's env (vm->env); callee
   names inside the body resolve in closure_env when set, else caller_env,
   exactly as the VM's lookup chain would.  `args` points at argc argument
   values on the VM stack (read-only).  On JIT_RUN_OK *out holds the
   returned int/float/bool value and no heap value was allocated. */
int jit_func_runner_eval(JitFuncRunner *r, int frame_count,
                         Env *closure_env, Env *caller_env,
                         const BloomValue *args, int argc, BloomValue *out);

/* --profile only: record what a call would decline (body shape, argument
   value type, unsupported specialization) without running native code, so
   the profile report names declined function bodies like declined loops. */
void jit_func_runner_probe(JitFuncRunner *r, Env *closure_env,
                           Env *caller_env, const BloomValue *args, int argc);

const char *jit_func_runner_error(const JitFuncRunner *r);
int         jit_func_runner_error_line(const JitFuncRunner *r);
int         jit_func_runner_error_col(const JitFuncRunner *r);
int         jit_func_runner_last_was_jit(const JitFuncRunner *r);

/* Process counters (diagnostics / tests; any pointer may be NULL). */
void jit_func_runner_stats(unsigned long *entries, unsigned long *native,
                           unsigned long *errors, unsigned long *fallback,
                           unsigned long *compiled);

#endif /* BLOOMX_JIT_FUNC_RUNNER_H */
