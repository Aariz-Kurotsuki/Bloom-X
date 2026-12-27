#ifndef ENV_H
#define ENV_H

#include <stdint.h>
#include "value.h"
#include "bx_tls.h"

/* Forward declaration for VM */
#ifndef VM_FORWARD_DECLARED
#define VM_FORWARD_DECLARED
typedef struct VM VM;
#endif

/* ─── Environment (scope / variable table) ──────────────────────────────────── */

/* Initial slot count (covers most function scopes without realloc). */
#define ENV_INIT_CAP 8

typedef struct Env {
    char       **keys;         /* heap-owned key strings (dynamic array) */
    BloomValue  *values;       /* owned BloomValue copies (dynamic array) */
    uint8_t     *states;       /* 0=EMPTY, 1=LIVE, 2=DEAD (tombstone) */
    int          count;        /* number of LIVE bindings */
    int          capacity;     /* allocated slots (power-of-two) */
    int          refs;         /* owners: scope chain + closures */
    int          root;         /* 1 = externally owned (module/global), not refcounted */
    struct Env  *parent;       /* enclosing scope (NULL at global level)  */

    /* Slot fast path (BLOOMX_SLOT_FASTPATH): binding creation order.
       order[k] is the hash-table slot index of the k-th distinct name ever
       inserted into this env (first insert is 0).  Hash slots move on resize
       but creation order never changes, so the compiler can name a binding
       by (scope, ordinal) and the runtime validates the key string there.
       The hash table stays authoritative for everything else. */
    int         *order;
    int          order_count;
    int          order_cap;

    /* 64-bit bloom filter over the low 6 bits of every inserted name hash.
       A clear bit means the name is definitely not bound here, so lookups
       skip the hash probe entirely (false positives just fall through to the
       ordinary lookup; the table stays authoritative).  Never cleared by
       resize (a superset of bits is still safe); cleared by recycle/reuse. */
    uint64_t     bloom;
} Env;

/* Global env pointer for error-path cleanup */
extern BX_TLS Env *g_bx_current_env;

/* Intern an identifier name for the lifetime of the active name table.  Env
   keys and chunk names are interned, so pointers compare equal iff the
   strings do.  The table is TLS; an embedded instance owns its own table and
   frees it at destroy (D6), the CLI's table lives for the process. */
const char *bx_intern(const char *s);

typedef struct BxInternTable {
    char **slots;
    int    cap;
    int    count;
    int    owned;            /* 1: strings are freed by bx_name_table_free */
} BxInternTable;

void bx_name_table_get (BxInternTable *dst);   /* *dst = active table; TLS zeroed */
void bx_name_table_set (BxInternTable *src);   /* active table = *src; *src zeroed */
void bx_name_table_free(BxInternTable *t);     /* free slots and, if owned, strings */

Env       *env_new      (Env *parent);
Env       *env_retain   (Env *env);
void       env_release  (Env *env);
void       env_mark_root(Env *env);   /* closures stop refcounting it */
void       env_recycle_reset(Env *env); /* empty a detached env for reuse */
void       env_force_free(Env *env);  /* destroy a root env explicitly */
void       env_free     (Env *env);          /* drops one reference (same as env_release) */
void       env_free_chain(Env *env);

/* Always set in the current (innermost) scope. */
void       env_set_local(Env *env, const char *key, BloomValue val);
/* Move *val into the scope without cloning; *val becomes none. */
void       env_set_local_move(Env *env, const char *key, BloomValue *val);
/* Update nearest existing binding only (no create); *val becomes none on
   success and is left untouched when the name is not bound. */
void       env_set_move(Env *env, const char *key, BloomValue *val);

/* Set/update a variable in the nearest scope where it exists.
   Does NOT create a binding; an undeclared name is ignored here (the
   compiler rejects assignments to undeclared names, and assignment
   opcodes use env_assign_move so a missing binding is a hard error). */
void       env_set      (Env *env, const char *key, BloomValue val);

/* Update the nearest existing binding; return 1 on success, 0 if the name
   is not bound anywhere (nothing is modified, *val stays owned). */
int        env_assign_move(Env *env, const char *key, BloomValue *val);

/* Used by namespace resonate: update the nearest existing binding if there
   is one, otherwise create the binding in the current scope. */
int        env_define_move(Env *env, const char *key, BloomValue *val);
/* OP_DEFINE_SLOT: define into the current scope via the compile-time creation
   ordinal `ord` (key interned, hash precomputed).  Updates the binding in
   place when the ordinal already names `key`, appends when the binding would
   get ordinal `ord`; returns 0 otherwise so the VM falls back to the
   name-keyed define. */
int        env_define_slot_move(Env *env, int ord, const char *key,
                                uint32_t hash, BloomValue *val);

/* Fast-slot helpers.  Validate (depth, creation ordinal, key) against the
   live env chain before touching anything; return NULL / 0 when the
   binding is not there exactly as expected so the VM can fall back to the
   name-based lookup. */
BloomValue *env_get_slot_ptr (Env *env, int depth, int slot, const char *key);
int         env_assign_slot_move(Env *env, int depth, int slot,
                                 const char *key, BloomValue *val);

/* Inline hot path for the slot opcodes: depth 0 with an interned key pointer
   that still matches the live slot needs no chain walk or validation call.
   Anything else (outer depth, non-interned key, stale slot) falls back to the
   out-of-line helper, which stays the single oracle for validation. */
static inline BloomValue *env_slot_ptr_fast(Env *env, int depth, int slot,
                                            const char *key) {
    if (depth == 0 && env && key && slot >= 0 && env->order &&
        slot < env->order_count) {
        int hs = env->order[slot];
        if (hs >= 0 && hs < env->capacity &&
            env->states[hs] == 1 /* ENV_STATE_LIVE */ &&
            env->keys[hs] == key)
            return &env->values[hs];
    }
    return env_get_slot_ptr(env, depth, slot, key);
}

static inline int env_assign_slot_move_fast(Env *env, int depth, int slot,
                                            const char *key, BloomValue *val) {
    if (!val) return 0;
    BloomValue *target = env_slot_ptr_fast(env, depth, slot, key);
    if (!target) return 0;
    value_drop(target);
    *target = *val;
    val->type = VAL_NONE;
    return 1;
}

/* Look up a variable through the scope chain. Errors if not found. */
BloomValue env_get      (Env *env, const char *key, int line, VM *vm);

/* Return a direct pointer to the stored BloomValue for in-place mutation.
   Returns NULL if not found anywhere in the chain. */
BloomValue *env_get_ptr (Env *env, const char *key);
BloomValue *env_get_ptr_local (Env *env, const char *key);

/* Slot index of `key` in the current (innermost) scope only, or -1.
   The slot is only stable until the env is resized (a new variable is
   added), so callers that cache it must revalidate after any insert. */
int        env_find_slot_local(Env *env, const char *key);

/* 1 if key exists in the current (innermost) scope only, 0 otherwise. */
int        env_has_local (Env *env, const char *key);

/* Hash-precomputed variants (FNV-1a 32-bit of the key) for hot paths that
   carry the name hash alongside the interned name pointer. */
int         env_has_local_h (Env *env, const char *key, uint32_t hash);
BloomValue *env_get_ptr_h   (Env *env, const char *key, uint32_t hash);

/* 1 if key exists anywhere in the scope chain, 0 otherwise. */
int        env_exists   (Env *env, const char *key);
void       env_dump     (Env *env);

#endif /* ENV_H */

