/*
 * bloomx/jit/jit_callgraph.c — see jit_callgraph.h.
 */

#include "jit_callgraph.h"
#include "jit_config.h"
#include "jit_diag.h"
#include "jit_math.h"
#include "jit_site.h"
#include "../env.h"
#include "../value.h"
#include "../parser.h"
#include "../vm.h"          /* Chunk (func_ast) */
#include "../ffi.h"         /* foreign function identity re-check */

#include <stdlib.h>
#include <string.h>

/* Item 9c (M2): upper bound on the nodes of one call graph (functions x
   argument signatures reachable from one root).  A graph that would exceed
   it declines to the VM. */
#define JIT_MAX_CALLS_TOTAL 256

typedef struct BxCallNode BxCallNode;

struct BxCallNode {
    const ASTNode *fn_ast;       /* callee definition (NULL: loop pseudo root) */
    const void    *chunk;        /* callee bytecode chunk                      */
    Env           *closure_env;  /* callee's captured defining env, or NULL    */
    Env           *lookup_env;   /* env names in this body resolve in; raw —   */
                                 /* only compared against the live entry env,  */
                                 /* never dereferenced after construction      */
    uint64_t       sig;          /* argument types: 2 bits each (0 I, 1 F, 2 B,
                                    3 list/str — M4; listf says int vs float,
                                    strf says str — Gate 4)                */
    uint32_t       listf;        /* item 9c (M4): bit i set = list<float> arg */
    uint32_t       strf;         /* Gate 4: bit i set = str arg */
    uint64_t       capsig;       /* item 9c (M4): captured var types, 2 bits
                                    each in capture-ordinal order (0 I, 1 F,
                                    2 B)                                      */
    int            cap_base;     /* first capture-snapshot slot of this node  */
    int            cap_count;    /* number of captured variables in this node */
    char         **cap_names;    /* [cap_count] captured names (owned)        */
    int            argc;
    int            pseudo;       /* 1: loop root (no JitFunc of its own)       */
    int            state;        /* 1 visiting, 2 done                         */
    int            ret_type;     /* JIT_TY_*: guess while visiting, result done */
    int            call_count;
    BxCallNode   **kids;         /* [call_count] target node per native record */
    char         **names;        /* [call_count] callee name (owned)           */
    BxFuncCallEdge *edges;       /* [call_count]                               */
    const void   **inl_body;     /* A6: [call_count] inlined callee body AST   */
    const void   **inl_chunk;    /* A6: [call_count] inlined callee chunk      */
    const void   **ffi_ptrs;     /* JIT_CALL_FOREIGN: [call_count] FfiFunc*    */
                                 /* identity re-checked on every entry         */
    BxFuncCallTable table;
    JitFunc       *func;         /* compiled native body (pseudo: NULL)        */
    uint32_t       valid_stamp;  /* per-validation visit marker                */
};

struct BxCallGraph {
    BxCallNode *nodes[JIT_MAX_CALLS_TOTAL];
    int         node_count;
    int         cap_total;       /* item 9c (M4): capture snapshot slots used */
    uint32_t    stamp;
};

typedef struct {
    BxCallGraph   *g;
    BxCallNode    *node;     /* node whose call records are being resolved   */
    Env           *env;      /* env names resolve in for that node           */
    const JitSite *site;     /* that node's site                             */
    int            ok;
} NodeResolve;

static int node_build(BxCallGraph *g, const ASTNode *fn, const void *chunk,
                      Env *closure_env, Env *lookup_env,
                      const uint8_t *arg_types, int argc,
                      BxCallNode **out_node, int *out_ret);

/* ── Node lifetime ─────────────────────────────────────────────────────────── */

static void node_free(BxCallNode *n) {
    if (!n) return;
    if (n->func) jit_func_unref(n->func);
    if (n->names) {
        for (int k = 0; k < n->call_count; k++) free(n->names[k]);
        free(n->names);
    }
    if (n->cap_names) {
        for (int k = 0; k < n->cap_count; k++) free(n->cap_names[k]);
        free(n->cap_names);
    }
    free(n->kids);
    free(n->edges);
    free(n->inl_body);
    free(n->inl_chunk);
    free(n->ffi_ptrs);
    /* lookup_env is not retained: the VM force-frees its root env at the end
       of a run, after which cached specs/graphs are destroyed; the pointer is
       only used for identity checks against the live env supplied at entry. */
    free(n);
}

