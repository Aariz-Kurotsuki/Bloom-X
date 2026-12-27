/*
 * bloomx/jit/jit_func_runner.c — see jit_func_runner.h.
 *
 * A specialization is compiled lazily for the argument type vector (2 bits
 * per parameter: 0 int, 1 float, 2 bool) and cached on the runner (LRU,
 * <= 8).  Leaf bodies (no call records) are compiled directly from the
 * runner's site (M1).  Bodies with calls get a call graph (M2): the root
 * node's compiled body is the specialization's native entry, its edge
 * table is the root ctx->callees.  Nothing in the env is written, and a
 * call either completes natively (result scalar returned in rdx),
 * raises a runtime error with the failing node's source position (the
 * callee's own line/column for errors inside a callee), or declines before
 * any native code runs.
 */

#include "jit_func_runner.h"
#include "jit_math.h"
#include "jit_callgraph.h"
#include "jit_config.h"
#include "jit_diag.h"
#include "../vm.h"
#include "../error.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FUNC_RUNNER_MAX_SPECS  8
#define FUNC_RUNNER_ERR_LEN    128

typedef struct {
    uint64_t     sig;          /* 2 bits per parameter: 0 I, 1 F, 2 B, 3 list
                                  or str (item 9c M4; listf says int vs float,
                                  strf says str — Gate 4) */
    uint32_t     listf;        /* item 9c (M4): bit i set = list<float> arg */
    uint32_t     strf;         /* Gate 4: bit i set = str arg */
    uint64_t     capsig;       /* item 9c (M4): captured var types, 2 bits
                                  each in capture-ordinal order (0 I, 1 F, 2 B) */
    JitFunc     *func;         /* NULL = unsupported for this signature */
    BxCallGraph *graph;        /* owned call graph (NULL: leaf body)  */
    uint64_t     stamp;        /* LRU clock */
} FuncSpec;

struct JitFuncRunner {
    JitSite *site;             /* NULL = body outside the native subset */
    Chunk   *chunk;            /* body chunk (owns this runner) */
    const void *fn_ast;        /* chunk->func_ast (decline position) */
    int      pcount;           /* function parameter count */
    int      cap_count;        /* item 9c (M4): captured scalar variables */
    int      has_calls;        /* site has JIT_CALL_NATIVE records (M2) */
    int      shape_declined;
    int      shape_recorded;

    FuncSpec specs[FUNC_RUNNER_MAX_SPECS];
    int      spec_count;
    uint64_t lru_clock;
    int      last_valid;
    uint64_t last_sig;
    FuncSpec *last_spec;

    char err[FUNC_RUNNER_ERR_LEN];
    int  err_line;
    int  err_col;
    int  last_was_jit;
};

/* ── Diagnostics counters ──────────────────────────────────────────────────── */

static BX_TLS unsigned long g_func_entries;
static BX_TLS unsigned long g_func_native;
static BX_TLS unsigned long g_func_errors;
static BX_TLS unsigned long g_func_fallback;
static BX_TLS unsigned long g_func_compiled;
static BX_TLS int g_func_stats_env;

static void func_stats_dump(void) {
    if (!g_func_stats_env) return;
    fprintf(stderr,
            "func-jit: entries=%lu native=%lu errors=%lu fallback=%lu compiled=%lu\n",
            g_func_entries, g_func_native, g_func_errors,
            g_func_fallback, g_func_compiled);
}

__attribute__((constructor)) static void func_stats_init(void) {
    const char *s = getenv("BLOOMX_JIT_FUNC_STATS");
    if (s && s[0] && strcmp(s, "0") != 0) {
        g_func_stats_env = 1;
        atexit(func_stats_dump);
    }
}

void jit_func_runner_stats(unsigned long *entries, unsigned long *native,
                           unsigned long *errors, unsigned long *fallback,
                           unsigned long *compiled) {
    if (entries)  *entries  = g_func_entries;
    if (native)   *native   = g_func_native;
    if (errors)   *errors   = g_func_errors;
    if (fallback) *fallback = g_func_fallback;
    if (compiled) *compiled = g_func_compiled;
}

/* ── Lifecycle ─────────────────────────────────────────────────────────────── */

