/*
 * bloomx/env.c
 * Environment implementation shared by the VM and (archived) evaluator.
 */

#include "env.h"
#include "error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Env *g_bx_current_env = NULL;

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

static char *str_dup_local(const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    char *r = (char *)bx_malloc(len + 1);
    memcpy(r, s, len + 1);
    return r;
}

static void env_resize(Env *env, int new_capacity) {
    int old_cap = env->capacity;
    char **old_keys = env->keys;
    BloomValue *old_values = env->values;
    uint8_t *old_states = env->states;
    int *old_order = env->order;
    int old_order_count = env->order_count;

    char **new_keys = (char **)bx_calloc((size_t)new_capacity, sizeof(char *));
    BloomValue *new_values = (BloomValue *)bx_calloc((size_t)new_capacity, sizeof(BloomValue));
    uint8_t *new_states = (uint8_t *)bx_calloc((size_t)new_capacity, sizeof(uint8_t));

    env->keys = new_keys;
    env->values = new_values;
    env->states = new_states;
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
            new_keys[idx] = old_keys[i]; /* move ownership */
            new_values[idx] = old_values[i]; /* move owned BloomValue payload */
            new_states[idx] = ENV_STATE_LIVE;
            env->count++;
        } else if (old_states[i] == ENV_STATE_DEAD) {
            /* If tombstones exist, free them to avoid leaks on resize. */
            free(old_keys[i]);
            value_drop(&old_values[i]);
        }
    }

    /* Rebuild the creation-order index: each ordinal's key is looked up
       again in the new table.  Ordinals themselves never change. */
    {
        int new_ocap = old_order_count > 0 ? old_order_count : 1;
        int *new_order = (int *)bx_calloc((size_t)new_ocap, sizeof(int));
        for (int k = 0; k < old_order_count; k++) {
            int oslot = old_order ? old_order[k] : -1;
            int nslot = -1;
            if (oslot >= 0 && oslot < old_cap && old_states[oslot] == ENV_STATE_LIVE) {
                const char *key = old_keys[oslot];
                uint32_t h = fnv1a_hash_u32(key);
                int idx = (int)(h & (uint32_t)(new_capacity - 1));
                while (env->states[idx] == ENV_STATE_LIVE &&
                       strcmp(env->keys[idx], key) != 0) {
                    idx = (idx + 1) & (new_capacity - 1);
                }
                nslot = idx;
            }
            new_order[k] = nslot;
        }
        env->order = new_order;
        env->order_cap = new_ocap;
        env->order_count = old_order_count;
    }
    free(old_order);

    free(old_keys);
    free(old_values);
    free(old_states);
}

Env *env_new(Env *parent) {
    Env *e = (Env *)bx_malloc(sizeof(Env));
    e->count    = 0;
    e->capacity = ENV_INIT_CAP; /* already power-of-two */
    e->refs     = 1;
    e->root     = 0;
    e->parent   = parent;
    if (parent) env_retain(parent);

    e->keys = (char **)bx_calloc((size_t)e->capacity, sizeof(char *));
    e->values = (BloomValue *)bx_calloc((size_t)e->capacity, sizeof(BloomValue));
    e->states = (uint8_t *)bx_calloc((size_t)e->capacity, sizeof(uint8_t));
    e->order = NULL;
    e->order_count = 0;
    e->order_cap = 0;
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

void env_release(Env *env) {
    if (!env || env->root) return;
    env->refs--;
    if (env->refs > 0) return;
    env->root = 2; /* being destroyed: ignore re-entrant releases from children */

    for (int i = 0; i < env->capacity; i++) {
        if (env->states[i] == ENV_STATE_LIVE) {
            free(env->keys[i]);
            /* Break any strong self-capture so destruction cannot recurse. */
            if (env->values[i].type == VAL_FUNC && env->values[i].func.closure_env == env) {
                env->values[i].func.closure_env = NULL;
                env->values[i].func.closure_weak = 0;
            }
            value_drop(&env->values[i]);
        }
    }
    free(env->keys);
    free(env->values);
    free(env->states);
    free(env->order);
    Env *parent = env->parent;
    free(env);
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
static int env_find_local(Env *env, const char *key) {
    if (!env || !key) return -1;
    int mask = env->capacity - 1;
    uint32_t h = fnv1a_hash_u32(key);
    int idx = (int)(h & (uint32_t)mask);

    while (1) {
        uint8_t st = env->states[idx];
        if (st == ENV_STATE_EMPTY) return -1;
        if (st == ENV_STATE_LIVE && strcmp(env->keys[idx], key) == 0) return idx;
        idx = (idx + 1) & mask;
    }
}

static void env_set_local_impl(Env *env, const char *key, BloomValue val, int take) {
    if (!env || !key) return;

    int mask = env->capacity - 1;
    uint32_t h = fnv1a_hash_u32(key);
    int idx = (int)(h & (uint32_t)mask);

    int first_dead = -1;
    while (1) {
        uint8_t st = env->states[idx];

        if (st == ENV_STATE_LIVE) {
            if (strcmp(env->keys[idx], key) == 0) {
                value_drop(&env->values[idx]);
                env->values[idx] = take ? val : value_clone(val);
                return;
            }
        } else if (st == ENV_STATE_DEAD) {
            if (first_dead < 0) first_dead = idx;
        } else { /* EMPTY */
            int ins = (first_dead >= 0) ? first_dead : idx;
            env->states[ins] = ENV_STATE_LIVE;
            env->keys[ins] = str_dup_local(key);
            env->values[ins] = take ? val : value_clone(val);
            env->count++;

            /* Resize at ~75% load factor */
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

void env_set_local(Env *env, const char *key, BloomValue val) {
    env_set_local_impl(env, key, val, 0);
}

void env_set_local_move(Env *env, const char *key, BloomValue *val) {
    if (!val) return;
    BloomValue v = *val;
    env_set_local_impl(env, key, v, 1);
    val->type = VAL_NONE;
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
    if (strcmp(cur->keys[hs], key) != 0) return -1;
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

BloomValue *env_get_ptr(Env *env, const char *key) {
    Env *cur = env;
    while (cur) {
        int idx = env_find_local(cur, key);
        if (idx >= 0) return &cur->values[idx];
        cur = cur->parent;
    }
    return NULL;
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
            char *vs = value_to_str(cur->values[i]);
            printf("  %-16s = %s\n", cur->keys[i], vs);
            free(vs);
        }
        cur = cur->parent;
        depth++;
    }
}

