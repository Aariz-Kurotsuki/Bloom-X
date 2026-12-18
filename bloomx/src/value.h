#ifndef VALUE_H
#define VALUE_H

#include <stdint.h>
#include "parser.h"   /* ASTNode */

/* ─── Value types ───────────────────────────────────────────────────────────── */
typedef enum {
    VAL_INT,
    VAL_FLOAT,
    VAL_STR,
    VAL_BOOL,
    VAL_NONE,
    VAL_LIST,
    VAL_FUNC,
    VAL_MAP,
    VAL_RETURN,   /* internal: wraps the payload of a 'give' statement */
    VAL_BREAK,    /* internal: signal from 'break' statement */
    VAL_CONTINUE  /* internal: signal from 'continue' statement */
} ValueType;

typedef struct BloomValue BloomValue;

/* Forward declaration — full struct defined in vm.h / env.h */
typedef struct Chunk Chunk;
typedef struct Env   Env;

/* Refcounted heap payloads.  str: the header sits right before the chars
   (refs < 0 = immortal interned literal).  list: the header sits before the
   items array.  Reading a variable shares the storage (retain only); every
   mutation goes through bx_list_cow() / map_set() etc. which copy when the
   buffer is shared.  This keeps BloomX's value semantics (b = a is an
   independent copy) without deep-cloning on every read. */
typedef struct {
    int refs;
    int len;      /* byte length */
    int cap;
    int chars;    /* cached UTF-8 code-point count; -1 = not computed yet */
} BxStrHdr;
typedef struct { int refs; int len; } BxListHdr;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
struct BloomValue {
    ValueType type;
    union {
        long long  i;   /* VAL_INT  */
        double     f;   /* VAL_FLOAT */
        char      *s;   /* VAL_STR  — heap-owned */
        int        b;   /* VAL_BOOL */

        struct {                    /* VAL_LIST */
            BloomValue *items;      /* heap-owned flat array of items */
            int          len;
        } list;

        struct {                    /* VAL_FUNC */
            char    **param_names;  /* heap-owned copies of parameter names */
            int       pcount;
            int       min_args;     /* required params (lower arity bound) */
            ASTNode  *body;         /* tree-walker body (NULL when using VM) */
            Chunk    *chunk;        /* bytecode body (NULL when using tree-walker) */
            char     *name;         /* heap-owned function name */
            char     *doc;          /* heap-owned doc string, or NULL */
            Env      *closure_env;  /* captured defining scope, or NULL */
            int       closure_weak; /* 1 when this binding lives in its own env */
        } func;

        struct {                    /* VAL_MAP */
            char       **keys;      /* heap-owned key strings (table slots) */
            BloomValue  *vals;     /* heap-owned values (inline) (table slots) */
            uint8_t     *states;    /* 0=EMPTY,1=LIVE,2=DEAD */
            int          len;       /* number of LIVE entries */
            int          cap;       /* power-of-two table capacity */

            int         *order;     /* slot indices in insertion order */
            int          order_len;
            int          order_cap;
            int          gen;       /* incremented on every modification */
            int        *rc;        /* shared reference count */
        } map;

        BloomValue *ret;            /* VAL_RETURN — heap-owned payload */
    };
};
#pragma GCC diagnostic pop

/* ─── Constructors ──────────────────────────────────────────────────────────── */
BloomValue val_int   (long long i);
BloomValue val_float (double f);
BloomValue val_str   (const char *s);   /* copies s */
BloomValue val_bool  (int b);
BloomValue val_none  (void);
BloomValue val_return(BloomValue inner); /* heap-allocates inner copy */
BloomValue val_map_from_env(void *env);  /* snapshot of environment bindings as a map */
BloomValue val_map_empty(void);
void       map_set(BloomValue *m, const char *key, BloomValue val);
void       map_set_take(BloomValue *m, char *key_owned, BloomValue *val_owned);
BloomValue map_get(BloomValue *m, const char *key);
int        map_has(BloomValue *m, const char *key);
/* Mutable slot for `key` (copy-on-write first); NULL when the key is absent.
   The pointer stays valid until the map is grown or otherwise mutated. */
BloomValue *map_get_slot_cow(BloomValue *m, const char *key);
void       map_del(BloomValue *m, const char *key);

/* ─── Memory management ─────────────────────────────────────────────────────── */
BloomValue value_clone(BloomValue v);        /* copy: shares heap payloads (O(1)) */
void       value_drop (BloomValue *v);       /* release one reference, zero fields */

/* ─── Copy-on-write helpers ─────────────────────────────────────────────────── */
char       *bx_str_alloc(size_t len);        /* refcounted string of len chars + NUL */
void        bx_str_retain(char *s);
void        bx_str_release(char *s);
/* Number of UTF-8 code points in a refcounted string (BxStrHdr buffer).
   The count is cached in the header after the first call, and concat/append
   keep it up to date, so str.len stays O(1) for strings built by `+`. */
long long   bx_str_chars(const char *s);
/* New refcounted string a + b (both refcounted); the cached character count
   is carried over when both inputs already have one. */
char       *bx_str_concat(const char *a, const char *b);
/* Append n bytes to *ps in place when the buffer is uniquely referenced
   (refs == 1), growing geometrically; *ps is updated (the header may move).
   Returns 1 on success, 0 when shared/interned or too large. */
int         bx_str_append_inplace(char **ps, const char *tail, size_t n);
BloomValue  val_str_take(char *plain);       /* take a plain malloc'd C string (freed) */
BloomValue *bx_list_alloc(int n);            /* refcounted items array, len n, VAL_NONE */
void        bx_list_retain(BloomValue *items);
void        bx_list_cow(BloomValue *v);      /* make v->list.items unshared */
BloomValue *bx_list_grow(BloomValue *v, int newlen); /* COW + resize + set len */

/* Chunk references are shared by VAL_FUNC clones and executing frames. */
void       chunk_retain (Chunk *c);
void       chunk_release(Chunk *c);

/* ─── String interning ───────────────────────────────────────────────────────── */
const char *str_intern(const char *s);   /* returns pointer to immortal interned copy */

/* ─── Utilities ─────────────────────────────────────────────────────────────── */
int    value_truthy (BloomValue v);
char  *value_to_str (BloomValue v);   /* caller owns the returned string */
void   value_print  (BloomValue v);   /* writes to stdout, no trailing newline */

const char *value_type_name(ValueType t);

/* ─── Equality comparison ───────────────────────────────────────────────────── */
int value_equals(BloomValue a, BloomValue b);

#endif /* VALUE_H */