/* ── Feasibility pre-pass for function-body shapes ──────────────────────────
   A site can build (the AST is inside the builder's subset) and still be
   untypable for every possible argument signature.  Gate 4 lets string
   literals and string locals into a function site, but arithmetic, unary
   negation, logical and/or and ordering comparisons reject str/none
   operands for every signature.  When a provably string/none value (a
   string/none literal, or a local declared from one) reaches such an op,
   no specialization can ever compile.

   Unknown parameters and captured names are left alone: their runtime type
   may be numeric and compile natively, so they must not trigger the shape
   decline.  Locals declared from a string/none literal keep that type for
   the whole body: the type pass requires assignments to preserve the
   local's type (a type change falls back instead of compiling). */

#define FS_KIND_UNKNOWN 0
#define FS_KIND_NSTR    1
#define FS_KIND_NONE    2

static int fs_op_kind(const JitSite *s, int opi, const unsigned char *kind,
                      int var_count) {
    if (opi < 0 || opi >= s->op_count) return FS_KIND_UNKNOWN;
    const JitOp *op = &s->ops[opi];
    if (op->family == JOP_LIT) {
        if (op->subop == JLIT_STR)  return FS_KIND_NSTR;
        if (op->subop == JLIT_NONE) return FS_KIND_NONE;
        return FS_KIND_UNKNOWN;
    }
    if (op->family == JOP_VAR && op->a < var_count &&
        jit_site_var_is_local(s, op->a))
        return kind[op->a];
    return FS_KIND_UNKNOWN;
}

static int fs_op_is_plain_lit(const JitSite *s, int opi) {
    if (opi < 0 || opi >= s->op_count) return 0;
    const JitOp *op = &s->ops[opi];
    return op->family == JOP_LIT && op->subop != JLIT_STR &&
           op->subop != JLIT_NONE;
}

/* Returns 1 when no argument signature could compile the site. */
static int func_site_never_compiles(const JitSite *s) {
    if (!s || s->var_count <= 0 || s->op_count <= 0) return 0;
    unsigned char *kind = (unsigned char *)calloc((size_t)s->var_count, 1);
    if (!kind) return 0;                     /* conservative on OOM */
    int never = 0;
    for (int i = 0; i < s->op_count && !never; i++) {
        const JitOp *op = &s->ops[i];
        switch (op->family) {
            case JOP_LETX:
                /* a = local var, b = initializer op. */
                if (op->a < s->var_count && op->b < s->op_count &&
                    jit_site_var_is_local(s, op->a)) {
                    const JitOp *rhs = &s->ops[op->b];
                    if (rhs->family == JOP_LIT && rhs->subop == JLIT_STR)
                        kind[op->a] = FS_KIND_NSTR;
                    else if (rhs->family == JOP_LIT && rhs->subop == JLIT_NONE)
                        kind[op->a] = FS_KIND_NONE;
                }
                break;
            case JOP_ARITH: {
                /* a, b = operand ops.  `+` may be string concat (a str
                   signature compiles it natively), so a known str operand
                   only rules out every signature when the other operand is
                   a plain non-str literal; a known none literal still never
                   compiles (the VM raises a type error).  Other arithmetic
                   ops reject str/none for every signature. */
                int ka = fs_op_kind(s, op->a, kind, s->var_count);
                int kb = fs_op_kind(s, op->b, kind, s->var_count);
                if (op->subop == JAR_ADD) {
                    if (ka == FS_KIND_NONE || kb == FS_KIND_NONE) never = 1;
                    else if ((ka && fs_op_is_plain_lit(s, op->b)) ||
                             (kb && fs_op_is_plain_lit(s, op->a))) never = 1;
                } else if (ka || kb) {
                    never = 1;
                }
                break;
            }
            case JOP_LOGIC:
                /* a, b = operand ops.  The family rejects str/none for
                   every signature. */
                if (fs_op_kind(s, op->a, kind, s->var_count) ||
                    fs_op_kind(s, op->b, kind, s->var_count))
                    never = 1;
                break;
            case JOP_CMP: {
                /* a, b = operand ops.  str/none only compiles for == / !=
                   between two str/none values; ordering and mixed str
                   comparisons always decline. */
                int ka = fs_op_kind(s, op->a, kind, s->var_count);
                int kb = fs_op_kind(s, op->b, kind, s->var_count);
                if (ka || kb) {
                    if (op->subop != JCM_EQ && op->subop != JCM_NE)
                        never = 1;
                    else if ((ka && fs_op_is_plain_lit(s, op->b)) ||
                             (kb && fs_op_is_plain_lit(s, op->a)))
                        never = 1;
                }
                break;
            }
            case JOP_UNARY:
                /* a = operand op.  Unary negation rejects str/none; `not`
                   accepts any truthy-testable value including NSTR. */
                if (op->subop == JUN_NEG &&
                    fs_op_kind(s, op->a, kind, s->var_count))
                    never = 1;
                break;
            default:
                break;
        }
    }
    free(kind);
    return never;
}