static void graph_rollback(BxCallGraph *g, int mark) {
    /* Capture slices are allocated in node creation order, so the first
       rolled-back node's cap_base is the total to restore. */
    if (g->node_count > mark)
        g->cap_total = g->nodes[mark]->cap_base;
    while (g->node_count > mark)
        node_free(g->nodes[--g->node_count]);
}

void bx_call_graph_free(BxCallGraph *g) {
    if (!g) return;
    graph_rollback(g, 0);
    free(g);
}

/* Item 9c (M4): argument signature.  2 bits per parameter: 0 int, 1 float,
   2 bool, 3 list or str; `listf` disambiguates the list element type per
   position (bit i set = list<float>) and `strf` marks str positions
   (Gate 4). */
static uint64_t sig_of(const uint8_t *arg_types, int argc, uint32_t *listf,
                       uint32_t *strf) {
    uint64_t s = 0;
    uint32_t lf = 0;
    uint32_t sf = 0;
    for (int i = 0; i < argc; i++) {
        uint64_t code = arg_types[i] == JIT_TY_FLOAT   ? 1
                      : arg_types[i] == JIT_TY_BOOL    ? 2
                      : (arg_types[i] == JIT_TY_LISTI ||
                         arg_types[i] == JIT_TY_LISTF ||
                         arg_types[i] == JIT_TY_NSTR)  ? 3 : 0;
        s |= code << (2 * i);
        if (arg_types[i] == JIT_TY_LISTF) lf |= 1u << i;
        if (arg_types[i] == JIT_TY_NSTR)  sf |= 1u << i;
    }
    if (listf) *listf = lf;
    if (strf) *strf = sf;
    return s;
}

static BxCallNode *node_find(BxCallGraph *g, const ASTNode *fn,
                             uint64_t sig, uint32_t listf, uint32_t strf,
                             uint64_t capsig, Env *lookup_env) {
    for (int i = 0; i < g->node_count; i++) {
        BxCallNode *n = g->nodes[i];
        if (n->pseudo || !n->fn_ast) continue;
        if (n->fn_ast == fn && n->sig == sig && n->listf == listf &&
            n->strf == strf && n->capsig == capsig &&
            n->lookup_env == lookup_env)
            return n;
    }
    return NULL;
}

/* ── Callee resolution ─────────────────────────────────────────────────────── */

/* Type-pass callback for a JIT_CALL_NATIVE record: resolve the callee by
   name in the current node's env, build (or find) the callee's node for the
   argument types, remember the target for the edge table and return the
   callee's return type (a visiting node's guess for recursive calls). */
static int node_resolve_cb(void *rctx, int call_index,
                           const uint8_t *arg_types, int argc) {
    NodeResolve *rc = (NodeResolve *)rctx;
    if (!rc || !rc->ok || !rc->node || !rc->site) {
        if (rc) rc->ok = 0;
        return -1;
    }
    if (call_index < 0 || call_index >= rc->site->call_count ||
        call_index >= rc->node->call_count ||
        argc < 0 || argc > JIT_MAX_CALL_ARGS) {
        rc->ok = 0;
        return -1;
    }
    const JitSite *s = rc->site;
    const JitCall *call = &s->calls[call_index];
    if (call->state != JIT_CALL_NATIVE || (int)call->argc != argc) {
        rc->ok = 0;
        return -1;
    }
    const char *name = s->names + call->name_off;
    BloomValue *slot = env_get_ptr(rc->env, name);
    if (!slot || slot->type != VAL_FUNC || !slot->func.chunk ||
        !slot->func.chunk->func_ast) {
        rc->ok = 0;
        return -1;
    }
    const ASTNode *fn = (const ASTNode *)slot->func.chunk->func_ast;
    if (fn->type != NODE_FUNC || fn->param_count != argc ||
        slot->func.pcount != argc) {
        rc->ok = 0;
        return -1;
    }
    Env *child_env = slot->func.closure_env ? slot->func.closure_env
                                            : rc->env;
    BxCallNode *kid = NULL;
    int rt = -1;
    if (!node_build(rc->g, fn, (const void *)slot->func.chunk,
                    slot->func.closure_env, child_env, arg_types, argc,
                    &kid, &rt) || !kid || rt < 0) {
        rc->ok = 0;
        return -1;
    }
    rc->node->kids[call_index] = kid;
    if (!rc->node->names[call_index]) {
        rc->node->names[call_index] = strdup(name);
        if (!rc->node->names[call_index]) {
            rc->ok = 0;
            return -1;
        }
    }
    return rt;
}

