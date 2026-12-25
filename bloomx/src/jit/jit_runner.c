/*
 * bloomx/jit/jit_runner.c — see jit_runner.h for the contract.
 *
 * The runner owns a JitSite (built once at compile time; no AST clone) and
 * one cached native specialization per observed type signature (<= 8).
 *
 * Variable resolution has two paths, both revalidated on every evaluation:
 *   - Compiler slot hint: the site stores the compiler's (depth, ordinal)
 *     for each variable.  The runtime walks `depth` parents, looks up the
 *     creation ordinal in that scope's `order[]`, and checks the slot is
 *     live and still names the variable.  Any mismatch falls through.
 *   - Direct-slot cache (used when the site has no hints, or a hint did not
 *     validate): each variable remembers the scope and hash slot that held
 *     it; the scope must still be on the live chain, the table allocations
 *     and capacity unchanged, and the key pointer/string still match.
 * If neither validates, a full name search rebuilds the cache; if a
 * variable is simply missing, the caller falls back to the VM, which reports
 * it with its usual message.
 */

#include "jit_runner.h"
#include "../error.h"
#include "jit_math.h"
#include "jit_diag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RUNNER_MAX_VARS   JIT_MAX_PARAMS
#define RUNNER_MAX_SPECS  8
#define RUNNER_ERR_LEN    128

/* Mirrors ENV_STATE_LIVE in env.c (not exposed in env.h). */
#define RUNNER_SLOT_LIVE  1

struct JitRunner {
    JitSite *site;             /* owned descriptor (no AST pointers) */
    int      unsupported;

    struct {
        uint32_t sig;          /* bit i = variable i is a float */
        JitMath *math;
        uint64_t stamp;        /* last use; smallest stamp is evicted (LRU) */
    } specs[RUNNER_MAX_SPECS];
    int    spec_count;
    uint64_t lru_clock;
    int    last_valid;         /* last_sig / last_math hold a cached outcome */
    uint32_t last_sig;
    JitMath *last_math;        /* most recently used specialization (may be NULL) */

    /* Direct-slot cache: one entry per variable, naming the scope and slot
       that held it when the cache was built.  Revalidated on every eval. */
    int      cache_valid;
    struct {
        Env        *env;
        char      **keys;
        BloomValue *values;
        char       *key_ptr;
        int         capacity;
        int         idx;
    } cache[RUNNER_MAX_VARS];

    char   err[RUNNER_ERR_LEN];
    int    err_line;
    int    err_col;
    int    last_was_jit;
    int    all_hints;          /* every site variable has a slot hint */
};

/* Count a runtime decline against this site's source position. */
static void runner_decline(const JitRunner *r, JitDeclineReason why) {
    const JitOp *root = &r->site->ops[r->site->root];
    jit_decline_record(r->site->kind, root->line, root->col, why);
}

/* Keep the "all variables have hints" flag in sync after hints are refreshed. */
static void runner_update_all_hints(JitRunner *r) {
    int all = r->site->var_count > 0;
    for (int i = 0; i < r->site->var_count && all; i++)
        if (r->site->vars[i].depth == JIT_VAR_NO_HINT) all = 0;
    r->all_hints = all;
}

/* ── Lifecycle ─────────────────────────────────────────────────────────────── */

JitRunner *jit_runner_new_ex(const ASTNode *expr, JitResolveFn resolve,
                             void *ctx) {
    if (!expr) return NULL;
    JitSite *site = jit_site_build(expr, JIT_SITE_EXPR, resolve, ctx);
    if (!site) return NULL;
    JitRunner *r = (JitRunner *)calloc(1, sizeof(JitRunner));
    if (!r) {
        jit_site_free(site);
        return NULL;
    }
    r->site = site;
    runner_update_all_hints(r);
    return r;
}

JitRunner *jit_runner_new(const ASTNode *expr) {
    return jit_runner_new_ex(expr, NULL, NULL);
}

void jit_runner_free(JitRunner *r) {
    if (!r) return;
    for (int i = 0; i < r->spec_count; i++) jit_math_free(r->specs[i].math);
    jit_site_free(r->site);
    free(r);
}

/* ── Specialization lookup ─────────────────────────────────────────────────── */