int jit_func_shape_supported(const ASTNode *fn) {
    if (!fn || fn->type != NODE_FUNC) return 0;
    if (fn->param_count < 0 || fn->param_count > JIT_SIG_PARAMS) return 0;
    JitSite *site = jit_site_build_func(fn, NULL, NULL);
    if (!site) return 0;
    int never = func_site_never_compiles(site);
    jit_site_free(site);
    return !never;
}

JitFuncRunner *jit_func_runner_new(Chunk *chunk) {
    JitFuncRunner *r = (JitFuncRunner *)calloc(1, sizeof(JitFuncRunner));
    if (!r) return NULL;
    if (!chunk || !chunk->func_ast) {
        r->shape_declined = 1;
        return r;
    }
    const ASTNode *fn = (const ASTNode *)chunk->func_ast;
    r->chunk = chunk;
    r->fn_ast = (const void *)fn;
    r->pcount = fn->param_count;
    r->site = jit_site_build_func(fn, NULL, NULL);
    if (r->site && func_site_never_compiles(r->site)) {
        /* Built but untypable for every signature: treat like a shape
           decline so the call falls straight back without a JIT probe. */
        jit_site_free(r->site);
        r->site = NULL;
    }
    if (!r->site) {
        r->shape_declined = 1;
    } else {
        for (int c = 0; c < r->site->call_count; c++)
            if (r->site->calls[c].state == JIT_CALL_NATIVE) r->has_calls = 1;
        for (int i = 0; i < r->site->var_count; i++)
            if (jit_site_var_is_captured(r->site, i)) r->cap_count++;
    }
    return r;
}

static void func_spec_free(FuncSpec *sp) {
    if (sp->graph) bx_call_graph_free(sp->graph);
    else if (sp->func) jit_func_unref(sp->func);
    sp->graph = NULL;
    sp->func = NULL;
}

void jit_func_runner_free(JitFuncRunner *r) {
    if (!r) return;
    for (int i = 0; i < r->spec_count; i++) func_spec_free(&r->specs[i]);
    jit_site_free(r->site);
    free(r);
}

/* Record a decline once per runner for bodies outside the native subset, so
   --profile shows the function body at its definition position. */
static void func_runner_record_shape(JitFuncRunner *r) {
    if (r->shape_recorded) return;
    r->shape_recorded = 1;
    const ASTNode *fn = (const ASTNode *)r->fn_ast;
    int line = fn ? fn->line : 0;
    int col  = fn ? fn->col : 0;
    jit_decline_record(JIT_SITE_FUNC, line, col, JIT_DECLINE_SHAPE);
}

/* Same for a specialization the native subset cannot compile: report it at
   the function's definition position rather than 0:0. */
static void func_runner_record_spec(JitFuncRunner *r) {
    const ASTNode *fn = (const ASTNode *)r->fn_ast;
    jit_decline_record(JIT_SITE_FUNC, fn ? fn->line : 0, fn ? fn->col : 0,
                       JIT_DECLINE_SPEC);
}

/* Runtime decline of a function call: record the reason at the body's
   definition position (the call site's line is not carried by the runner). */
static void func_runner_record_at(JitFuncRunner *r, int reason) {
    const ASTNode *fn = (const ASTNode *)r->fn_ast;
    jit_decline_record(JIT_SITE_FUNC, fn ? fn->line : 0, fn ? fn->col : 0,
                       reason);
}

