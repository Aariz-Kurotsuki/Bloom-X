/*
 * bloomx/jit/jit_loop_runner.c — see jit_loop_runner.h for the contract.
 *
 * The runner owns a JitSite descriptor for the whole loop (built once at
 * compile time; no AST clone) and one cached native specialization per
 * observed type signature (<= 8).
 *
 * Slot resolution mirrors jit_runner.c: compiler (depth, ordinal) hints are
 * validated against the live env chain and fall back to the direct-slot
 * cache / name search.  A native loop keeps all values in its own frame and
 * writes them back into those same env slots before it returns (normal exit
 * or error), so no VM or runner cache can ever observe a half-updated env:
 * the handler runs to completion (or raises) before the VM dispatches
 * another instruction.
 */

#include "jit_loop_runner.h"
#include "jit_math.h"
#include "jit_callgraph.h"
#include "jit_diag.h"
#include "../value.h"
#include "../vm.h"          /* FRAMES_MAX */
#include "../error.h"       /* ErrorGuard, error_rethrow (J1 abort cleanup) */

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOOP_RUNNER_MAX_VARS   JIT_MAX_PARAMS
#define LOOP_RUNNER_MAX_SPECS  8
#define LOOP_RUNNER_ERR_LEN    128

/* Mirrors ENV_STATE_LIVE in env.c (not exposed in env.h). */
#define LOOP_RUNNER_SLOT_LIVE  1

/* Exact specialization key: one kind byte per site variable.
   0 int, 1 float, 2 list<int>, 3 list<float>, 4 bool, 5 str; loop-body
   locals are always 0 (their types come from the type pass). */
typedef struct {
    uint8_t  kinds[LOOP_RUNNER_MAX_VARS];
    JitLoop *loop;             /* NULL = unsupported for this signature */
    BxCallGraph *graph;        /* item 9c M2: owned call graph when the loop
                                  site has JIT_CALL_NATIVE records, else
                                  NULL */
    uint64_t stamp;            /* last use; smallest stamp is evicted (LRU) */
} LoopSpec;

struct JitLoopRunner {
    JitSite *site;             /* owned descriptor (no AST pointers) */

    LoopSpec specs[LOOP_RUNNER_MAX_SPECS];
    int      spec_count;
    uint64_t lru_clock;
    int      last_valid;
    uint8_t  last_kinds[LOOP_RUNNER_MAX_VARS];
    LoopSpec *last_spec;
    int      has_native;       /* site has JIT_CALL_NATIVE records (M2) */

    /* Direct-slot cache: one entry per variable. */
    int      cache_valid;
    struct {
        Env        *env;
        char      **keys;
        BloomValue *values;
        char       *key_ptr;
        int         capacity;
        int         idx;
    } cache[LOOP_RUNNER_MAX_VARS];

    char err[LOOP_RUNNER_ERR_LEN];
    int  err_line;
    int  err_col;
    int  last_was_jit;
    /* Item 9b: user-function call expansion state for this site.
       0 = not resolved yet, 1 = inlined (ops appended, callees verified),
       2 = declined (some call is not a pure translatable function). */
    int  calls_state;
};

/* Count a runtime decline against this site's source position. */
static void loop_runner_decline(const JitLoopRunner *r, JitDeclineReason why) {
    const JitOp *root = &r->site->ops[r->site->root];
    jit_decline_record(r->site->kind, root->line, root->col, why);
}

/* ── Diagnostics counters ──────────────────────────────────────────────────── */

static BX_TLS unsigned long g_loop_entries;
static BX_TLS unsigned long g_loop_native;
static BX_TLS unsigned long g_loop_errors;
static BX_TLS unsigned long g_loop_fallback;
static BX_TLS unsigned long g_loop_compiled;
static BX_TLS int g_loop_stats_env;

/* A2: block-site counters (kept separate so loop stats and an existing
   script's loop-jit line are unchanged by top-level if blocks). */
static BX_TLS unsigned long g_block_entries;
static BX_TLS unsigned long g_block_native;
static BX_TLS unsigned long g_block_errors;
static BX_TLS unsigned long g_block_fallback;
static BX_TLS unsigned long g_block_compiled;
static BX_TLS int g_block_stats_env;