/* ── Node build ────────────────────────────────────────────────────────────── */

/* Build (or find) the specialization node for callee `fn` called with
   `arg_types`.  A node that is already done returns its result; a node
   that is being built (a recursive call in the current chain) returns its
   current guess.  A new node is tried with each candidate return type in
   turn; every candidate attempt that fails rolls back the callee nodes it
   created.  Returns 1 on success (*out_node, *out_ret), 0 on decline (all
   nodes created by this call are freed). */
static int node_build(BxCallGraph *g, const ASTNode *fn, const void *chunk,
                      Env *closure_env, Env *lookup_env,
                      const uint8_t *arg_types, int argc,
                      BxCallNode **out_node, int *out_ret) {
    if (!g || !fn || !lookup_env || argc < 0 || argc > JIT_SIG_PARAMS)
        return 0;
    for (int i = 0; i < argc; i++)
        if (arg_types[i] != JIT_TY_INT && arg_types[i] != JIT_TY_FLOAT &&
            arg_types[i] != JIT_TY_BOOL && arg_types[i] != JIT_TY_LISTI &&
            arg_types[i] != JIT_TY_LISTF && arg_types[i] != JIT_TY_NSTR)
            return 0;

    /* Item 9c (M4): captured scalars are part of the node key — their
       current types in the lookup env are read when the node is first built
       and guarded against the snapshot values on every entry. */
    if (g->node_count >= JIT_MAX_CALLS_TOTAL) return 0;
    JitSite *site = jit_site_build_func(fn, NULL, NULL);
    if (!site) return 0;
    if (site->call_count > JIT_MAX_CALL_SITES) {
        jit_site_free(site);
        return 0;
    }
    /* A6: inline small leaf callees into this body before the type pass.
       Records that cannot be expanded (recursive/mutual calls, nested
       calls, calls with control flow, too-big bodies) stay native calls and
       are resolved through the call graph exactly as before.  Inlined
       leaf bodies have no free identifiers, so they add no captured vars
       and the capsig computed below is unchanged. */
    int any_inlined = 0;
    if (site->call_count > 0 && jit_site_prepare_func_calls(site, lookup_env)) {
        for (int c = 0; c < site->call_count; c++)
            if (site->calls[c].state == JIT_CALL_INLINED) any_inlined = 1;
        /* Native JIT FFI: records still marked native whose env binding is
           a native-capable foreign function become direct C calls. */
        jit_site_prepare_foreign_calls(site, lookup_env);
    }
    uint64_t capsig = 0;
    int cap_count = 0;
    for (int i = 0; i < site->var_count; i++) {
        if (!jit_site_var_is_captured(site, i)) continue;
        const char *cn = jit_site_var_name(site, i);
        BloomValue *cv = env_get_ptr(lookup_env, cn);
        uint64_t code;
        if (!cv) { jit_site_free(site); return 0; }
        if (cv->type == VAL_INT)        code = 0;
        else if (cv->type == VAL_FLOAT) code = 1;
        else if (cv->type == VAL_BOOL)  code = 2;
        else { jit_site_free(site); return 0; }
        capsig |= code << (2 * cap_count);
        cap_count++;
    }
    uint32_t listf = 0;
    uint32_t strf = 0;
    uint64_t sig = sig_of(arg_types, argc, &listf, &strf);
    BxCallNode *ex = node_find(g, fn, sig, listf, strf, capsig, lookup_env);
    if (ex) {
        jit_site_free(site);
        if (ex->state == 1 || ex->state == 2) {
            *out_node = ex;
            *out_ret  = ex->ret_type;
            return 1;
        }
        return 0;
    }
    if (g->cap_total + cap_count > JIT_MAX_CAPTURES) {
        jit_site_free(site);
        return 0;
    }

    BxCallNode *n = (BxCallNode *)calloc(1, sizeof(BxCallNode));
    if (!n) { jit_site_free(site); return 0; }
    n->fn_ast      = fn;
    n->chunk       = chunk;
    n->closure_env = closure_env;
    n->lookup_env  = lookup_env;
    n->sig         = sig;
    n->listf       = listf;
    n->strf        = strf;
    n->capsig      = capsig;
    n->cap_base    = g->cap_total;
    n->cap_count   = cap_count;
    n->argc        = argc;
    n->state       = 1;
    n->ret_type    = JIT_TY_INT;
    n->call_count  = site->call_count;
    if (cap_count > 0) {
        n->cap_names = (char **)calloc((size_t)cap_count, sizeof(char *));
        if (!n->cap_names) { node_free(n); jit_site_free(site); return 0; }
        int co = 0;
        for (int i = 0; i < site->var_count; i++) {
            if (!jit_site_var_is_captured(site, i)) continue;
            n->cap_names[co] = strdup(jit_site_var_name(site, i));
            if (!n->cap_names[co]) { node_free(n); jit_site_free(site); return 0; }
            co++;
        }
    }
    if (n->call_count > 0) {
        n->kids  = (BxCallNode **)calloc((size_t)n->call_count,
                                         sizeof(BxCallNode *));
        n->names = (char **)calloc((size_t)n->call_count, sizeof(char *));
        n->edges = (BxFuncCallEdge *)calloc((size_t)n->call_count,
                                            sizeof(BxFuncCallEdge));
        n->inl_body  = (const void **)calloc((size_t)n->call_count,
                                             sizeof(const void *));
        n->inl_chunk = (const void **)calloc((size_t)n->call_count,
                                             sizeof(const void *));
        n->ffi_ptrs  = (const void **)calloc((size_t)n->call_count,
                                             sizeof(const void *));
        if (!n->kids || !n->names || !n->edges || !n->inl_body ||
            !n->inl_chunk || !n->ffi_ptrs) {
            node_free(n);
            jit_site_free(site);
            return 0;
        }
    }
    int idx = g->node_count;
    g->nodes[g->node_count++] = n;
    g->cap_total += cap_count;

    JitMathParam params[JIT_MAX_PARAMS];
    memset(params, 0, sizeof(params));
    for (int i = 0; i < argc; i++) {
        params[i].name      = jit_site_var_name(site, i);
        params[i].is_float  = arg_types[i] == JIT_TY_FLOAT;
        params[i].is_bool   = arg_types[i] == JIT_TY_BOOL;
        params[i].is_str    = arg_types[i] == JIT_TY_NSTR;
        params[i].list_elem = arg_types[i] == JIT_TY_LISTI ? 1
                            : arg_types[i] == JIT_TY_LISTF ? 2 : 0;
    }
    /* Item 9c (M4): captured variables take their type from the node's
       capsig (already resolved above), at their own variable indices. */
    for (int i = argc, co = 0; i < site->var_count; i++) {
        if (!jit_site_var_is_captured(site, i)) continue;
        params[i].name     = jit_site_var_name(site, i);
        int code = (int)((capsig >> (2 * co)) & 3u);
        params[i].is_float = code == 1;
        params[i].is_bool  = code == 2;
        co++;
    }

    uint16_t *tags = (uint16_t *)malloc((size_t)site->op_count *
                                        sizeof(uint16_t));
    if (!tags) {
        graph_rollback(g, idx);
        jit_site_free(site);
        return 0;
    }

    static const int cands[5] = { JIT_TY_INT, JIT_TY_FLOAT, JIT_TY_BOOL,
                                  JIT_TY_NSTR, JIT_TY_NONE };
    int done = 0;
    int phase = 0;                    /* 0: with A6 leaf inlines, 1: native only */
    for (;;) {
    for (int ci = 0; ci < 5 && !done; ci++) {
        int cand = cands[ci];
#if !BLOOMX_JIT_FLOAT
        if (cand == JIT_TY_FLOAT) continue;
#endif
        int attempt_mark = g->node_count;  /* nodes created by this attempt */
        n->ret_type = cand;
        NodeResolve rc;
        rc.g = g; rc.node = n; rc.env = lookup_env; rc.site = site; rc.ok = 1;
        int ok = jit_site_typecheck_ex(site, params, argc, tags,
                                       node_resolve_cb, &rc);
        int rt = -1;
        if (ok && rc.ok) {
            /* Gate 4: only the base ops carry this body's own returns; a
               str/none mix is treated as str (native NULL bits = none). */
            int base = site->base_op_count > 0 ? site->base_op_count
                                               : site->op_count;
            for (int i = 0; i < base; i++) {
                if (site->ops[i].family != JOP_RET) continue;
                int t = jit_tag_type(tags[i]);
                if (rt < 0) rt = t;
                else if (rt != t) {
                    int mixed = (rt == JIT_TY_NSTR || rt == JIT_TY_NONE) &&
                                (t == JIT_TY_NSTR || t == JIT_TY_NONE);
                    if (!mixed) { rt = -1; break; }
                    rt = JIT_TY_NSTR;
                }
            }
            if (rt != JIT_TY_INT && rt != JIT_TY_FLOAT &&
                rt != JIT_TY_BOOL && rt != JIT_TY_NSTR &&
                rt != JIT_TY_NONE)
                rt = -1;
            else if (rt != cand)
                rt = -1;              /* the guess was wrong: try the next */
        } else {
            rt = -1;
        }

        JitFunc *f = NULL;
        if (rt == cand) {
            /* Compile pass: types again (the callee nodes are resolved to
               the same targets) and emits the body. */
            NodeResolve rc2;
            rc2.g = g; rc2.node = n; rc2.env = lookup_env; rc2.site = site;
            rc2.ok = 1;
            f = jit_func_compile_site_calls(site, params, argc,
                                            node_resolve_cb, &rc2,
                                            n->cap_base);
            if (!f || !rc2.ok) {
                if (f) jit_func_unref(f);
                f = NULL;
            }
        }
        if (f) {
            int bad = 0;
            n->func = f;
            n->table.count = n->call_count;
            n->table.edges = n->edges;
            for (int k = 0; k < n->call_count && !bad; k++) {
                if (site->calls[k].state != JIT_CALL_NATIVE) continue;
                BxCallNode *kid = n->kids[k];
                if (!kid) { bad = 1; break; }
                /* A kid that is still visiting (an ancestor) gets its
                   native entry filled in by graph_finalize(). */
                if (kid->func) n->edges[k].fn = kid->func->fn;
                n->edges[k].callees = (kid->func && kid->call_count > 0)
                                          ? &kid->table : NULL;
            }
            if (!bad) {
                /* A6: remember each inlined leaf call's identity (name and
                   resolved body AST/chunk) so node_valid can re-check that
                   the name still resolves to the same function on every
                   entry, exactly like loop sites (jit_site_calls_valid). */
                for (int k = 0; k < n->call_count; k++) {
                    /* JIT_CALL_FOREIGN: remember the call name and the
                       FfiFunc* identity so node_valid can re-check that the
                       name still resolves to the same bound foreign function
                       on every entry. */
                    if (site->calls[k].state == JIT_CALL_FOREIGN) {
                        if (!n->names[k]) {
                            n->names[k] = strdup(site->names +
                                                 site->calls[k].name_off);
                            if (!n->names[k]) { bad = 1; break; }
                        }
                        n->ffi_ptrs[k] = site->calls[k].ffi_ptr;
                        continue;
                    }
                    if (site->calls[k].state != JIT_CALL_INLINED) continue;
                    if (!n->names[k]) {
                        n->names[k] = strdup(site->names +
                                             site->calls[k].name_off);
                        if (!n->names[k]) { bad = 1; break; }
                    }
                    n->inl_body[k]  = site->calls[k].fn_body;
                    n->inl_chunk[k] = site->calls[k].fn_chunk;
                }
            }
            if (!bad) {
                n->state = 2;
                done = 1;
                break;
            }
            n->func = NULL;
            jit_func_unref(f);
        }
        /* Failed attempt: drop the callee nodes it created. */
        graph_rollback(g, attempt_mark);
        for (int k = 0; k < n->call_count; k++) {
            free(n->names[k]);
            n->names[k] = NULL;
            n->kids[k]  = NULL;
            if (n->inl_body) { n->inl_body[k] = NULL; n->inl_chunk[k] = NULL; }
            if (n->ffi_ptrs) n->ffi_ptrs[k] = NULL;
        }
    }
    if (done || phase > 0 || !any_inlined) break;
    /* A6 fallback: the inline expansion made the body untypable or
       uncompilable for this signature (e.g. a bool argument), or a failed
       attempt left nothing to do.  Rebuild the site from the AST with every
       call as a native call and run the ordinary call-graph pass once. */
    phase = 1;
    any_inlined = 0;
    jit_site_free(site);
    free(tags);
    site = jit_site_build_func(fn, NULL, NULL);
    tags = site ? (uint16_t *)malloc((size_t)site->op_count *
                                     sizeof(uint16_t)) : NULL;
    if (!site || !tags) break;
    for (int i = 0; i < argc; i++)
        params[i].name = jit_site_var_name(site, i);
    for (int i = argc; i < site->var_count; i++)
        if (jit_site_var_is_captured(site, i))
            params[i].name = jit_site_var_name(site, i);
    /* Native JIT FFI: the fresh all-native site still converts foreign
       bindings to direct C calls (records stay JIT_CALL_NATIVE otherwise). */
    if (site->call_count > 0)
        jit_site_prepare_foreign_calls(site, lookup_env);
    }

    free(tags);
    jit_site_free(site);
    if (!done) {
        /* n is the last node: every node created after it was rolled back. */
        g->nodes[--g->node_count] = NULL;
        g->cap_total = n->cap_base;
        node_free(n);
        return 0;
    }
    *out_node = n;
    *out_ret  = n->ret_type;
    return 1;
}