/* ── Specialization lookup ─────────────────────────────────────────────────── */

/* Compile one specialization.  Leaf bodies use the runner's site directly;
   bodies with calls build their call graph from the live env (the returned
   func is owned by the graph, *out_graph).  Returns NULL on decline. */
static JitFunc *compile_func_spec(JitFuncRunner *r, const JitMathParam *params,
                                  Env *closure_env, Env *caller_env,
                                  BxCallGraph **out_graph) {
    *out_graph = NULL;
    if (!r->has_calls) {
        return jit_func_compile_site(r->site, params, r->pcount);
    }
    if (!closure_env && !caller_env) return NULL;
    uint8_t ats[JIT_MAX_PARAMS];
    for (int i = 0; i < r->pcount; i++) {
        ats[i] = params[i].list_elem == 1 ? JIT_TY_LISTI
               : params[i].list_elem == 2 ? JIT_TY_LISTF
               : params[i].is_str        ? JIT_TY_NSTR
               : params[i].is_float       ? JIT_TY_FLOAT
               : params[i].is_bool        ? JIT_TY_BOOL : JIT_TY_INT;
    }
    JitFunc *f = NULL;
    BxCallGraph *g = NULL;
    if (!bx_call_graph_build_func((const ASTNode *)r->fn_ast,
                                  (const void *)r->chunk, closure_env,
                                  caller_env, ats, r->pcount, &f, &g))
        return NULL;
    *out_graph = g;
    return f;
}

static int spec_matches(const FuncSpec *sp, uint64_t sig, uint32_t listf,
                        uint32_t strf, uint64_t capsig) {
    return sp->sig == sig && sp->listf == listf && sp->strf == strf &&
           sp->capsig == capsig;
}

static FuncSpec *get_func_spec(JitFuncRunner *r, uint64_t sig, uint32_t listf,
                               uint32_t strf, uint64_t capsig,
                               const JitMathParam *params,
                               Env *closure_env, Env *caller_env) {
    if (r->last_valid && spec_matches(r->last_spec, sig, listf, strf, capsig)) {
        if (!r->last_spec->func)
            func_runner_record_spec(r);
        return r->last_spec;                     /* NULL func = fallback */
    }
    for (int i = 0; i < r->spec_count; i++)
        if (spec_matches(&r->specs[i], sig, listf, strf, capsig)) {
            r->specs[i].stamp = ++r->lru_clock;
            r->last_valid = 1;
            r->last_sig = sig;
            r->last_spec = &r->specs[i];
            if (!r->last_spec->func)
                func_runner_record_spec(r);
            return r->last_spec;
        }

    BxCallGraph *graph = NULL;
    JitFunc *f = compile_func_spec(r, params, closure_env, caller_env, &graph);
    if (f) g_func_compiled++;
    else func_runner_record_spec(r);
    int slot;
    if (r->spec_count < FUNC_RUNNER_MAX_SPECS) {
        slot = r->spec_count++;
    } else {
        /* Cache full: recycle the least recently used specialization. */
        slot = 0;
        for (int i = 1; i < r->spec_count; i++)
            if (r->specs[i].stamp < r->specs[slot].stamp) slot = i;
        func_spec_free(&r->specs[slot]);
    }
    r->specs[slot].sig = sig;
    r->specs[slot].listf = listf;
    r->specs[slot].strf = strf;
    r->specs[slot].capsig = capsig;
    r->specs[slot].func = f;
    r->specs[slot].graph = graph;
    r->specs[slot].stamp = ++r->lru_clock;
    r->last_valid = 1;
    r->last_sig = sig;
    r->last_spec = &r->specs[slot];
    return r->last_spec;
}

/* ── Item 9c (M4): argument and capture classification ──────────────────────
   Classify the call's arguments into JitMathParam entries, argument bits and
   the (sig, listf, strf) key.  Scalars are payload/bits as before; a list
   argument is accepted only when it is non-empty and every element is an
   int (list_elem 1) or every element is a float (list_elem 2, declined under
   BLOOMX_JIT_FLOAT=0).  A list argument's 64-bit slot holds the pointer to
   the borrowed BloomValue on the VM stack: it stays valid for the whole
   native call and nothing in the native subset can mutate a list.  A str
   argument (Gate 4) is borrowed for the call the same way (strf marks it;
   the type pass treats a str parameter as read-only).  Returns 1 on
   success; 0 with *bad set to the decline reason. */