static JitMath *get_spec(JitRunner *r, uint32_t sig) {
    if (r->last_valid && r->last_sig == sig) {
        if (!r->last_math) runner_decline(r, JIT_DECLINE_SPEC);
        return r->last_math;                          /* NULL = cached fallback */
    }
    for (int i = 0; i < r->spec_count; i++)
        if (r->specs[i].sig == sig) {
            r->specs[i].stamp = ++r->lru_clock;
            r->last_valid = 1;
            r->last_sig = sig;
            r->last_math = r->specs[i].math;
            if (!r->last_math) runner_decline(r, JIT_DECLINE_SPEC);
            return r->last_math;
        }

    /* Parameters are only needed when a new type signature is compiled; the
       cached hot path skips building this array entirely. */
    JitMathParam params[RUNNER_MAX_VARS];
    for (int i = 0; i < r->site->var_count; i++) {
        params[i].name      = jit_site_var_name(r->site, i);
        params[i].is_float  = (int)((sig >> i) & 1u);
        params[i].is_bool   = 0;
        params[i].list_elem = 0;
        params[i].is_str    = 0;
        params[i].is_handle = 0;
    }
    JitMath *m = jit_math_compile_site(r->site, params, r->site->var_count);
    if (!m) runner_decline(r, JIT_DECLINE_SPEC);
    /* Cache the outcome even when compilation is unsupported for this type
       signature (e.g. '%' on a float, or a comparison inside arithmetic):
       the signature fully determines support, so don't retry every call. */
    int slot;
    if (r->spec_count < RUNNER_MAX_SPECS) {
        slot = r->spec_count++;
    } else {
        /* Cache is full: recycle the least recently used specialization
           (a stale hint or a rare signature must not permanently stop this
           site from running natively).  The most recent signature is never
           the LRU entry because a miss means sig != last_sig. */
        slot = 0;
        for (int i = 1; i < r->spec_count; i++)
            if (r->specs[i].stamp < r->specs[slot].stamp) slot = i;
        jit_math_free(r->specs[slot].math);
    }
    r->specs[slot].sig = sig;
    r->specs[slot].math = m;
    r->specs[slot].stamp = ++r->lru_clock;
    r->last_valid = 1;
    r->last_sig = sig;
    r->last_math = m;
    return m;
}

/* ── Slot resolution ───────────────────────────────────────────────────────── */

/* Compiler slot hint: env at `depth` parents, creation ordinal `ordinal`,
   validated against the live binding and name.  Every nearer env on the way
   up must not hold the name: a `letx` executed inside a try block binds in
   the enclosing real scope's env without pushing a runtime scope, so it can
   shadow a hinted outer slot that the compile-time table still points at. */
static BloomValue *hint_probe(Env *env, const JitVar *v, const char *name) {
    if (v->depth == JIT_VAR_NO_HINT) return NULL;
    Env *e = env;
    for (int d = 0; d < v->depth; d++) {
        if (!e) return NULL;
        /* Bloom pre-check (same bits as env_find_local_h): a clear bit means
           the name is definitely absent, so skip the out-of-line lookup. */
        if ((e->bloom & (1ULL << (v->name_hash & 63u))) &&
            env_has_local_h(e, name, v->name_hash)) return NULL;
        e = e->parent;
    }
    if (!e || !e->order || v->ordinal >= e->order_count) return NULL;
    int hs = e->order[v->ordinal];
    if (hs < 0 || hs >= e->capacity) return NULL;
    if (e->states[hs] != RUNNER_SLOT_LIVE || !e->keys[hs]) return NULL;
    if (e->keys[hs] != name && strcmp(e->keys[hs], name) != 0) return NULL;
    return &e->values[hs];
}

static void cache_drop(JitRunner *r) {
    r->cache_valid = 0;
}

/* Validate cached entry i against the live chain `chain[0..len)`.  Returns
   the live slot, or NULL if anything changed. */
static BloomValue *cache_probe(JitRunner *r, int i, Env **chain, int len) {
    Env *e = r->cache[i].env;
    int on_chain = 0, at = -1;
    for (int k = 0; k < len; k++)
        if (chain[k] == e) { on_chain = 1; at = k; break; }
    if (!on_chain) return NULL;
    /* A nearer env may have gained a binding with the same name since the
       cache was built (see hint_probe): the name lookup would stop there. */
    const char *nm = r->site->vars[i].iname ? r->site->vars[i].iname
                                            : jit_site_var_name(r->site, i);
    uint32_t nh = r->site->vars[i].name_hash;
    for (int k = 0; k < at; k++)
        if ((chain[k]->bloom & (1ULL << (nh & 63u))) &&
            env_has_local_h(chain[k], nm, nh)) return NULL;
    if (r->cache[i].keys != e->keys || r->cache[i].values != e->values ||
        r->cache[i].capacity != e->capacity) return NULL;
    int idx = r->cache[i].idx;
    if (idx < 0 || idx >= e->capacity) return NULL;
    if (e->states[idx] != RUNNER_SLOT_LIVE) return NULL;
    char *key = e->keys[idx];
    if (key != r->cache[i].key_ptr) return NULL;
    if (strcmp(key, nm) != 0) return NULL;
    return &e->values[idx];
}

/* Walk from `env` up the scope chain, recording each variable's scope and
   slot.  Returns 1 if every variable was found (cache usable), 0 otherwise. */