/* Fill the native entry of every edge now that every node is compiled
   (mutual recursion: a child's edge to its visiting ancestor is completed
   only after the ancestor has compiled). */
static int graph_finalize(BxCallGraph *g) {
    for (int i = 0; i < g->node_count; i++) {
        BxCallNode *n = g->nodes[i];
        if (!n->pseudo && !n->func) return 0;
        n->valid_stamp = 0;
    }
    g->stamp = 0;
    for (int i = 0; i < g->node_count; i++) {
        BxCallNode *n = g->nodes[i];
        for (int k = 0; k < n->call_count; k++) {
            BxCallNode *kid = n->kids[k];
            if (!kid) continue;
            if (!kid->func) return 0;
            n->edges[k].fn = kid->func->fn;
            n->edges[k].callees = kid->call_count > 0 ? &kid->table : NULL;
        }
    }
    return 1;
}

/* ── Public entry points ───────────────────────────────────────────────────── */

int bx_call_graph_build_func(const ASTNode *fn, const void *chunk,
                             Env *closure_env, Env *caller_env,
                             const uint8_t *arg_types, int argc,
                             JitFunc **out_func, BxCallGraph **out_graph) {
    if (out_func) *out_func = NULL;
    if (out_graph) *out_graph = NULL;
    if (!fn || !arg_types || !out_func || !out_graph) return 0;
    Env *lookup = closure_env ? closure_env : caller_env;
    if (!lookup) return 0;
    BxCallGraph *g = (BxCallGraph *)calloc(1, sizeof(BxCallGraph));
    if (!g) return 0;
    BxCallNode *root = NULL;
    int rt = -1;
    if (!node_build(g, fn, chunk, closure_env, lookup, arg_types, argc,
                    &root, &rt) ||
        !root || root != g->nodes[0] || !graph_finalize(g)) {
        bx_call_graph_free(g);
        return 0;
    }
    /* root->func stays owned by the node (and the graph). */
    *out_func  = root->func;
    *out_graph = g;
    return 1;
}