static int classify_args(const JitSite *site, const BloomValue *args, int argc,
                         JitMathParam *params, uint64_t *abits,
                         uint64_t *out_sig, uint32_t *out_listf,
                         uint32_t *out_strf, int *bad) {
    uint64_t sig = 0;
    uint32_t listf = 0;
    uint32_t strf = 0;
    *bad = JIT_DECLINE_NONE;
    for (int i = 0; i < argc; i++) {
        params[i].name = jit_site_var_name(site, i);
        params[i].is_handle = 0;
        const BloomValue *a = &args[i];
        if (a->type == VAL_INT) {
            abits[i] = (uint64_t)a->i;
        } else if (a->type == VAL_FLOAT) {
            params[i].is_float = 1;
            sig |= (uint64_t)1 << (2 * i);
            memcpy(&abits[i], &a->f, sizeof(uint64_t));
        } else if (a->type == VAL_BOOL) {
            params[i].is_bool = 1;
            sig |= (uint64_t)2 << (2 * i);
            abits[i] = a->b ? 1 : 0;
        } else if (a->type == VAL_LIST) {
            int lk = 0;
            for (int k = 0; k < a->list.len; k++) {
                ValueType t = a->list.items[k].type;
                int cur = (t == VAL_INT) ? 1 : (t == VAL_FLOAT) ? 2 : -1;
                if (cur < 0) { lk = -1; break; }
                if (lk == 0) lk = cur;
                else if (lk != cur) { lk = -1; break; }
            }
            if (lk <= 0) { *bad = JIT_DECLINE_VALUE_TYPE; return 0; }
#if !BLOOMX_JIT_FLOAT
            if (lk == 2) { *bad = JIT_DECLINE_VALUE_TYPE; return 0; }
#endif
            params[i].list_elem = lk;
            sig |= (uint64_t)3 << (2 * i);
            if (lk == 2) listf |= 1u << i;
            abits[i] = (uint64_t)(uintptr_t)&args[i];
        } else if (a->type == VAL_STR) {
            /* Gate 4: borrowed string pointer; the caller's argument slot
               stays alive on the VM stack for the whole native call. */
            params[i].is_str = 1;
            sig |= (uint64_t)3 << (2 * i);
            strf |= 1u << i;
            abits[i] = (uint64_t)(uintptr_t)a->s;
        } else {
            /* Maps, none, functions: the VM handles them (result or its
               exact error). */
            *bad = JIT_DECLINE_VALUE_TYPE;
            return 0;
        }
    }
    *out_sig = sig;
    *out_listf = listf;
    *out_strf = strf;
    return 1;
}

/* Resolve the site's captured scalars in `lookup` for a leaf body: fill
   params[vi] with the variable's type, capbits[ordinal] with its payload or
   double bits, and *out_capsig with the 2-bit-per-capture type key.  Returns
   1 on success; 0 with *bad set (missing name, or not a scalar). */
static int classify_captures(const JitSite *site, Env *lookup,
                             JitMathParam *params, uint64_t *capbits,
                             uint64_t *out_capsig, int *bad) {
    uint64_t capsig = 0;
    int ord = 0;
    *bad = JIT_DECLINE_NONE;
    for (int vi = 0; vi < site->var_count; vi++) {
        if (!jit_site_var_is_captured(site, vi)) continue;
        BloomValue *cv = lookup ? env_get_ptr(lookup, jit_site_var_name(site, vi))
                                : NULL;
        if (!cv) { *bad = JIT_DECLINE_MISSING_VAR; return 0; }
        params[vi].name = jit_site_var_name(site, vi);
        if (cv->type == VAL_INT) {
            capbits[ord] = (uint64_t)cv->i;
        } else if (cv->type == VAL_FLOAT) {
#if !BLOOMX_JIT_FLOAT
            *bad = JIT_DECLINE_VALUE_TYPE;
            return 0;
#endif
            params[vi].is_float = 1;
            capsig |= (uint64_t)1 << (2 * ord);
            memcpy(&capbits[ord], &cv->f, sizeof(uint64_t));
        } else if (cv->type == VAL_BOOL) {
            params[vi].is_bool = 1;
            capsig |= (uint64_t)2 << (2 * ord);
            capbits[ord] = cv->b ? 1 : 0;
        } else {
            *bad = JIT_DECLINE_VALUE_TYPE;
            return 0;
        }
        ord++;
    }
    *out_capsig = capsig;
    return 1;
}