static void loop_stats_dump(void) {
    if (!g_loop_stats_env) return;
    fprintf(stderr,
            "loop-jit: entries=%lu native=%lu errors=%lu fallback=%lu compiled=%lu\n",
            g_loop_entries, g_loop_native, g_loop_errors,
            g_loop_fallback, g_loop_compiled);
}

static void block_stats_dump(void) {
    if (!g_block_stats_env) return;
    fprintf(stderr,
            "block-jit: entries=%lu native=%lu errors=%lu fallback=%lu compiled=%lu\n",
            g_block_entries, g_block_native, g_block_errors,
            g_block_fallback, g_block_compiled);
}

__attribute__((constructor)) static void loop_stats_init(void) {
    const char *s = getenv("BLOOMX_JIT_LOOP_STATS");
    if (s && s[0] && strcmp(s, "0") != 0) {
        g_loop_stats_env = 1;
        atexit(loop_stats_dump);
    }
    const char *bs = getenv("BLOOMX_JIT_BLOCK_STATS");
    if (bs && bs[0] && strcmp(bs, "0") != 0) {
        g_block_stats_env = 1;
        atexit(block_stats_dump);
    }
}

void jit_loop_runner_stats(unsigned long *entries, unsigned long *native,
                           unsigned long *errors, unsigned long *fallback,
                           unsigned long *compiled) {
    if (entries)  *entries  = g_loop_entries;
    if (native)   *native   = g_loop_native;
    if (errors)   *errors   = g_loop_errors;
    if (fallback) *fallback = g_loop_fallback;
    if (compiled) *compiled = g_loop_compiled;
}

void jit_block_runner_stats(unsigned long *entries, unsigned long *native,
                            unsigned long *errors, unsigned long *fallback,
                            unsigned long *compiled) {
    if (entries)  *entries  = g_block_entries;
    if (native)   *native   = g_block_native;
    if (errors)   *errors   = g_block_errors;
    if (fallback) *fallback = g_block_fallback;
    if (compiled) *compiled = g_block_compiled;
}

/* ── Lifecycle ─────────────────────────────────────────────────────────────── */

static JitLoopRunner *runner_from_site(JitSite *site) {
    if (!site) return NULL;
    JitLoopRunner *r = (JitLoopRunner *)calloc(1, sizeof(JitLoopRunner));
    if (!r) {
        jit_site_free(site);
        return NULL;
    }
    r->site = site;
    return r;
}

JitLoopRunner *jit_loop_runner_new_ex(const ASTNode *loop, JitResolveFn resolve,
                                      void *ctx) {
    if (!loop || (loop->type != NODE_LOOP_WHILE && loop->type != NODE_LOOP_TIMES &&
                  loop->type != NODE_LOOP_EACH) ||
        loop->child_count != 2)
        return NULL;
    if (loop->throttle) return NULL;      /* @throttle has VM-visible sleeps */

    return runner_from_site(jit_site_build(loop, JIT_SITE_LOOP, resolve, ctx));
}

/* A2 (B3): a top-level if/elif/else block runner. */
JitLoopRunner *jit_block_runner_new_ex(const ASTNode *if_node,
                                       JitResolveFn resolve, void *ctx) {
    if (!if_node || if_node->type != NODE_IF || if_node->child_count < 2)
        return NULL;
    return runner_from_site(jit_site_build(if_node, JIT_SITE_BLOCK,
                                           resolve, ctx));
}

JitLoopRunner *jit_loop_runner_new(const ASTNode *loop) {
    return jit_loop_runner_new_ex(loop, NULL, NULL);
}

static void loop_spec_free(LoopSpec *sp) {
    if (sp->loop) jit_loop_free(sp->loop);
    if (sp->graph) bx_call_graph_free(sp->graph);
    sp->loop = NULL;
    sp->graph = NULL;
}

void jit_loop_runner_free(JitLoopRunner *r) {
    if (!r) return;
    for (int i = 0; i < r->spec_count; i++) loop_spec_free(&r->specs[i]);
    jit_site_free(r->site);
    free(r);
}

/* ── Specialization lookup ─────────────────────────────────────────────────── */

/* Compile one specialization.  Inline-only loops (no native call records)
   use the 9b path unchanged; a loop with native calls gets its call graph
   from the live env: the graph's root pseudo node carries the loop's edge
   table, and every native call record calls the callee's compiled entry
   from it.  The returned loop does NOT own the graph (the spec does). */
