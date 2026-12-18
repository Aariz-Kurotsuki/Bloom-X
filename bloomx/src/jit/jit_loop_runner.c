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
#include "jit_diag.h"
#include "../value.h"
#include "../vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOOP_RUNNER_MAX_VARS   JIT_MAX_PARAMS
#define LOOP_RUNNER_MAX_SPECS  8
#define LOOP_RUNNER_ERR_LEN    128

/* Mirrors ENV_STATE_LIVE in env.c (not exposed in env.h). */
#define LOOP_RUNNER_SLOT_LIVE  1

struct JitLoopRunner {
    JitSite *site;             /* owned descriptor (no AST pointers) */

    struct {
        uint64_t sig;          /* 2 bits per variable: 0 int, 1 float,
                                  2 list<int>, 3 list<float> (item 3) */
        JitLoop *loop;         /* NULL = unsupported for this signature */
        uint64_t stamp;        /* last use; smallest stamp is evicted (LRU) */
    } specs[LOOP_RUNNER_MAX_SPECS];
    int      spec_count;
    uint64_t lru_clock;
    int      last_valid;
    uint64_t last_sig;
    JitLoop *last_loop;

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
};

/* Count a runtime decline against this site's source position. */
static void loop_runner_decline(const JitLoopRunner *r, JitDeclineReason why) {
    const JitOp *root = &r->site->ops[r->site->root];
    jit_decline_record(r->site->kind, root->line, root->col, why);
}

/* ── Diagnostics counters ──────────────────────────────────────────────────── */

static unsigned long g_loop_entries;
static unsigned long g_loop_native;
static unsigned long g_loop_errors;
static unsigned long g_loop_fallback;
static unsigned long g_loop_compiled;
static int g_loop_stats_env;

static void loop_stats_dump(void) {
    if (!g_loop_stats_env) return;
    fprintf(stderr,
            "loop-jit: entries=%lu native=%lu errors=%lu fallback=%lu compiled=%lu\n",
            g_loop_entries, g_loop_native, g_loop_errors,
            g_loop_fallback, g_loop_compiled);
}