/* ── Evaluation ────────────────────────────────────────────────────────────── */

/* Prepare the params[] array for one call.  The arrays are sized
   JIT_MAX_PARAMS (128 × 32 bytes = 4 KiB of params plus 1 KiB of argument
   bits), but a call only reads:
     - params[0..argc-1], which classify_args() fills in completely once they
       are zero (int arguments set no flag of their own), and
     - for a leaf body with captured scalars, params[vi] of the captured
       variables in the site's table (classify_captures() fills those).
   Zeroing the whole array cost ~37 ns per call (measured: ~40 ns for 5 KiB of
   stores).  abits[0..argc-1] are always written by classify_args() before the
   native function reads them, so abits needs no clearing at all. */
static void func_params_reset(JitFuncRunner *r, JitMathParam *params, int argc) {
    if (argc > 0) memset(params, 0, (size_t)argc * sizeof(params[0]));
    if (r->has_calls || r->cap_count == 0) return;
    int n = r->site->var_count;
    if (n > JIT_MAX_PARAMS) n = JIT_MAX_PARAMS;
    for (int vi = 0; vi < n; vi++)
        if (jit_site_var_is_captured(r->site, vi))
            memset(&params[vi], 0, sizeof(params[0]));
}

BX_JIT_NOINLINE
int jit_func_runner_eval(JitFuncRunner *r, int frame_count,
                         Env *closure_env, Env *caller_env,
                         const BloomValue *args, int argc, BloomValue *out) {
    if (!r || !args || !out) return JIT_RUN_FALLBACK;
    r->last_was_jit = 0;
    g_func_entries++;
    if (!g_bx_jit_fastpath) {
        if (r->site)
            func_runner_record_at(r, JIT_DECLINE_FASTPATH_OFF);
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }
    if (r->shape_declined || !r->site) {
        func_runner_record_shape(r);
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }
    if (argc != r->pcount || r->pcount < 0 || r->pcount > JIT_SIG_PARAMS) {
        if (r->site)
            func_runner_record_at(r, JIT_DECLINE_SHAPE);
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }
    /* The VM checks the call-stack depth after the hook and before pushing
       the frame.  At the limit the VM must raise "call stack overflow" at
       this call site, so the hook declines and lets it. */
    if (frame_count < 0 || frame_count >= FRAMES_MAX) {
        func_runner_record_at(r, JIT_DECLINE_SHAPE);
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }

    /* Item 9c (M4): captured scalars (and, for call graphs, callee names)
       resolve in the lookup env; a body with captures or calls needs one. */
    Env *lookup = closure_env ? closure_env : caller_env;
    if (!lookup && (r->has_calls || r->cap_count > 0)) {
        func_runner_record_at(r, JIT_DECLINE_SHAPE);
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }

    JitMathParam params[JIT_MAX_PARAMS];
    uint64_t abits[JIT_MAX_PARAMS];
    func_params_reset(r, params, argc);
    uint64_t sig = 0;
    uint32_t listf = 0;
    uint32_t strf = 0;
    int bad = JIT_DECLINE_NONE;
    if (!classify_args(r->site, args, argc, params, abits,
                       &sig, &listf, &strf, &bad)) {
        func_runner_record_at(r, bad);
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }

    /* Leaf bodies carry their own captured scalars; bodies with calls get
       the capture snapshot of the whole call graph from the graph. */
    uint64_t capbits[JIT_MAX_CAPTURES];
    uint64_t capsig = 0;
    int cap_total = 0;
    if (!r->has_calls) {
        cap_total = r->cap_count;
        if (cap_total > 0 &&
            !classify_captures(r->site, lookup, params, capbits, &capsig,
                               &bad)) {
            func_runner_record_at(r, bad);
            g_func_fallback++;
            return JIT_RUN_FALLBACK;
        }
    }

    FuncSpec *sp = get_func_spec(r, sig, listf, strf, capsig, params,
                                 closure_env, caller_env);
    JitFunc *f = sp ? sp->func : NULL;
    if (!f) {
        g_func_fallback++;
        return JIT_RUN_FALLBACK;
    }
    /* M2: a cached graph is only used while every callee name still
       resolves to the same function value (body, chunk, closure) and the
       body still sees the same lookup env.  Otherwise this entry falls
       back to the VM.  Item 9c (M4): the capture snapshot is then filled and
       type-guarded against what each node was compiled for. */
    if (sp->graph) {
        if (!lookup || !bx_call_graph_valid(sp->graph, lookup)) {
            func_runner_record_at(r, JIT_DECLINE_SHAPE);
            g_func_fallback++;
            return JIT_RUN_FALLBACK;
        }
        cap_total = bx_call_graph_capture_count(sp->graph);
        if (cap_total > 0) {
            memset(capbits, 0, sizeof(capbits));
            if (!bx_call_graph_fill_captures(sp->graph, capbits, &bad)) {
                func_runner_record_at(r, bad);
                g_func_fallback++;
                return JIT_RUN_FALLBACK;
            }
        }
    }

    BxNativeCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    /* Native frames still allowed after this root call: the VM allows the
       root when frame_count < FRAMES_MAX, then one more per pushed frame;
       depth_left counts the callee frames the root may still enter. */
    ctx.depth_left = (long long)(FRAMES_MAX - frame_count - 1);
    ctx.callees = sp->graph ? bx_call_graph_root_table(sp->graph) : NULL;
    ctx.captures = cap_total > 0 ? capbits : NULL;
    /* Fast ABI: the root's own edge table goes in rdx and the capture
       snapshot in rcx; the result bits come back in rdx.  D5: a memory
       limit abort inside native code (or a native callee) longjmps past
       the frames' own release sweeps, so the generated function bodies
       register their owned NSTR slots in ctx->cleanup.  The guard walks and
       releases every slot still registered, frees the list, and re-raises
       the same error.  Normal returns trim the list in their epilogue. */
    ErrorGuard cg;
    error_guard_push(&cg);
    if (setjmp(cg.jmp) != 0) {
        /* longjmp restored our stack pointer, so the native frames are dead
           and the calls below will reuse their stack memory.  Copy every
           live slot value out of the dead frames first, without calling
           anything, then release the copies.  (The array element holds the
           slot address before the copy and the string pointer after it.) */
        for (long long i = 0; i < ctx.cleanup_count; i++) {
            char **slot = ctx.cleanup[i];
            ctx.cleanup[i] = slot ? (char **)(void *)*slot : NULL;
        }
        for (long long i = 0; i < ctx.cleanup_count; i++) {
            char *str = (char *)(void *)ctx.cleanup[i];
            if (str) bx_str_release(str);
        }
        free(ctx.cleanup);
        ctx.cleanup = NULL;
        ctx.cleanup_count = 0;
        ctx.cleanup_cap = 0;
        error_guard_pop(&cg);
        error_rethrow();
    }
    BxNativeResult nr = f->fn(&ctx, abits, ctx.callees, ctx.captures);
    error_guard_pop(&cg);
    free(ctx.cleanup);
    ctx.cleanup = NULL;
    ctx.cleanup_count = 0;
    ctx.cleanup_cap = 0;
    long long rc = nr.status;
    if (rc == 0) {
        if (f->ret_type == JIT_MATH_FLOAT) {
            double d;
            memcpy(&d, &nr.bits, sizeof(d));
            *out = val_float(d);
        } else if (f->ret_type == JIT_MATH_BOOL) {
            *out = val_bool(nr.bits != 0);
        } else if (f->ret_type == JIT_MATH_NSTR) {
            /* Gate 4: bits is an owned char* (NULL = none); the native
               code already released its local slots and retained any
               borrowed result, so ownership transfers to the caller. */
            BloomValue v;
            memset(&v, 0, sizeof(v));
            if (nr.bits != 0) {
                v.type = VAL_STR;
                v.s = (char *)(uintptr_t)nr.bits;
                *out = v;
            } else {
                *out = val_none();
            }
        } else if (f->ret_type == JIT_MATH_NONE) {
            *out = val_none();
        } else {
            *out = val_int((long long)nr.bits);
        }
        r->last_was_jit = 1;
        g_func_native++;
        return JIT_RUN_OK;
    }
    if (rc == 1) {
        snprintf(r->err, sizeof(r->err), "%s",
                 ctx.err.msg ? ctx.err.msg : "runtime error");
        r->err_line = (int)ctx.err.line;
        r->err_col = (int)ctx.err.col;
        g_func_errors++;
        return JIT_RUN_ERROR;
    }
    if (rc == 3) {
        /* A callee ran `exit(code)` (or the root itself, M3): the VM's
           OP_EXIT terminates the process right there, not catchable by
           try/catch, stdio flushed by exit.  Counted as native so the
           stats invariant entries == native + errors + fallback holds. */
        r->last_was_jit = 1;
        g_func_native++;
        exit((int)ctx.exit_code);
    }
    if (rc == 4) {
        /* P1: a checkpoint inside the native body (or a native callee)
           fired for the instance time limit.  The VM call site raises the
           uncatchable limit error; counted as native so the stats invariant
           entries == native + errors + fallback holds. */
        r->last_was_jit = 1;
        g_func_native++;
        return JIT_RUN_LIMIT;
    }
    /* Unknown status: nothing was committed; let the VM run the call. */
    jit_decline_record(JIT_SITE_FUNC, 0, 0, JIT_DECLINE_DEOPT);
    g_func_fallback++;
    return JIT_RUN_FALLBACK;
}