static JitLoop *compile_loop_spec(JitLoopRunner *r, const JitMathParam *params,
                                  Env *env, BxCallGraph **out_graph) {
    *out_graph = NULL;
    if (!r->has_native)
        return jit_loop_compile_site(r->site, params, r->site->var_count);
    if (!env) return NULL;
    JitLoop *l = NULL;
    BxCallGraph *g = NULL;
    if (!bx_call_graph_build_loop(r->site, params, r->site->var_count, env,
                                  &l, &g))
        return NULL;
    *out_graph = g;
    return l;
}

static LoopSpec *get_loop_spec(JitLoopRunner *r, const uint8_t *kinds,
                               const JitMathParam *params, Env *env) {
    int vc = r->site->var_count;
    if (r->last_valid && memcmp(r->last_kinds, kinds, (size_t)vc) == 0) {
        if (!r->last_spec->loop) loop_runner_decline(r, JIT_DECLINE_SPEC);
        return r->last_spec;                       /* NULL loop = fallback */
    }
    for (int i = 0; i < r->spec_count; i++)
        if (memcmp(r->specs[i].kinds, kinds, (size_t)vc) == 0) {
            r->specs[i].stamp = ++r->lru_clock;
            r->last_valid = 1;
            memcpy(r->last_kinds, kinds, (size_t)vc);
            r->last_spec = &r->specs[i];
            if (!r->last_spec->loop) loop_runner_decline(r, JIT_DECLINE_SPEC);
            return r->last_spec;
        }

    BxCallGraph *graph = NULL;
    JitLoop *l = compile_loop_spec(r, params, env, &graph);
    if (l) {
        if (r->site->kind == JIT_SITE_BLOCK) g_block_compiled++;
        else g_loop_compiled++;
    } else {
        loop_runner_decline(r, JIT_DECLINE_SPEC);
    }
    int slot;
    if (r->spec_count < LOOP_RUNNER_MAX_SPECS) {
        slot = r->spec_count++;
    } else {
        /* Cache is full: recycle the least recently used specialization so
           alternating signatures never fall back permanently. */
        slot = 0;
        for (int i = 1; i < r->spec_count; i++)
            if (r->specs[i].stamp < r->specs[slot].stamp) slot = i;
        loop_spec_free(&r->specs[slot]);
    }
    memset(r->specs[slot].kinds, 0, sizeof(r->specs[slot].kinds));
    memcpy(r->specs[slot].kinds, kinds, (size_t)vc);
    r->specs[slot].loop = l;
    r->specs[slot].graph = graph;
    r->specs[slot].stamp = ++r->lru_clock;
    r->last_valid = 1;
    memcpy(r->last_kinds, kinds, (size_t)vc);
    r->last_spec = &r->specs[slot];
    return r->last_spec;
}

/* ── Slot resolution ───────────────────────────────────────────────────────── */

static BloomValue *loop_hint_probe(Env *env, const JitVar *v, const char *name) {
    if (v->depth == JIT_VAR_NO_HINT) return NULL;
    Env *e = env;
    for (int d = 0; d < v->depth; d++) {
        if (!e) return NULL;
        /* Nearer runtime binding with the same name shadows the hinted slot
           (a try body binds its `letx` names in the enclosing real scope). */
        if (env_has_local(e, name)) return NULL;
        e = e->parent;
    }
    if (!e || !e->order || v->ordinal >= e->order_count) return NULL;
    int hs = e->order[v->ordinal];
    if (hs < 0 || hs >= e->capacity) return NULL;
    if (e->states[hs] != LOOP_RUNNER_SLOT_LIVE || !e->keys[hs]) return NULL;
    if (strcmp(e->keys[hs], name) != 0) return NULL;
    return &e->values[hs];
}

static void loop_cache_drop(JitLoopRunner *r) {
    r->cache_valid = 0;
}