/* Item 9c M4 follow-up: the capture snapshot is filled once per native
   loop entry (bx_call_graph_fill_captures in jit_loop_runner.c), so a
   native callee reads the value a captured global had when the loop
   started.  A loop body that assigns a non-local variable (JOP_ASSIGN on a
   name-resolved env slot) which is a capture of any node in the loop's
   call graph would make the callee observe the stale snapshot value for
   the rest of the loop while the VM sees every update, so such a loop
   declines to the VM.  Assignments to loop-body locals are native-only and
   cannot alias a capture; callees never assign to captures (the function
   type pass declines that).  Returns 1 when the loop writes a capture. */
static int loop_writes_graph_capture(const JitSite *site,
                                     const BxCallGraph *g) {
    for (int i = 0; i < site->op_count; i++) {
        const JitOp *op = &site->ops[i];
        if (op->family != JOP_ASSIGN) continue;
        int vi = op->a;
        if (vi < 0 || vi >= site->var_count) continue;
        if (jit_site_var_is_local(site, vi)) continue;
        const char *name = jit_site_var_name(site, vi);
        for (int k = 1; k < g->node_count; k++) {
            const BxCallNode *n = g->nodes[k];
            for (int c = 0; c < n->cap_count; c++)
                if (strcmp(n->cap_names[c], name) == 0) return 1;
        }
    }
    return 0;
}

