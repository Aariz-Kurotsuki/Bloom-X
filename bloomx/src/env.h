#ifndef ENV_H
#define ENV_H

#include <stdint.h>
#include "value.h"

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
} Env;

/* Global env pointer for error-path cleanup */
extern Env *g_bx_current_env;

Env       *env_new      (Env *parent);
Env       *env_retain   (Env *env);
void       env_release  (Env *env);
void       env_mark_root(Env *env);   /* closures stop refcounting it */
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

/* Fast-slot helpers.  Validate (depth, creation ordinal, key) against the
   live env chain before touching anything; return NULL / 0 when the
   binding is not there exactly as expected so the VM can fall back to the
   name-based lookup. */
BloomValue *env_get_slot_ptr (Env *env, int depth, int slot, const char *key);
int         env_assign_slot_move(Env *env, int depth, int slot,
                                 const char *key, BloomValue *val);

/* Look up a variable through the scope chain. Errors if not found. */
BloomValue env_get      (Env *env, const char *key, int line, VM *vm);

/* Return a direct pointer to the stored BloomValue for in-place mutation.
   Returns NULL if not found anywhere in the chain. */
BloomValue *env_get_ptr (Env *env, const char *key);

/* Slot index of `key` in the current (innermost) scope only, or -1.
   The slot is only stable until the env is resized (a new variable is
   added), so callers that cache it must revalidate after any insert. */
int        env_find_slot_local(Env *env, const char *key);

/* 1 if key exists in the current (innermost) scope only, 0 otherwise. */
int        env_has_local (Env *env, const char *key);

/* 1 if key exists anywhere in the scope chain, 0 otherwise. */
int        env_exists   (Env *env, const char *key);
void       env_dump     (Env *env);

#endif /* ENV_H */