static BloomValue *loop_cache_probe(JitLoopRunner *r, int i, Env **chain, int len) {
    Env *e = r->cache[i].env;
    int on_chain = 0, at = -1;
    for (int k = 0; k < len; k++)
        if (chain[k] == e) { on_chain = 1; at = k; break; }
    if (!on_chain) return NULL;
    /* Shadowing check, same as loop_hint_probe: a nearer env holding the
       name means the cached outer slot is no longer what lookup finds. */
    if (!jit_site_var_is_local(r->site, i)) {
        const char *nm = jit_site_var_name(r->site, i);
        for (int k = 0; k < at; k++)
            if (env_has_local(chain[k], nm)) return NULL;
    }
    if (r->cache[i].keys != e->keys || r->cache[i].values != e->values ||
        r->cache[i].capacity != e->capacity) return NULL;
    int idx = r->cache[i].idx;
    if (idx < 0 || idx >= e->capacity) return NULL;
    if (e->states[idx] != LOOP_RUNNER_SLOT_LIVE) return NULL;
    char *key = e->keys[idx];
    if (key != r->cache[i].key_ptr) return NULL;
    if (strcmp(key, jit_site_var_name(r->site, i)) != 0) return NULL;
    return &e->values[idx];
}

static int loop_cache_build(JitLoopRunner *r, Env *env) {
    r->cache_valid = 0;
    for (int i = 0; i < r->site->var_count; i++) {
        /* Item 4: loop-body locals live only in the native frame. */
        if (jit_site_var_is_local(r->site, i)) continue;
        const char *name = jit_site_var_name(r->site, i);
        Env *e = env;
        int found = 0;
        while (e && !found) {
            int idx = env_find_slot_local(e, name);
            if (idx >= 0) {
                r->cache[i].env = e;
                r->cache[i].keys = e->keys;
                r->cache[i].values = e->values;
                r->cache[i].capacity = e->capacity;
                r->cache[i].idx = idx;
                r->cache[i].key_ptr = e->keys[idx];
                found = 1;
            }
            e = e->parent;
        }
        if (!found) return 0;
    }
    r->cache_valid = 1;
    return 1;
}

/* Refresh the site's slot hints from the direct-slot cache that just
   validated, so a stale or missing hint is not re-probed and failed on
   every entry.  Hints are validated on every entry, so this is safe. */
static void loop_hints_from_cache(JitLoopRunner *r, Env *env) {
    for (int i = 0; i < r->site->var_count; i++) {
        if (jit_site_var_is_local(r->site, i)) continue;
        Env *e = r->cache[i].env;
        int depth = 0;
        Env *p = env;
        while (p && p != e && depth < JIT_VAR_NO_HINT) {
            p = p->parent;
            depth++;
        }
        if (p != e || depth >= JIT_VAR_NO_HINT) continue;
        int ord = -1;
        for (int k = 0; k < e->order_count; k++)
            if (e->order[k] == r->cache[i].idx) { ord = k; break; }
        if (ord < 0 || ord >= JIT_VAR_NO_HINT) continue;
        r->site->vars[i].depth = (uint8_t)depth;
        r->site->vars[i].ordinal = (uint8_t)ord;
    }
}

static int loop_resolve_slots(JitLoopRunner *r, Env *env, BloomValue **slots) {
    int vc = r->site->var_count;

    /* Item 4: loop-body locals are skipped everywhere here — they have no
       env slot; their slots[i] stay NULL (the generated code never reads the
       slot pointer for them, and writeback skips them). */
    int any_param = 0;
    int all_hints = 1;
    for (int i = 0; i < vc; i++) {
        if (jit_site_var_is_local(r->site, i)) { slots[i] = NULL; continue; }
        any_param = 1;
        if (r->site->vars[i].depth == JIT_VAR_NO_HINT) all_hints = 0;
    }
    if (!any_param) return 0;                  /* nothing to resolve */
    if (all_hints) {
        int hit = 1;
        for (int i = 0; i < vc; i++) {
            if (jit_site_var_is_local(r->site, i)) continue;
            slots[i] = loop_hint_probe(env, &r->site->vars[i],
                                       jit_site_var_name(r->site, i));
            if (!slots[i]) { hit = 0; break; }
        }
        if (hit) return 0;
    }

    if (r->cache_valid) {
        Env *chain[64];
        int len = 0;
        for (Env *e = env; e && len < 64; e = e->parent) chain[len++] = e;
        int hit = 1;
        for (int i = 0; i < vc; i++) {
            if (jit_site_var_is_local(r->site, i)) continue;
            slots[i] = loop_cache_probe(r, i, chain, len);
            if (!slots[i]) { hit = 0; break; }
        }
        if (hit) {
            loop_hints_from_cache(r, env);
            return 0;
        }
        loop_cache_drop(r);
    }

    if (loop_cache_build(r, env)) {
        for (int i = 0; i < vc; i++) {
            if (jit_site_var_is_local(r->site, i)) continue;
            slots[i] = &r->cache[i].env->values[r->cache[i].idx];
        }
        loop_hints_from_cache(r, env);
        return 0;
    }

    for (int i = 0; i < vc; i++) {
        if (jit_site_var_is_local(r->site, i)) continue;
        slots[i] = env_get_ptr(env, jit_site_var_name(r->site, i));
        if (!slots[i]) return -1;
    }
    return 0;
}

