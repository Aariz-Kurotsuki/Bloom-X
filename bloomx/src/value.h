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
    VAL_CONTINUE, /* internal: signal from 'continue' statement */
    VAL_HANDLE,   /* Gate 3a: opaque foreign handle token (generation|slot) */
    VAL_REF       /* internal: `&variable` argument marker for FFI out-params */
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
/* len = logical items, cap >= len; _pad keeps the header 16 bytes so the
   BloomValue array that follows stays 8-byte aligned. */
typedef struct { int refs; int len; int cap; int _pad; } BxListHdr;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
struct BloomValue {
    ValueType type;
    union {
        long long  i;   /* VAL_INT  */
        unsigned long long h; /* VAL_HANDLE: token (generation<<32 | slot) */
        const char *ref;      /* VAL_REF: variable name owned by the chunk */
        double     f;   /* VAL_FLOAT */
        char      *s;   /* VAL_STR  — heap-owned */
        int        b;   /* VAL_BOOL */

        struct {                    /* VAL_LIST */
            BloomValue *items;      /* heap-owned flat array of items */
            int          len;
        } list;

        struct {                    /* VAL_FUNC */
            char    **param_names;  /* owned copies; for foreign: FfiFunc-owned, shared */
            int       pcount;
            int       min_args;     /* required params (lower arity bound) */
            ASTNode  *body;         /* tree-walker body (NULL when using VM) */
            Chunk    *chunk;        /* bytecode body (NULL when using tree-walker) */
            char     *name;         /* heap-owned function name */
            Env      *closure_env;  /* captured defining scope, or NULL */
            int       closure_weak; /* 1 when this binding lives in its own env */
            /* Exactly one member is live, discriminated by chunk == NULL:
               bytecode/user functions (chunk != NULL) own a heap doc string,
               foreign functions (chunk == NULL) point at their refcounted
               FfiFunc.  Keeping this a union is what keeps BloomValue at 72
               bytes; use ffi_is_foreign()/ffi_foreign_ptr() for the foreign
               arm and never read meta.doc on a foreign function. */
            union {
                char *doc;      /* heap-owned doc string, or NULL */
                void *foreign;  /* FfiFunc* for a foreign declaration */
            } meta;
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

/* Layout pin: the JIT/SJIT emit native code that strides value records by
   sizeof(BloomValue) and reads the tag at offset 0 / payload at offset 8.
   Growing the struct is an ABI decision that must revisit the native
   generators (see jit_math.c), not an accidental side effect. */
typedef char bx_value_size_check[sizeof(BloomValue) == 72 ? 1 : -1];

/* ─── Constructors ──────────────────────────────────────────────────────────── */
BloomValue val_int   (long long i);
BloomValue val_float (double f);
BloomValue val_str   (const char *s);   /* copies s */
/* P3 S3: replace *slot with a copy of host string `s`.  When *slot already
   holds a refcounted VAL_STR whose buffer is uniquely referenced (refs == 1)
   and big enough, the bytes are copied into that buffer in place: no
   allocation, no free, and the memory budget stays charged as before.  Any
   other case drops the old value and allocates a fresh copy, so a string the
   script kept (stored in a global/list/map or still referenced elsewhere) is
   never modified.  Returns 1 when the existing buffer was reused, 0 for a
   fresh copy. */
int val_str_set(BloomValue *slot, const char *s);
BloomValue val_bool  (int b);
BloomValue val_none  (void);
BloomValue val_handle(unsigned long long token); /* Gate 3a opaque handle token */
BloomValue val_ref   (const char *name);  /* internal: &variable marker (not owned) */
BloomValue val_return(BloomValue inner); /* heap-allocates inner copy */
BloomValue val_map_from_env(void *env);  /* snapshot of environment bindings as a map */
BloomValue val_map_empty(void);
void       map_set(BloomValue *m, const char *key, BloomValue val);
/* Fixed three-key map in one allocation; takes ownership of the values
   (the caller must NOT drop them).  Keys must be distinct. */
BloomValue val_map_of3(const char *k0, BloomValue v0,
                       const char *k1, BloomValue v1,
                       const char *k2, BloomValue v2);
void       map_set_take(BloomValue *m, char *key_owned, BloomValue *val_owned);
BloomValue map_get(BloomValue *m, const char *key);
int        map_has(BloomValue *m, const char *key);
/* Borrowed pointer to the stored value for `key` (no clone), or NULL. */
BloomValue *map_get_ptr(BloomValue *m, const char *key);
/* Hash used by map lookups (so callers can precompute field-name hashes). */
uint32_t   map_key_hash(const char *key);
/* Build a map directly from `n` distinct fields, taking ownership of each
   value in `vals` (no clone).  Allocates the exact capacity once instead of
   resizing per insert; `hashes[i]` must be map_key_hash(keys[i]). */
BloomValue val_map_from_fields(int n, const char *const *keys,
                               const uint32_t *hashes, BloomValue *vals);
/* Same, but `keys[i]` must be interned strings returned by str_intern();
   the map shares those immortal keys instead of copying them. */
BloomValue val_map_from_fields_interned(int n, const char *const *keys,
                                        const uint32_t *hashes,
                                        BloomValue *vals);
/* Mutable slot for `key` (copy-on-write first); NULL when the key is absent.
   The pointer stays valid until the map is grown or otherwise mutated. */
BloomValue *map_get_slot_cow(BloomValue *m, const char *key);
void       map_del(BloomValue *m, const char *key);

/* ─── Memory management ─────────────────────────────────────────────────────── */
BloomValue value_clone(BloomValue v);        /* copy: shares heap payloads (O(1)) */
void       value_drop (BloomValue *v);       /* release one reference, zero fields */

/* Inline scalar fast path for hot reads (slot/global/index reads, literals):
   scalars copy by value with no call; heap payloads go through value_clone. */
static inline BloomValue value_clone_fast(BloomValue v) {
    if (v.type == VAL_INT || v.type == VAL_FLOAT || v.type == VAL_BOOL ||
        v.type == VAL_NONE || v.type == VAL_HANDLE || v.type == VAL_REF)
        return v;
    return value_clone(v);
}

/* ─── Copy-on-write helpers ─────────────────────────────────────────────────── */
char       *bx_str_alloc(size_t len);        /* refcounted string of len chars + NUL */
void        bx_str_retain(char *s);
void        bx_str_release(char *s);
/* Number of UTF-8 code points in a refcounted string (BxStrHdr buffer).
   The count is cached in the header after the first call, and concat/append
   keep it up to date, so str.len stays O(1) for strings built by `+`. */
long long   bx_str_chars(const char *s);
/* Byte length from the refcounted string header (O(1)); 0 for NULL. */
int         bx_str_byte_len(const char *s);
/* New refcounted string a + b (both refcounted); the cached character count
   is carried over when both inputs already have one. */
char       *bx_str_concat(const char *a, const char *b);
/* Append n bytes to *ps in place when the buffer is uniquely referenced
   (refs == 1), growing geometrically; *ps is updated (the header may move).
   Returns 1 on success, 0 when shared/interned or too large. */
int         bx_str_append_inplace(char **ps, const char *tail, size_t n);
BloomValue  val_str_take(char *plain);       /* take ownership of a bx_ C string (freed) */
BloomValue  val_str_bytes(const char *bytes, size_t len); /* copy len raw bytes (NULs kept) */
/* Zero-copy hand-over: a producer that reserved val_str_prefix_bytes() bytes
   immediately before a malloc'd buffer can let BloomX place its string header
   there and adopt the buffer (buf[len] must be writable).  Ownership of the
   allocation (buf - val_str_prefix_bytes()) passes to BloomX. */
size_t      val_str_prefix_bytes(void);
BloomValue  val_str_adopt(char *buf, size_t len);
BloomValue *bx_list_alloc(int n);            /* refcounted items array, len n, VAL_NONE */
void        bx_list_retain(BloomValue *items);
void        bx_list_cow(BloomValue *v);      /* make v->list.items unshared */
BloomValue *bx_list_grow(BloomValue *v, int newlen); /* COW + resize + set len */
/* Phase 3 loop JIT: append one scalar item (vtype = VAL_INT/VAL_FLOAT/VAL_BOOL,
   payload bits) to a list BloomValue, COW-ing shared storage exactly like
   OP_PUSH_LIST.  v must already be VAL_LIST (native entry guard). */
void        bx_jit_list_push(BloomValue *v, int vtype, unsigned long long bits);
int         bx_list_sort_items(BloomValue *items, int len); /* shared list.sort: 1 = unsupported element type */

/* Chunk references are shared by VAL_FUNC clones and executing frames. */
void       chunk_retain (Chunk *c);
void       chunk_release(Chunk *c);

/* ─── String interning ───────────────────────────────────────────────────────── */
const char *str_intern(const char *s);   /* interned copy (see BxLitTable) */

/* D6: compile-time literal table.  One table is active per thread (TLS); an
   embedded instance owns its own table, swapped in by bx_vm_ctx_enter and out
   by bx_vm_ctx_leave, so its literals (and the pointer table) are freed when
   the instance is destroyed.  owned == 0 (CLI, host-side compiles, any table
   that is not an instance's) keeps strings alive for the process lifetime, as
   before.  Every field is plain data so enter/leave can move it by value. */
typedef struct BxLitTable {
    char **table;
    int    count;
    int    cap;
    int    owned;            /* 1: strings are freed by bx_lit_table_free */
} BxLitTable;

void bx_lit_table_get (BxLitTable *dst);   /* *dst = active table; TLS zeroed */
void bx_lit_table_set (BxLitTable *src);   /* active table = *src; *src zeroed */
void bx_lit_table_free(BxLitTable *t);     /* free table and, if owned, strings */

/* ─── Utilities ─────────────────────────────────────────────────────────────── */
int    value_truthy (BloomValue v);
char  *value_to_str (BloomValue v);   /* caller owns the returned string */
void   value_print  (BloomValue v);   /* writes to stdout, no trailing newline */

const char *value_type_name(ValueType t);

/* ─── Equality comparison ───────────────────────────────────────────────────── */
int value_equals(BloomValue a, BloomValue b);

#endif /* VALUE_H */
