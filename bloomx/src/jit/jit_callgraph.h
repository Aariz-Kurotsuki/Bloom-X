/*
 * bloomx/jit/jit_callgraph.h — item 9c (M2): native call graphs.
 *
 * A specialization with call sites (JIT_CALL_NATIVE records) is not
 * self-contained: every call op calls the callee's compiled native entry
 * through an edge table supplied in ctx->callees.  The runner builds that
 * table (and the callee's table, and the callee's callees, ...) in C from
 * the live env before the first native call of a specialization:
 *
 *   - one node per (callee definition, argument type vector, lookup env);
 *     the env pointers are identity keys only (not retaining references), so
 *     a graph can outlive the env and still be freed safely after a run;
 *     a node owns the callee's JitSite (built from chunk->func_ast, freed
 *     after compilation), its JitFunc and its own edge table;
 *   - callees are resolved by name in the env where the VM would look the
 *     name up (the callee's closure_env, or the caller's lookup env when
 *     the callee is not a closure) and must be a VAL_FUNC with a bytecode
 *     chunk and exact arity — anything else declines the whole graph;
 *   - cycles (self and mutual recursion) are allowed: a call to a node that
 *     is being built ("visiting") takes the node's guessed return type.  A
 *     function node is tried with the candidate return types int, float,
 *     bool, str, none (float only with BLOOMX_JIT_FLOAT; Gate 4): the
 *     function typechecks with
 *     every recursive call returning the candidate and must itself return
 *     the candidate.  A failed candidate rolls back every node created
 *     during the attempt and the next candidate is tried;
 *   - the finished graph is validated on every native entry against the
 *     live env (same function body/chunk/closure and same lookup env for
 *     every record); a reassigned or shadowed callee makes that entry fall
 *     back to the VM, so runtime call semantics are never bypassed.
 *
 * The root is nodes[0]:
 *   - function graph: the root function's own node (compiled JitFunc with
 *     its edge table);
 *   - loop graph: a pseudo node (no JitFunc) whose edge table is the loop's
 *     callee table and whose records are the loop site's native calls.
 *
 * Anything unsupported returns 0 and leaves nothing allocated: the runner
 * caches the fallback and the VM runs the call / loop unchanged.
 */

/* Keep a runner's C frame out of vm_run(): the VM's eval-nesting headroom
   guard must still allow depth 255 at the default stack, and a nested
   eval() must not pay the hook's frame per level when LTO would otherwise
   inline the hook into the VM loop (item 9c M4). */
#if defined(__GNUC__) || defined(__clang__)
#define BX_JIT_NOINLINE __attribute__((noinline))
#else
#define BX_JIT_NOINLINE
#endif

#ifndef BLOOMX_JIT_CALLGRAPH_H
#define BLOOMX_JIT_CALLGRAPH_H

#include "jit_math.h"
#include "jit_site.h"
#include "../env.h"
#include "../parser.h"

typedef struct BxCallGraph BxCallGraph;

/* Item 9c (M4): upper bound on the total captured scalar slots of one call
   graph (sum over its nodes).  A graph that would exceed it declines. */
#define JIT_MAX_CAPTURES 256

/* Build the call graph of a function body root.  `fn` is chunk->func_ast,
   `chunk` the body chunk, `closure_env` the function value's closure_env
   (NULL when none) and `caller_env` the caller's env used when the value
   has no closure_env.  `arg_types` holds argc values: JIT_TY_INT / FLOAT /
   BOOL, (item 9c M4) JIT_TY_LISTI / LISTF and (Gate 4) JIT_TY_NSTR.  On
   success returns 1, stores
   the root's compiled JitFunc in *out_func (owned by the graph) and the
   graph in *out_graph. */
int bx_call_graph_build_func(const ASTNode *fn, const void *chunk,
                             Env *closure_env, Env *caller_env,
                             const uint8_t *arg_types, int argc,
                             JitFunc **out_func, BxCallGraph **out_graph);

/* Build the call graph of a loop site that has JIT_CALL_NATIVE records.
   Call names resolve in `env` (the loop's env).  On success returns 1,
   stores the compiled loop in *out_loop and its graph in *out_graph; the
   loop's callee table is bx_call_graph_root_table(graph). */
int bx_call_graph_build_loop(const JitSite *site, const JitMathParam *params,
                             int param_count, Env *env,
                             JitLoop **out_loop, BxCallGraph **out_graph);

/* Per-entry validation: every callee record of the graph still resolves
   from root_env (recursively from each callee's closure_env) to the same
   function body/chunk/closure the graph was built from, and every body
   still sees the same lookup env.  Returns 1 when native code may run. */
int bx_call_graph_valid(BxCallGraph *g, Env *root_env);

/* The root's edge table (supplied to native code as ctx->callees). */
const BxFuncCallTable *bx_call_graph_root_table(const BxCallGraph *g);

/* Item 9c (M4): captured scalars of every node in the graph.  Each node
   owns a contiguous slice of the capture snapshot (ctx->captures) at its
   cap_base; `bx_call_graph_capture_count` is the total slot count.
   `bx_call_graph_fill_captures` resolves every captured name in its node's
   lookup env and writes the payload/bits into `bits[0..count)`.  It must
   only be called after bx_call_graph_valid() succeeded (the env pointers
   are live then).  Returns 1 on success; 0 when a captured name is missing
   (*bad = JIT_DECLINE_MISSING_VAR) or is not int/float/bool or no longer
   has the type the node was compiled for (*bad = JIT_DECLINE_VALUE_TYPE):
   the caller then falls back to the VM for this entry. */
int bx_call_graph_capture_count(const BxCallGraph *g);
int bx_call_graph_fill_captures(const BxCallGraph *g, uint64_t *bits,
                                int *bad);

void bx_call_graph_free(BxCallGraph *g);

#endif /* BLOOMX_JIT_CALLGRAPH_H */