/* ── Evaluation ────────────────────────────────────────────────────────────── */

BX_JIT_NOINLINE
int jit_loop_runner_eval(JitLoopRunner *r, Env *env, int frame_count) {
    if (!r || !env) return JIT_RUN_FALLBACK;
    r->last_was_jit = 0;
    int is_block = r->site->kind == JIT_SITE_BLOCK;
    unsigned long *pc_entries  = is_block ? &g_block_entries  : &g_loop_entries;
    unsigned long *pc_native   = is_block ? &g_block_native   : &g_loop_native;
    unsigned long *pc_errors   = is_block ? &g_block_errors   : &g_loop_errors;
    unsigned long *pc_fallback = is_block ? &g_block_fallback : &g_loop_fallback;
    (*pc_entries)++;
    if (!g_bx_jit_fastpath) {
        loop_runner_decline(r, JIT_DECLINE_FASTPATH_OFF);
        (*pc_fallback)++;
        return JIT_RUN_FALLBACK;
    }

    /* ── JIT loop-body batch, item 9b + item 9c M2: user-function calls ──
       Callee bodies are only available at run time (functions can come from
       modules imported at run time, e.g. min/max from stdlib/math.bx), so
       the first entry resolves each call name in the live env:
       jit_site_prepare_calls inlines the body when it is translatable
       (JIT_CALL_INLINED) and otherwise records a native call
       (JIT_CALL_NATIVE, compiled through this loop's call graph).  If a call
       can be neither inlined nor called natively the loop falls back to the
       VM forever.  Every later entry re-verifies that each name still
       resolves to the same function value (same body AST and chunk); a
       reassigned or shadowed callee falls back to the VM for that entry, so
       the runtime call semantics are never bypassed. */
    if (r->site->call_count > 0) {
        if (r->calls_state == 0)
            r->calls_state = jit_site_prepare_calls(r->site, env) ? 1 : 2;
        if (r->calls_state != 1 || !jit_site_calls_valid(r->site, env)) {
            loop_runner_decline(r, JIT_DECLINE_SHAPE);
            (*pc_fallback)++;
            return JIT_RUN_FALLBACK;
        }
    }

    int vc = r->site->var_count;
    JitMathParam params[LOOP_RUNNER_MAX_VARS];
    BloomValue  *slots[LOOP_RUNNER_MAX_VARS];
    uint8_t      kinds[LOOP_RUNNER_MAX_VARS];
    memset(kinds, 0, sizeof(kinds));

    if (loop_resolve_slots(r, env, slots) != 0) {
        loop_runner_decline(r, JIT_DECLINE_MISSING_VAR);
        (*pc_fallback)++;
        return JIT_RUN_FALLBACK;               /* VM reports undefined etc. */
    }

    for (int i = 0; i < vc; i++) {
        params[i].name = jit_site_var_name(r->site, i);
        params[i].is_float = 0;
        params[i].is_bool = 0;
        params[i].list_elem = 0;
        params[i].is_str = 0;
        params[i].is_handle = 0;
        /* Item 4: a loop-body `letx` local is a dummy parameter entry — its
           type comes from its initializer in the type pass, not from the
           env, and it contributes no signature bits. */
        if (jit_site_var_is_local(r->site, i)) {
            slots[i] = NULL;
            continue;
        }
        BloomValue *slot = slots[i];
        if (slot->type == VAL_INT) {
            /* kind 0 (no sig bits) */
        } else if (slot->type == VAL_FLOAT) {
            params[i].is_float = 1;
            kinds[i] = 1;
        } else if (slot->type == VAL_BOOL && is_block) {
            /* A2: block sites accept bool variables (block sites only;
               loop sites keep their int/float/list signatures). */
            params[i].is_bool = 1;
            kinds[i] = 4;
        } else if (slot->type == VAL_LIST && !is_block) {
            /* ── JIT loop-body batch, item 3: list variable ──
               The specialization fixes one element type, so the list is
               accepted only when every element is an int (kind 2) or every
               element is a float (kind 3).  An empty, mixed or other-typed
               list falls back to the VM (which raises the exact error, or
               simply runs a loop with no elements to index).  The loop body
               cannot assign to a list variable or call anything, so this
               scan stays valid for the whole native loop. */
            int lk = 0;
            for (int k = 0; k < slot->list.len; k++) {
                ValueType t = slot->list.items[k].type;
                int cur = (t == VAL_INT) ? 1 : (t == VAL_FLOAT) ? 2 : -1;
                if (cur < 0) { lk = -1; break; }
                if (lk == 0) lk = cur;
                else if (lk != cur) { lk = -1; break; }
            }
            if (lk < 0) {
                loop_runner_decline(r, JIT_DECLINE_VALUE_TYPE);
                (*pc_fallback)++;
                return JIT_RUN_FALLBACK;       /* VM raises type errors etc. */
            }
            if (lk == 0) {
                /* Phase 3: an empty list is accepted as push-only
                   (list_elem 3, kind 7).  The type pass rejects every read,
                   index, len or value use of it, so only native list.push
                   statements can touch it and no element type is assumed. */
                params[i].list_elem = 3;
                kinds[i] = 7;
            } else {
                params[i].list_elem = lk;
                kinds[i] = (uint8_t)(lk + 1);
            }
        } else if (slot->type == VAL_STR && !is_block) {
            /* Gate 4: a read-only outer `str` parameter (loop sites only;
               kinds[i] carries the classification).  The loop frame borrows
               the string pointer; writeback skips it and the exit sweep
               never releases it. */
            params[i].is_str = 1;
            kinds[i] = 5;
        } else if (slot->type == VAL_HANDLE && !is_block) {
            /* Gate 3a handle lift: a read-only outer `handle` parameter
               (loop sites only).  The frame slot holds the opaque token;
               writeback skips it, the exit sweep never releases it, and
               native code only consumes it as a foreign handle argument. */
            params[i].is_handle = 1;
            kinds[i] = 6;
        } else {
            loop_runner_decline(r, JIT_DECLINE_VALUE_TYPE);
            (*pc_fallback)++;
            return JIT_RUN_FALLBACK;           /* VM raises type errors etc. */
        }
    }

    /* Call records become native-call records at the first entry
       (jit_site_prepare_calls above), so the native-call question is asked
       here, not at runner construction. */
    r->has_native = 0;
    for (int c = 0; c < r->site->call_count; c++)
        if (r->site->calls[c].state == JIT_CALL_NATIVE ||
            r->site->calls[c].state == JIT_CALL_FOREIGN) r->has_native = 1;
    LoopSpec *sp = get_loop_spec(r, kinds, params, env);
    JitLoop *l = sp ? sp->loop : NULL;
    if (!l) {
        (*pc_fallback)++;
        return JIT_RUN_FALLBACK;
    }
    /* M2: validate the loop's call graph against the live env before any
       native code runs (same callee functions and lookup envs as when the
       graph was built); a reassigned/shadowed callee falls back to the VM. */
    if (sp->graph && !bx_call_graph_valid(sp->graph, env)) {
        loop_runner_decline(r, JIT_DECLINE_SHAPE);
        (*pc_fallback)++;
        return JIT_RUN_FALLBACK;
    }
    /* Item 9c (M4): native callees of a loop may read captured globals; one
       read-only snapshot for the whole call, type-guarded against what each
       call-graph node was compiled for (same rules as the function hook). */
    uint64_t capbits[JIT_MAX_CAPTURES];
    int cap_total = 0;
    if (sp->graph) {
        cap_total = bx_call_graph_capture_count(sp->graph);
        if (cap_total > 0) {
            int cbad = JIT_DECLINE_NONE;
            memset(capbits, 0, sizeof(capbits));
            if (!bx_call_graph_fill_captures(sp->graph, capbits, &cbad)) {
                loop_runner_decline(r, cbad);
                (*pc_fallback)++;
                return JIT_RUN_FALLBACK;
            }
        }
    }

    JitMathErr e = { NULL, 0, 0 };
    long long status = 0;
    /* M2: caller context for native calls made by the loop.  The loop runs
       in the current VM frame (frame_count), so a callee may be entered
       while frame_count < FRAMES_MAX — the depth guard inside the native
       call checks depth_left > 0 and errors at the call site otherwise. */
    BxNativeCtx lctx;
    memset(&lctx, 0, sizeof(lctx));
    lctx.depth_left = (long long)FRAMES_MAX - (long long)frame_count;
    if (lctx.depth_left < 0) lctx.depth_left = 0;
    lctx.callees = (sp->graph && l->native_calls)
                       ? bx_call_graph_root_table(sp->graph) : NULL;
    lctx.captures = cap_total > 0 ? capbits : NULL;
    /* J1 (D5 for loop frames): the loop site registers its owned NSTR frame
       slots in lctx.cleanup.  If a memory-limit abort longjmps out of native
       code (skipping the frame's own release sweep), walk the registered
       slots, copy each live string pointer out of the now-dead native frame
       first (without calling anything), release the copies, free the list,
       and re-raise the same error.  Normal returns trim the list in the loop
       epilogue and free it here. */
    ErrorGuard cg;
    error_guard_push(&cg);
    if (setjmp(cg.jmp) != 0) {
        for (long long i = 0; i < lctx.cleanup_count; i++) {
            char **slot = lctx.cleanup[i];
            lctx.cleanup[i] = slot ? (char **)(void *)*slot : NULL;
        }
        for (long long i = 0; i < lctx.cleanup_count; i++) {
            char *str = (char *)(void *)lctx.cleanup[i];
            if (str) bx_str_release(str);
        }
        free(lctx.cleanup);
        lctx.cleanup = NULL;
        lctx.cleanup_count = 0;
        lctx.cleanup_cap = 0;
        error_guard_pop(&cg);
        error_rethrow();
    }
    int rc = l->fn((void **)slots, &e, &status, &lctx);
    error_guard_pop(&cg);
    free(lctx.cleanup);
    lctx.cleanup = NULL;
    lctx.cleanup_count = 0;
    lctx.cleanup_cap = 0;
    if (rc == 0) {
        r->last_was_jit = 1;
        (*pc_native)++;
        return JIT_RUN_OK;
    }
    if (rc == 1) {
        snprintf(r->err, sizeof(r->err), "%s", e.msg ? e.msg : "runtime error");
        r->err_line = (int)e.line;
        r->err_col = (int)e.col;
        (*pc_errors)++;
        return JIT_RUN_ERROR;
    }
    if (rc == 3) {
        /* Item 5: the loop ran `exit(code)` and the native code wrote the
           code through the status out-parameter.  The VM's OP_EXIT
           terminates the process right there (not catchable by try/catch,
           stdio flushed by exit, no loop variables observable) and the
           native loop performed no writeback, so exit() here is the exact
           VM behaviour.  Counted as native so the stats invariant
           entries == native + errors + fallback still holds. */
        r->last_was_jit = 1;
        (*pc_native)++;
        exit((int)status);
    }
    if (rc == 4) {
        /* P1: instance time limit fired in the native loop (or a native
           callee).  The VM call site raises the uncatchable limit error. */
        r->last_was_jit = 1;
        (*pc_native)++;
        return JIT_RUN_LIMIT;
    }
    /* rc == 2: deopt — the native code mutated nothing. */
    loop_runner_decline(r, JIT_DECLINE_DEOPT);
    (*pc_fallback)++;
    return JIT_RUN_FALLBACK;
}

const char *jit_loop_runner_error(const JitLoopRunner *r) {
    return r ? r->err : "";
}

int jit_loop_runner_error_line(const JitLoopRunner *r) {
    return r ? r->err_line : 0;
}

int jit_loop_runner_error_col(const JitLoopRunner *r) {
    return r ? r->err_col : 0;
}

int jit_loop_runner_var_count(const JitLoopRunner *r)  { return r ? r->site->var_count : 0; }
int jit_loop_runner_spec_count(const JitLoopRunner *r) { return r ? r->spec_count : 0; }
int jit_loop_runner_last_was_jit(const JitLoopRunner *r) { return r ? r->last_was_jit : 0; }