int bx_call_graph_build_loop(const JitSite *site, const JitMathParam *params,
                             int param_count, Env *env,
                             JitLoop **out_loop, BxCallGraph **out_graph) {
    if (out_loop) *out_loop = NULL;
    if (out_graph) *out_graph = NULL;
    if (!site || !params || !env || !out_loop || !out_graph) return 0;
    if (site->call_count > JIT_MAX_CALL_SITES) return 0;
    BxCallGraph *g = (BxCallGraph *)calloc(1, sizeof(BxCallGraph));
    if (!g) return 0;
    BxCallNode *root = (BxCallNode *)calloc(1, sizeof(BxCallNode));
    if (!root) { free(g); return 0; }
    root->pseudo     = 1;
    root->state      = 2;
    root->call_count = site->call_count;
    root->table.count = root->call_count;
    if (root->call_count > 0) {
        root->kids  = (BxCallNode **)calloc((size_t)root->call_count,
                                            sizeof(BxCallNode *));
        root->names = (char **)calloc((size_t)root->call_count,
                                      sizeof(char *));
        root->edges = (BxFuncCallEdge *)calloc((size_t)root->call_count,
                                               sizeof(BxFuncCallEdge));
        root->ffi_ptrs = (const void **)calloc((size_t)root->call_count,
                                               sizeof(const void *));
        if (!root->kids || !root->names || !root->edges || !root->ffi_ptrs) {
            node_free(root);
            free(g);
            return 0;
        }
        root->table.edges = root->edges;
    }
    g->nodes[g->node_count++] = root;

    NodeResolve rc;
    rc.g = g; rc.node = root; rc.env = env; rc.site = site; rc.ok = 1;
    JitLoop *l = jit_loop_compile_site_calls(site, params, param_count,
                                             node_resolve_cb, &rc);
    if (!l || !rc.ok) {
        if (l) jit_loop_free(l);
        bx_call_graph_free(g);
        return 0;
    }
    /* Native JIT FFI: record each direct foreign call's name and FfiFunc*
       identity on the pseudo root so node_valid re-verifies the binding. */
    for (int k = 0; k < root->call_count; k++) {
        if (site->calls[k].state != JIT_CALL_FOREIGN) continue;
        if (!root->names[k]) {
            root->names[k] = strdup(site->names + site->calls[k].name_off);
            if (!root->names[k]) {
                jit_loop_free(l);
                bx_call_graph_free(g);
                return 0;
            }
        }
        root->ffi_ptrs[k] = site->calls[k].ffi_ptr;
    }
    if (!graph_finalize(g)) {
        jit_loop_free(l);
        bx_call_graph_free(g);
        return 0;
    }
    /* The capture snapshot is read-only for the whole native loop; a loop
       body that writes a global captured by one of its native callees would
       leave the callee with the loop-entry value.  Decline to the VM. */
    if (loop_writes_graph_capture(site, g)) {
        jit_loop_free(l);
        bx_call_graph_free(g);
        return 0;
    }
    *out_loop  = l;
    *out_graph = g;
    return 1;
}