static int cache_build(JitRunner *r, Env *env) {
    r->cache_valid = 0;
    for (int i = 0; i < r->site->var_count; i++) {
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
   validated.  Hints are pure caches (validated on every entry), so rewriting
   a stale or missing hint to the slot that actually resolved stops the
   runner from re-probing a failing hint on every subsequent entry. */
static void hints_from_cache(JitRunner *r, Env *env) {
    for (int i = 0; i < r->site->var_count; i++) {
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
    runner_update_all_hints(r);
}

/* Resolve every variable to its live slot.  Returns 0 on success, -1 if any
   variable is missing (caller falls back to the VM). */
static int resolve_slots(JitRunner *r, Env *env, BloomValue **slots) {
    int vc = r->site->var_count;

    if (vc > 0 && r->all_hints) {
        const JitVar *vars = r->site->vars;
        const char *names = r->site->names;
        int hit = 1;
        for (int i = 0; i < vc; i++) {
            slots[i] = hint_probe(env, &vars[i],
                                  vars[i].iname ? vars[i].iname
                                                : names + vars[i].name_off);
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
            slots[i] = cache_probe(r, i, chain, len);
            if (!slots[i]) { hit = 0; break; }
        }
        if (hit) {
            hints_from_cache(r, env);
            return 0;
        }
        cache_drop(r);
    }

    if (cache_build(r, env)) {
        for (int i = 0; i < vc; i++)
            slots[i] = &r->cache[i].env->values[r->cache[i].idx];
        hints_from_cache(r, env);
        return 0;
    }

    /* Some variable is missing: the VM reports it with its usual message. */
    for (int i = 0; i < vc; i++) {
        slots[i] = env_get_ptr(env, jit_site_var_name(r->site, i));
        if (!slots[i]) return -1;
    }
    return 0;
}

/* ── Evaluation ────────────────────────────────────────────────────────────── */

int jit_runner_eval(JitRunner *r, Env *env, BloomValue *out) {
    if (!r || !env || !out) return JIT_RUN_FALLBACK;
    r->last_was_jit = 0;

    int vc = r->site->var_count;
    long long    argbits[RUNNER_MAX_VARS];
    BloomValue  *slots[RUNNER_MAX_VARS];
    uint32_t     sig = 0;

    if (resolve_slots(r, env, slots) != 0) {
        runner_decline(r, JIT_DECLINE_MISSING_VAR);
        return JIT_RUN_FALLBACK;
    }

    for (int i = 0; i < vc; i++) {
        BloomValue *slot = slots[i];
        if (slot->type == VAL_INT) {
            argbits[i] = slot->i;
        } else if (slot->type == VAL_FLOAT) {
            sig |= (1u << i);
            memcpy(&argbits[i], &slot->f, sizeof(double));
        } else {
            runner_decline(r, JIT_DECLINE_VALUE_TYPE);
            return JIT_RUN_FALLBACK;                   /* VM: type error etc. */
        }
    }

    JitMath *m = get_spec(r, sig);
    if (!m) return JIT_RUN_FALLBACK;

    long long outbits = 0;
    const char *msg = NULL;
    int line = 0;
    int col = 0;
    int rc = jit_math_run_args_line_col(m, argbits, &outbits, &msg, &line, &col);

    if (rc == 0) {
        if (jit_math_is_float(m)) {
            double d;
            memcpy(&d, &outbits, sizeof(d));
            *out = val_float(d);
        } else if (jit_math_is_bool(m)) {
            *out = val_bool(outbits != 0);
        } else if (jit_math_is_str(m)) {
            char *s = (char *)(uintptr_t)outbits;
            *out = val_str(s ? s : "");
            bx_free(s);          /* value_to_str() returns a bx_ block */
        } else {
            *out = val_int(outbits);
        }
        r->last_was_jit = 1;
        return JIT_RUN_OK;
    }

    /* Native failure: carry the message so the caller can raise it as a
       normal BloomX runtime error (same text as the VM). */
    snprintf(r->err, sizeof(r->err), "%s", msg ? msg : "runtime error");
    r->err_line = line;
    r->err_col = col;
    return JIT_RUN_ERROR;
}

const char *jit_runner_error(const JitRunner *r) {
    return r ? r->err : "";
}

/* Source line of the failing node after JIT_RUN_ERROR (0 = not recorded). */
int jit_runner_error_line(const JitRunner *r) {
    return r ? r->err_line : 0;
}

/* Source column of the failing node after JIT_RUN_ERROR (0 = not recorded). */
int jit_runner_error_col(const JitRunner *r) {
    return r ? r->err_col : 0;
}

int jit_runner_spec_count(const JitRunner *r)  { return r ? r->spec_count : 0; }
int jit_runner_last_was_jit(const JitRunner *r) { return r ? r->last_was_jit : 0; }
int jit_runner_var_count(const JitRunner *r)   { return r ? r->site->var_count : 0; }