/* --profile: the OP_CALL hook is skipped so the VM executes and profiles
   the body exactly as without the JIT; this probe only fills the decline
   table (same rules as jit_func_runner_eval) and never runs native code. */
BX_JIT_NOINLINE
void jit_func_runner_probe(JitFuncRunner *r, Env *closure_env,
                           Env *caller_env, const BloomValue *args, int argc) {
    if (!r || !args) return;
    if (!g_bx_jit_fastpath) {
        if (r->site)
            func_runner_record_at(r, JIT_DECLINE_FASTPATH_OFF);
        return;
    }
    if (r->shape_declined || !r->site) {
        func_runner_record_shape(r);
        return;
    }
    if (argc != r->pcount || r->pcount < 0 || r->pcount > JIT_SIG_PARAMS) {
        func_runner_record_at(r, JIT_DECLINE_SHAPE);
        return;
    }
    Env *lookup = closure_env ? closure_env : caller_env;
    if (!lookup && (r->has_calls || r->cap_count > 0)) {
        func_runner_record_at(r, JIT_DECLINE_SHAPE);
        return;
    }
    JitMathParam params[JIT_MAX_PARAMS];
    uint64_t abits[JIT_MAX_PARAMS];
    func_params_reset(r, params, argc);
    uint64_t sig = 0;
    uint32_t listf = 0;
    uint32_t strf = 0;
    int bad = JIT_DECLINE_NONE;
    if (!classify_args(r->site, args, argc, params, abits,
                       &sig, &listf, &strf, &bad)) {
        func_runner_record_at(r, bad);
        return;
    }
    uint64_t capsig = 0;
    if (!r->has_calls && r->cap_count > 0) {
        uint64_t capbits[JIT_MAX_CAPTURES];
        if (!classify_captures(r->site, lookup, params, capbits, &capsig,
                               &bad)) {
            func_runner_record_at(r, bad);
            return;
        }
    }
    /* Compiles (and caches) the specialization so an unsupported signature
       is recorded as spec-declined; a supported one records nothing. */
    (void)get_func_spec(r, sig, listf, strf, capsig, params, closure_env,
                        caller_env);
}

const char *jit_func_runner_error(const JitFuncRunner *r) {
    return r ? r->err : "";
}

int jit_func_runner_error_line(const JitFuncRunner *r) {
    return r ? r->err_line : 0;
}

int jit_func_runner_error_col(const JitFuncRunner *r) {
    return r ? r->err_col : 0;
}

int jit_func_runner_last_was_jit(const JitFuncRunner *r) {
    return r ? r->last_was_jit : 0;
}