const BxFuncCallTable *bx_call_graph_root_table(const BxCallGraph *g) {
    if (!g || g->node_count <= 0) return NULL;
    return &g->nodes[0]->table;
}

int bx_call_graph_capture_count(const BxCallGraph *g) {
    return g ? g->cap_total : 0;
}

int bx_call_graph_fill_captures(const BxCallGraph *g, uint64_t *bits,
                                int *bad) {
    if (bad) *bad = JIT_DECLINE_NONE;
    if (!g || g->cap_total <= 0) return 1;
    for (int i = 0; i < g->node_count; i++) {
        BxCallNode *n = g->nodes[i];
        if (n->pseudo || n->cap_count <= 0) continue;
        for (int k = 0; k < n->cap_count; k++) {
            BloomValue *cv = env_get_ptr(n->lookup_env, n->cap_names[k]);
            if (!cv) {
                if (bad) *bad = JIT_DECLINE_MISSING_VAR;
                return 0;
            }
            int code = (int)((n->capsig >> (2 * k)) & 3u);
            uint64_t b;
            if (code == 0 && cv->type == VAL_INT)   b = (uint64_t)cv->i;
            else if (code == 1 && cv->type == VAL_FLOAT)
                memcpy(&b, &cv->f, sizeof(uint64_t));
            else if (code == 2 && cv->type == VAL_BOOL) b = cv->b ? 1 : 0;
            else {
                if (bad) *bad = JIT_DECLINE_VALUE_TYPE;
                return 0;
            }
            bits[n->cap_base + k] = b;
        }
    }
    return 1;
}

