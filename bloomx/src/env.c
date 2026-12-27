/*
 * bloomx/env.c
 * Environment implementation shared by the VM and (archived) evaluator.
 */

#include "env.h"
#include "error.h"
#include "tls_cleanup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

BX_TLS Env *g_bx_current_env = NULL;

/* Open-addressing environment hash table */
#define ENV_STATE_EMPTY 0
#define ENV_STATE_LIVE  1
#define ENV_STATE_DEAD  2

static uint32_t fnv1a_hash_u32(const char *s) {
    /* 32-bit FNV-1a */
    uint32_t h = 2166136261u;
    while (s && *s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

/* ── Identifier interning ────────────────────────────────────────────────────
   Every env key and chunk name pointer is interned, so two pointers are equal
   iff their strings are equal.  Hot lookup paths compare keys by pointer and
   only fall back to strcmp for callers that pass a non-interned literal.
   The active table is TLS (BxInternTable in env.h).  Outside an embedded
   instance (the CLI) it is not owned and its strings live for the process,
   bounded by the number of distinct names.  An embedded instance swaps its
   own owned table in/out around each call (D6) and frees it at destroy. */
static BX_TLS BxInternTable g_intern;

static void intern_grow(void) {
    int new_cap = g_intern.cap ? g_intern.cap * 2 : 64;
    char **ns = (char **)bx_calloc((size_t)new_cap, sizeof(char *));
    int mask = new_cap - 1;
    for (int i = 0; i < g_intern.cap; i++) {
        char *s = g_intern.slots[i];
        if (!s) continue;
        uint32_t h = fnv1a_hash_u32(s);
        int idx = (int)(h & (uint32_t)mask);
        while (ns[idx]) idx = (idx + 1) & mask;
        ns[idx] = s;
    }
    bx_free(g_intern.slots);
    g_intern.slots = ns;
    g_intern.cap = new_cap;
}

const char *bx_intern(const char *s) {
    if (!s) s = "";
    if (g_intern.cap == 0) intern_grow();
    if ((g_intern.count + 1) * 10 >= g_intern.cap * 7) intern_grow();
    int mask = g_intern.cap - 1;
    uint32_t h = fnv1a_hash_u32(s);
    int idx = (int)(h & (uint32_t)mask);
    while (g_intern.slots[idx]) {
        if (g_intern.slots[idx] == s || strcmp(g_intern.slots[idx], s) == 0)
            return g_intern.slots[idx];
        idx = (idx + 1) & mask;
    }
    size_t len = strlen(s);
    char *r = (char *)bx_malloc(len + 1);
    memcpy(r, s, len + 1);
    if (!g_intern.owned)
        bx_immortal_add(r);      /* unowned table: strings outlive it */
    g_intern.slots[idx] = r;
    g_intern.count++;
    return r;
}

/* D6: move the active name table out to *dst / install *src (both leave the
   source empty).  Used by bx_vm_ctx_enter/leave. */
void bx_name_table_get(BxInternTable *dst) {
    *dst = g_intern;
    memset(&g_intern, 0, sizeof g_intern);
}

void bx_name_table_set(BxInternTable *src) {
    g_intern = *src;
    memset(src, 0, sizeof *src);
}

/* Free the slot array and, when owned, every interned name (bx_intern
   allocated them with bx_malloc). */
void bx_name_table_free(BxInternTable *t) {
    if (!t) return;
    if (t->owned) {
        for (int i = 0; i < t->cap; i++)
            if (t->slots[i]) bx_free(t->slots[i]);
    }
    bx_free(t->slots);
    memset(t, 0, sizeof *t);
}

/* Thread exit (tls_cleanup.c): free the hash slots; for an unowned (CLI)
   table the interned strings themselves stay alive, since chunks handed to
   another thread may reference them (see tls_cleanup.h). */
void bx_intern_thread_cleanup(void) {
    bx_name_table_free(&g_intern);
}

/* Pointer-first key equality: interned keys compare without touching memory. */
static int key_eq(const char *a, const char *b) {
    return a == b || (a && b && strcmp(a, b) == 0);
}

static void env_resize(Env *env, int new_capacity) {
    int old_cap = env->capacity;
    char **old_keys = env->keys;
    BloomValue *old_values = env->values;
    uint8_t *old_states = env->states;
    int *old_order = env->order;
    int old_order_count = env->order_count;

    int new_ocap = old_order_count > 0 ? old_order_count : 1;

    /* Round 4, item E: every allocation happens before env is touched, and a
       memory-limit abort frees whatever was already allocated, so the old
       table stays intact and reachable (and nothing leaks). */
    char **volatile new_keys = NULL;
    BloomValue *volatile new_values = NULL;
    uint8_t *volatile new_states = NULL;
    int *volatile new_order = NULL;
    ErrorGuard rg;
    error_guard_push(&rg);
    if (setjmp(rg.jmp) != 0) {
        error_guard_pop(&rg);
        if (new_order) bx_free((void *)new_order);
        if (new_states) bx_free((void *)new_states);
        if (new_values) bx_free((void *)new_values);
        if (new_keys) bx_free((void *)new_keys);
        error_rethrow();
    }
    new_keys = (char **)bx_calloc((size_t)new_capacity, sizeof(char *));
    new_values = (BloomValue *)bx_calloc((size_t)new_capacity, sizeof(BloomValue));
    new_states = (uint8_t *)bx_calloc((size_t)new_capacity, sizeof(uint8_t));
    new_order = (int *)bx_calloc((size_t)new_ocap, sizeof(int));
    error_guard_pop(&rg);
    /* No abortable call below: only pointer swaps and bx_free(). */

    env->keys = (char **)new_keys;
    env->values = (BloomValue *)new_values;
    env->states = (uint8_t *)new_states;
    env->capacity = new_capacity;
    env->count = 0;

    int mask = new_capacity - 1;
    for (int i = 0; i < old_cap; i++) {
        if (old_states[i] == ENV_STATE_LIVE) {
            const char *key = old_keys[i];
            uint32_t h = fnv1a_hash_u32(key);
            int idx = (int)(h & (uint32_t)mask);
            while (new_states[idx] == ENV_STATE_LIVE) {
                idx = (idx + 1) & mask;
            }
            new_keys[idx] = old_keys[i]; /* keys are interned (never freed) */
            new_values[idx] = old_values[i]; /* move owned BloomValue payload */
            new_states[idx] = ENV_STATE_LIVE;
            env->count++;
        } else if (old_states[i] == ENV_STATE_DEAD) {
            /* If tombstones exist, drop their values to avoid leaks on resize. */
            value_drop(&old_values[i]);
        }
    }

    /* Rebuild the creation-order index: each ordinal's key is looked up
       again in the new table.  Ordinals themselves never change. */
    {
        int *no = (int *)new_order;   /* allocated above, no abortable call here */
        for (int k = 0; k < old_order_count; k++) {
            int oslot = old_order ? old_order[k] : -1;
            int nslot = -1;
            if (oslot >= 0 && oslot < old_cap && old_states[oslot] == ENV_STATE_LIVE) {
                const char *key = old_keys[oslot];
                uint32_t h = fnv1a_hash_u32(key);
                int idx = (int)(h & (uint32_t)(new_capacity - 1));
                while (env->states[idx] == ENV_STATE_LIVE &&
                       !key_eq(env->keys[idx], key)) {
                    idx = (idx + 1) & (new_capacity - 1);
                }
                nslot = idx;
            }
            no[k] = nslot;
        }
        env->order = no;
        env->order_cap = new_ocap;
        env->order_count = old_order_count;
    }
    bx_free(old_order);

    bx_free(old_keys);
    bx_free(old_values);
    bx_free(old_states);
}

Env *env_new(Env *parent) {
    Env *e = (Env *)bx_malloc(sizeof(Env));
    e->count    = 0;
    e->capacity = ENV_INIT_CAP; /* already power-of-two */
    e->refs     = 1;
    e->root     = 0;
    e->parent   = parent;
    e->keys     = NULL;
    e->values   = NULL;
    e->states   = NULL;
    e->order    = NULL;
    e->order_count = 0;
    e->order_cap = 0;
    e->bloom = 0;
    if (parent) env_retain(parent);

    /* Round 4, item E: the three table allocations can raise an uncatchable
       memory-limit longjmp; release the Env and whatever was allocated so far
       before unwinding. */
    ErrorGuard eg;
    error_guard_push(&eg);
    if (setjmp(eg.jmp) != 0) {
        error_guard_pop(&eg);
        bx_free(e->keys);
        bx_free(e->values);
        bx_free(e->states);
        bx_free(e);
        if (parent) env_release(parent);
        error_rethrow();
    }
    e->keys = (char **)bx_calloc((size_t)e->capacity, sizeof(char *));
    e->values = (BloomValue *)bx_calloc((size_t)e->capacity, sizeof(BloomValue));
    e->states = (uint8_t *)bx_calloc((size_t)e->capacity, sizeof(uint8_t));
    error_guard_pop(&eg);
    return e;
}

Env *env_retain(Env *env) {
    if (env && !env->root) env->refs++;
    return env;
}

void env_mark_root(Env *env) {
    if (env) env->root = 1;
}

void env_force_free(Env *env) {
    if (!env) return;
    env->root = 0;
    env->refs = 1;
    env_release(env);
}

/* Empty a detached, exclusively-owned scope env so it can be reused from the
   VM scope pool: drop every binding, free its key strings, clear the table and
   reset the creation-order index.  The table arrays stay allocated. */
void env_recycle_reset(Env *env) {
    if (!env) return;
    /* Tombstones are never created, so order[] names every live binding:
       dropping is O(bindings) instead of O(capacity). */
    for (int k = 0; k < env->order_count; k++) {
        int i = env->order[k];
        if (i < 0 || i >= env->capacity) continue;
        if (env->states[i] == ENV_STATE_LIVE) {
            env->keys[i] = NULL;   /* interned: never freed */
            if (env->values[i].type == VAL_FUNC &&
                env->values[i].func.closure_env == env) {
                env->values[i].func.closure_env = NULL;
                env->values[i].func.closure_weak = 0;
            }
            value_drop(&env->values[i]);
        }
    }
    memset(env->states, ENV_STATE_EMPTY, (size_t)env->capacity);
    env->count = 0;
    env->order_count = 0;
    env->bloom = 0;
    env->parent = NULL;
    env->refs = 1;
    env->root = 0;
}

void env_release(Env *env) {
    if (!env || env->root) return;
    env->refs--;
    if (env->refs > 0) return;
    env->root = 2; /* being destroyed: ignore re-entrant releases from children */

    for (int i = 0; i < env->capacity; i++) {
        if (env->states[i] == ENV_STATE_LIVE) {
            /* keys are interned: never freed */
            /* Break any strong self-capture so destruction cannot recurse. */
            if (env->values[i].type == VAL_FUNC && env->values[i].func.closure_env == env) {
                env->values[i].func.closure_env = NULL;
                env->values[i].func.closure_weak = 0;
            }
            value_drop(&env->values[i]);
        }
    }
    bx_free(env->keys);
    bx_free(env->values);
    bx_free(env->states);
    bx_free(env->order);
    Env *parent = env->parent;
    bx_free(env);
    if (parent) env_release(parent);
}

void env_free(Env *env) {
    env_release(env);
}

void env_free_chain(Env *env) {
    while (env) {
        Env *next = env->parent;
        env_force_free(env);
        env = next;
    }
}

/* Search from the tail: the most-recently-defined variable is at the end
   and is the most likely to be accessed (loop vars, function args, etc.).
   This gives O(1) amortised lookup in the common single-variable case. */
static int env_find_local_h(Env *env, const char *key, uint32_t h) {
    if (!env || !key) return -1;
    if (!(env->bloom & (1ULL << (h & 63u)))) return -1;
    int mask = env->capacity - 1;
    int idx = (int)(h & (uint32_t)mask);

    while (1) {
        uint8_t st = env->states[idx];
        if (st == ENV_STATE_EMPTY) return -1;
        if (st == ENV_STATE_LIVE && key_eq(env->keys[idx], key)) return idx;
        idx = (idx + 1) & mask;
    }
}

static int env_find_local(Env *env, const char *key) {
    if (!env || !key) return -1;
    return env_find_local_h(env, key, fnv1a_hash_u32(key));
}

int env_has_local_h(Env *env, const char *key, uint32_t hash) {
    return env_find_local_h(env, key, hash) >= 0;
}

/* Define or replace `key` with a clone of `val` (the caller keeps `val`).
   Round 4, item E: the key is interned BEFORE the slot is marked live, so a
   memory-limit abort inside bx_intern() leaves the table untouched instead
   of leaving a live slot with a NULL key. */
static void env_set_local_impl(Env *env, const char *key, BloomValue val) {
    if (!env || !key) return;

    int mask = env->capacity - 1;
    uint32_t h = fnv1a_hash_u32(key);
    int idx = (int)(h & (uint32_t)mask);

    int first_dead = -1;
    while (1) {
        uint8_t st = env->states[idx];

        if (st == ENV_STATE_LIVE) {
            if (key_eq(env->keys[idx], key)) {
                value_drop(&env->values[idx]);
                env->values[idx] = value_clone(val);
                return;
            }
        } else if (st == ENV_STATE_DEAD) {
            if (first_dead < 0) first_dead = idx;
        } else { /* EMPTY */
            int ins = (first_dead >= 0) ? first_dead : idx;
            const char *ik = (const char *)bx_intern(key);  /* may abort: nothing changed yet */
            env->states[ins] = ENV_STATE_LIVE;
            env->keys[ins] = (char *)ik;
            env->values[ins] = value_clone(val);
            env->bloom |= 1ULL << (h & 63u);
            env->count++;

            /* Resize at ~75% load factor (value already reachable in env) */
            if (env->count * 4 >= env->capacity * 3) {
                env_resize(env, env->capacity * 2);
                /* The resize rebuilt the entries we already indexed; find
                   where the new binding landed. */
                ins = env_find_local(env, key);
            }

            /* Record the creation ordinal -> hash slot mapping. */
            if (env->order_count >= env->order_cap) {
                int new_cap = env->order_cap == 0 ? 8 : env->order_cap * 2;
                env->order = (int *)bx_realloc(env->order,
                                               (size_t)new_cap * sizeof(int));
                env->order_cap = new_cap;
            }
            env->order[env->order_count++] = ins;
            return;
        }

        idx = (idx + 1) & mask;
    }
}

/* Move *val into `key` (used by OP_DEFINE / OP_DEFINE_SLOT / parameter
   bindings).  Ownership contract on a memory-limit abort: *val is VAL_NONE
   when the abort escapes this function.  Either the value was not stored
   yet (an abort inside bx_intern()), in which case it is released here, or
   it was stored and *val was set to none BEFORE the next abortable call
   (env_resize / order growth), in which case the env chain (reachable from
   the VM) frees it.  Callers therefore never drop *val on abort. */
static void env_set_local_take(Env *env, const char *key, BloomValue *val) {
    if (!env || !key || !val) return;

    int mask = env->capacity - 1;
    uint32_t volatile h = fnv1a_hash_u32(key);
    int volatile idx = (int)(h & (uint32_t)mask);

    int volatile first_dead = -1;
    while (1) {
        uint8_t st = env->states[idx];

        if (st == ENV_STATE_LIVE) {
            if (key_eq(env->keys[idx], key)) {
                value_drop(&env->values[idx]);
                env->values[idx] = *val;
                val->type = VAL_NONE;
                return;
            }
        } else if (st == ENV_STATE_DEAD) {
            if (first_dead < 0) first_dead = idx;
        } else { /* EMPTY */
            int ins = (first_dead >= 0) ? first_dead : idx;
            /* bx_intern() may raise a memory-limit abort: nothing in the
               table has changed yet, so release the value and hand an empty
               slot back to the caller before rethrowing. */
            const char *volatile ik = NULL;
            {
                ErrorGuard ig;
                error_guard_push(&ig);
                if (setjmp(ig.jmp) != 0) {
                    error_guard_pop(&ig);
                    value_drop(val);
                    val->type = VAL_NONE;
                    error_rethrow();
                }
                ik = (const char *)bx_intern(key);
                error_guard_pop(&ig);
            }
            env->states[ins] = ENV_STATE_LIVE;
            env->keys[ins] = (char *)ik;
            env->values[ins] = *val;
            val->type = VAL_NONE;          /* env owns it from here on */
            env->bloom |= 1ULL << (h & 63u);
            env->count++;

            if (env->count * 4 >= env->capacity * 3) {
                env_resize(env, env->capacity * 2);
                ins = env_find_local(env, key);
            }

            if (env->order_count >= env->order_cap) {
                int new_cap = env->order_cap == 0 ? 8 : env->order_cap * 2;
                env->order = (int *)bx_realloc(env->order,
                                               (size_t)new_cap * sizeof(int));
                env->order_cap = new_cap;
            }
            env->order[env->order_count++] = ins;
            return;
        }

        idx = (idx + 1) & mask;
    }
}

void env_set_local(Env *env, const char *key, BloomValue val) {
    env_set_local_impl(env, key, val);
}

void env_set_local_move(Env *env, const char *key, BloomValue *val) {
    env_set_local_take(env, key, val);
}

int env_assign_move(Env *env, const char *key, BloomValue *val) {
    if (!env || !key || !val) return 0;
    Env *cur = env;
    while (cur) {
        int idx = env_find_local(cur, key);
        if (idx >= 0) {
            value_drop(&cur->values[idx]);
            cur->values[idx] = *val;
            val->type = VAL_NONE;
            return 1;
        }
        cur = cur->parent;
    }
    return 0;
}

void env_set_move(Env *env, const char *key, BloomValue *val) {
    (void)env_assign_move(env, key, val);
}

int env_define_move(Env *env, const char *key, BloomValue *val) {
    if (!env || !key || !val) return 0;
    if (env_assign_move(env, key, val)) return 1;
    env_set_local_move(env, key, val);
    return 1;
}

int env_define_slot_move(Env *env, int ord, const char *key, uint32_t hash,
                         BloomValue *val) {
    if (!env || !key || !val || ord < 0) return 0;
    if (ord < env->order_count) {
        int hs = env->order[ord];
        if (hs < 0 || hs >= env->capacity) return 0;
        if (env->states[hs] != ENV_STATE_LIVE || !env->keys[hs]) return 0;
        if (!key_eq(env->keys[hs], key)) return 0;
        value_drop(&env->values[hs]);
        env->values[hs] = *val;
        val->type = VAL_NONE;
        return 1;
    }
    if (ord != env->order_count) return 0;
    /* New binding: probe with the precomputed hash.  A binding of the same
       name that arrived dynamically (resonate / eval) is updated in place
       and keeps its existing ordinal. */
    int mask = env->capacity - 1;
    int idx = (int)(hash & (uint32_t)mask);
    while (1) {
        uint8_t st = env->states[idx];
        if (st == ENV_STATE_LIVE) {
            if (key_eq(env->keys[idx], key)) {
                value_drop(&env->values[idx]);
                env->values[idx] = *val;
                val->type = VAL_NONE;
                return 1;
            }
        } else if (st != ENV_STATE_DEAD) {
            env->states[idx] = ENV_STATE_LIVE;
            env->keys[idx] = (char *)key;
            env->values[idx] = *val;
            val->type = VAL_NONE;
            env->bloom |= 1ULL << (hash & 63u);
            env->count++;
            if (env->count * 4 >= env->capacity * 3) {
                env_resize(env, env->capacity * 2);
                idx = env_find_local_h(env, key, hash);
            }
            if (env->order_count >= env->order_cap) {
                int new_cap = env->order_cap == 0 ? 8 : env->order_cap * 2;
                env->order = (int *)bx_realloc(env->order,
                                               (size_t)new_cap * sizeof(int));
                env->order_cap = new_cap;
            }
            env->order[env->order_count++] = idx;
            return 1;
        }
        idx = (idx + 1) & mask;
    }
}

void env_set(Env *env, const char *key, BloomValue val) {
    if (!env || !key) return;
    BloomValue copy = value_clone(val);
    if (!env_assign_move(env, key, &copy)) {
        value_drop(&copy);
    }
}

/* Resolve the env at `depth` parents from env and validate that creation
   ordinal `slot` in it still names `key`.  Returns the hash-table slot of
   the validated binding, or -1. */
static int env_validate_slot(Env *env, int depth, int slot, const char *key) {
    if (!env || !key || depth < 0 || slot < 0) return -1;
    Env *cur = env;
    for (int d = 0; d < depth && cur; d++) cur = cur->parent;
    if (!cur) return -1;
    if (slot >= cur->order_count || !cur->order) return -1;
    int hs = cur->order[slot];
    if (hs < 0 || hs >= cur->capacity) return -1;
    if (cur->states[hs] != ENV_STATE_LIVE || !cur->keys[hs]) return -1;
    if (!key_eq(cur->keys[hs], key)) return -1;
    return hs;
}

BloomValue *env_get_slot_ptr(Env *env, int depth, int slot, const char *key) {
    if (!env || !key || depth < 0 || slot < 0) return NULL;
    Env *cur = env;
    for (int d = 0; d < depth && cur; d++) cur = cur->parent;
    if (!cur) return NULL;
    int hs = env_validate_slot(cur, 0, slot, key);
    if (hs < 0) return NULL;
    return &cur->values[hs];
}

int env_assign_slot_move(Env *env, int depth, int slot,
                         const char *key, BloomValue *val) {
    if (!val) return 0;
    BloomValue *target = env_get_slot_ptr(env, depth, slot, key);
    if (!target) return 0;
    value_drop(target);
    *target = *val;
    val->type = VAL_NONE;
    return 1;
}

BloomValue env_get(Env *env, const char *key, int line, VM *vm) {
    Env *cur = env;
    while (cur) {
        int idx = env_find_local(cur, key);
        if (idx >= 0) return value_clone(cur->values[idx]);
        cur = cur->parent;
    }
    error_runtime(vm, line, 0, "undefined variable '%s'", key);
    return val_none();
}

BloomValue *env_get_ptr_h(Env *env, const char *key, uint32_t hash) {
    Env *cur = env;
    while (cur) {
        int idx = env_find_local_h(cur, key, hash);
        if (idx >= 0) return &cur->values[idx];
        cur = cur->parent;
    }
    return NULL;
}

BloomValue *env_get_ptr(Env *env, const char *key) {
    if (!key) return NULL;
    return env_get_ptr_h(env, key, fnv1a_hash_u32(key));
}

BloomValue *env_get_ptr_local(Env *env, const char *key) {
    int idx = env_find_local(env, key);
    return idx >= 0 ? &env->values[idx] : NULL;
}

int env_has_local(Env *env, const char *key) {
    return env_find_local(env, key) >= 0;
}

int env_find_slot_local(Env *env, const char *key) {
    return env_find_local(env, key);
}

int env_exists(Env *env, const char *key) {
    Env *cur = env;
    while (cur) {
        if (env_find_local(cur, key) >= 0) return 1;
        cur = cur->parent;
    }
    return 0;
}

void env_dump(Env *env) {
    if (!env) return;
    int depth = 0;
    Env *cur = env;
    while (cur) {
        if (depth > 0) {
            printf("\n[parent]\n");
        }
        for (int i = 0; i < cur->capacity; i++) {
            if (cur->states[i] != ENV_STATE_LIVE) continue;
            /* Compiler temporaries (\x01-prefixed) are not user variables and
               are hidden from map snapshots in value.c; hide them here too so
               `probe *` shows the same chain whether a loop ran natively or
               through the ordinary bytecode. */
            if (!cur->keys[i] || cur->keys[i][0] == '\x01') continue;
            char *vs = value_to_str(cur->values[i]);
            printf("  %-16s = %s\n", cur->keys[i], vs);
            bx_free(vs);
        }
        cur = cur->parent;
        depth++;
    }
}