__attribute__((constructor)) static void loop_stats_init(void) {
    const char *s = getenv("BLOOMX_JIT_LOOP_STATS");
    if (s && s[0] && strcmp(s, "0") != 0) {
        g_loop_stats_env = 1;
        atexit(loop_stats_dump);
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

/* ── Lifecycle ─────────────────────────────────────────────────────────────── */

JitLoopRunner *jit_loop_runner_new_ex(const ASTNode *loop, JitResolveFn resolve,
                                      void *ctx) {
    if (!loop || loop->type != NODE_LOOP_WHILE || loop->child_count != 2)
        return NULL;
    if (loop->throttle) return NULL;      /* @throttle has VM-visible sleeps */

    JitSite *site = jit_site_build(loop, JIT_SITE_LOOP, resolve, ctx);
    if (!site) return NULL;

    JitLoopRunner *r = (JitLoopRunner *)calloc(1, sizeof(JitLoopRunner));
    if (!r) {
        jit_site_free(site);
        return NULL;
    }
    r->site = site;
    return r;
}

JitLoopRunner *jit_loop_runner_new(const ASTNode *loop) {
    return jit_loop_runner_new_ex(loop, NULL, NULL);
}

void jit_loop_runner_free(JitLoopRunner *r) {
    if (!r) return;
    for (int i = 0; i < r->spec_count; i++) jit_loop_free(r->specs[i].loop);
    jit_site_free(r->site);
    free(r);
}

/* ── Specialization lookup ─────────────────────────────────────────────────── */

static JitLoop *get_loop_spec(JitLoopRunner *r, uint64_t sig,
                              const JitMathParam *params) {
    if (r->last_valid && r->last_sig == sig) {
        if (!r->last_loop) loop_runner_decline(r, JIT_DECLINE_SPEC);
        return r->last_loop;                       /* NULL = cached fallback */
    }
    for (int i = 0; i < r->spec_count; i++)
        if (r->specs[i].sig == sig) {
            r->specs[i].stamp = ++r->lru_clock;
            r->last_valid = 1;
            r->last_sig = sig;
            r->last_loop = r->specs[i].loop;
            if (!r->last_loop) loop_runner_decline(r, JIT_DECLINE_SPEC);
            return r->last_loop;
        }

    JitLoop *l = jit_loop_compile_site(r->site, params, r->site->var_count);
    if (l) g_loop_compiled++;
    else loop_runner_decline(r, JIT_DECLINE_SPEC);
    int slot;
    if (r->spec_count < LOOP_RUNNER_MAX_SPECS) {
        slot = r->spec_count++;
    } else {
        /* Cache is full: recycle the least recently used specialization so
           alternating signatures never fall back permanently. */
        slot = 0;
        for (int i = 1; i < r->spec_count; i++)
            if (r->specs[i].stamp < r->specs[slot].stamp) slot = i;
        jit_loop_free(r->specs[slot].loop);
    }
    r->specs[slot].sig = sig;
    r->specs[slot].loop = l;
    r->specs[slot].stamp = ++r->lru_clock;
    r->last_valid = 1;
    r->last_sig = sig;
    r->last_loop = l;
    return l;
}

/* ── Slot resolution ───────────────────────────────────────────────────────── */

static BloomValue *loop_hint_probe(Env *env, const JitVar *v, const char *name) {
    if (v->depth == JIT_VAR_NO_HINT) return NULL;
    Env *e = env;
    for (int d = 0; d < v->depth; d++) {
        if (!e) return NULL;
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
    int on_chain = 0;
    for (int k = 0; k < len; k++)
        if (chain[k] == e) { on_chain = 1; break; }
    if (!on_chain) return NULL;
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

int jit_loop_runner_eval(JitLoopRunner *r, Env *env) {
    if (!r || !env) return JIT_RUN_FALLBACK;
    r->last_was_jit = 0;
    g_loop_entries++;
    if (!g_bx_jit_fastpath) {
        loop_runner_decline(r, JIT_DECLINE_FASTPATH_OFF);
        g_loop_fallback++;
        return JIT_RUN_FALLBACK;
    }

    int vc = r->site->var_count;
    JitMathParam params[LOOP_RUNNER_MAX_VARS];
    BloomValue  *slots[LOOP_RUNNER_MAX_VARS];
    uint64_t     sig = 0;

    if (loop_resolve_slots(r, env, slots) != 0) {
        loop_runner_decline(r, JIT_DECLINE_MISSING_VAR);
        g_loop_fallback++;
        return JIT_RUN_FALLBACK;               /* VM reports undefined etc. */
    }

    for (int i = 0; i < vc; i++) {
        params[i].name = jit_site_var_name(r->site, i);
        params[i].is_float = 0;
        params[i].list_elem = 0;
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
            sig |= (uint64_t)1 << (2 * i);
        } else if (slot->type == VAL_LIST) {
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
            if (lk <= 0) {
                loop_runner_decline(r, JIT_DECLINE_VALUE_TYPE);
                g_loop_fallback++;
                return JIT_RUN_FALLBACK;       /* VM raises type errors etc. */
            }
            params[i].list_elem = lk;
            sig |= (uint64_t)(lk + 1) << (2 * i);
        } else {
            loop_runner_decline(r, JIT_DECLINE_VALUE_TYPE);
            g_loop_fallback++;
            return JIT_RUN_FALLBACK;           /* VM raises type errors etc. */
        }
    }

    JitLoop *l = get_loop_spec(r, sig, params);
    if (!l) {
        g_loop_fallback++;
        return JIT_RUN_FALLBACK;
    }

    JitMathErr e = { NULL, 0, 0 };
    long long status = 0;
    int rc = l->fn((void **)slots, &e, &status);
    if (rc == 0) {
        r->last_was_jit = 1;
        g_loop_native++;
        return JIT_RUN_OK;
    }
    if (rc == 1) {
        snprintf(r->err, sizeof(r->err), "%s", e.msg ? e.msg : "runtime error");
        r->err_line = (int)e.line;
        r->err_col = (int)e.col;
        g_loop_errors++;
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
        g_loop_native++;
        exit((int)status);
    }
    /* rc == 2: deopt — the native code mutated nothing. */
    loop_runner_decline(r, JIT_DECLINE_DEOPT);
    g_loop_fallback++;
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