/* ── Per-entry validation ──────────────────────────────────────────────────── */

static int node_valid(BxCallNode *n, Env *env, uint32_t stamp) {
    if (!env) return 0;
    if (!n->pseudo && n->lookup_env != env) return 0;
    if (n->valid_stamp == stamp) return 1;
    n->valid_stamp = stamp;
    for (int k = 0; k < n->call_count; k++) {
        BxCallNode *kid = n->kids[k];
        const char *name = n->names[k];
        if (!kid) {
            /* Native JIT FFI: a direct foreign call (no callee node).  The
               name must still resolve in this body's env to the very same
               bound foreign function (same FfiFunc*); a reassigned or
               shadowed callee falls back to the VM for this entry. */
            if (n->ffi_ptrs && n->ffi_ptrs[k]) {
                if (!name) return 0;
                BloomValue *slot = env_get_ptr(env, name);
                if (!slot || !ffi_is_foreign(slot)) return 0;
                if (ffi_foreign_ptr(slot) != n->ffi_ptrs[k]) return 0;
                continue;
            }
            /* A6: an inlined leaf call (no callee node).  The name must
               still resolve in this body's env to the same function value
               (body AST and chunk) the body was expanded from; otherwise
               this entry falls back to the VM so the runtime call
               semantics are never bypassed. */
            if (!n->inl_body || !n->inl_body[k]) continue;  /* unused record */
            if (!name) return 0;
            BloomValue *slot = env_get_ptr(env, name);
            if (!slot || slot->type != VAL_FUNC) return 0;
            if ((const void *)slot->func.body != n->inl_body[k]) return 0;
            if ((const void *)slot->func.chunk != n->inl_chunk[k]) return 0;
            continue;
        }
        if (!name) return 0;
        BloomValue *slot = env_get_ptr(env, name);
        if (!slot || slot->type != VAL_FUNC) return 0;
        if ((const void *)slot->func.body != (const void *)kid->fn_ast)
            return 0;
        if ((const void *)slot->func.chunk != kid->chunk) return 0;
        if (slot->func.closure_env != kid->closure_env) return 0;
        Env *child_env = kid->closure_env ? kid->closure_env : env;
        if (!node_valid(kid, child_env, stamp)) return 0;
    }
    return 1;
}

int bx_call_graph_valid(BxCallGraph *g, Env *root_env) {
    if (!g || g->node_count <= 0) return 1;
    if (!root_env) return 0;
    uint32_t st = g->stamp + 1;
    if (st == 0) {
        for (int i = 0; i < g->node_count; i++) g->nodes[i]->valid_stamp = 0;
        st = 1;
    }
    g->stamp = st;
    return node_valid(g->nodes[0], root_env, st);
}
