/*
 * bloomx/value.c
 * BloomX runtime value system.
 *
 * Every BloomValue returned by eval_node is OWNED by the caller.
 * Use value_clone() to copy, value_drop() to release owned memory.
 */

#include "value.h"
#include "env.h"
#include "error.h"
#include "ffi.h"
#include "tls_cleanup.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ─── String interning (compile-time literals only) ────────────────────────── */
/* Thread-local (bx_tls.h): the active compile-time literal table.  In the CLI
   and outside an embedded instance it is not owned and lives for the process
   lifetime; an embedded instance swaps its own owned table in (D6). */
static BX_TLS BxLitTable g_lits;

/* ─── Refcounted string buffers ─────────────────────────────────────────────── */
/* The BxStrHdr sits right before the chars; refs < 0 marks an immortal
   (interned) literal.  Reading a variable only bumps refs. */

static char *str_alloc_raw(size_t len, int refs) {
    BxStrHdr *h = (BxStrHdr *)bx_malloc(sizeof(BxStrHdr) + len + 1);
    h->refs  = refs;
    h->len   = (int)len;
    h->cap   = (int)len;
    h->chars = -1;                       /* unknown until counted */
    char *d = (char *)(h + 1);
    d[len] = '\0';
    return d;
}

char *bx_str_alloc(size_t len) { return str_alloc_raw(len, 1); }

/* ─── UTF-8 code-point count (performance fix for str.len) ─────────────────── */
/* str.len used to scan the whole string byte by byte to count code points,
   which made `str.len` in a loop over a growing string O(n²).  The count is
   now cached in BxStrHdr.chars (see bx_str_chars); these helpers are only
   used to compute it once.  The decoding rules are identical to vm.c's
   bx_utf8_seq_len: invalid bytes count as one character each. */

/* Byte length of the UTF-8 sequence starting at p (1..4). */
static size_t str_utf8_seq_len(const unsigned char *p) {
    unsigned char c = p[0];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0)
        return (p[1] && (p[1] & 0xC0) == 0x80) ? 2 : 1;
    if ((c & 0xF0) == 0xE0)
        return (p[1] && (p[1] & 0xC0) == 0x80 &&
                p[2] && (p[2] & 0xC0) == 0x80) ? 3 : 1;
    if ((c & 0xF8) == 0xF0)
        return (p[1] && (p[1] & 0xC0) == 0x80 &&
                p[2] && (p[2] & 0xC0) == 0x80 &&
                p[3] && (p[3] & 0xC0) == 0x80) ? 4 : 1;
    return 1;
}

/* Code points in `bytes` bytes of a NUL-terminated string.  ASCII runs are
   skipped 8 bytes at a time; anything else is decoded with the UTF-8 rule. */
static size_t str_count_chars(const char *s, size_t bytes) {
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (i + 8 <= bytes) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ULL) break;
        i += 8;
    }
    while (i < bytes && p[i] < 0x80) i++;
    size_t n = i;
    while (i < bytes) {
        size_t adv = str_utf8_seq_len(p + i);
        if (adv > bytes - i) adv = 1;
        i += adv;
        n++;
    }
    return n;
}

int bx_str_byte_len(const char *s) {
    if (!s) return 0;
    return ((const BxStrHdr *)s)[-1].len;
}

long long bx_str_chars(const char *s) {
    if (!s) return 0;
    BxStrHdr *h = ((BxStrHdr *)s) - 1;
    if (h->chars < 0)
        h->chars = (int)str_count_chars(s, (size_t)h->len);
    return (long long)h->chars;
}

char *bx_str_concat(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    size_t la = strlen(a), lb = strlen(b);
    char *r = str_alloc_raw(la + lb, 1);
    memcpy(r, a, la);
    memcpy(r + la, b, lb + 1);
    BxStrHdr *ha = ((BxStrHdr *)a) - 1;
    BxStrHdr *hb = ((BxStrHdr *)b) - 1;
    if (ha->chars >= 0 && hb->chars >= 0) {
        BxStrHdr *hr = ((BxStrHdr *)r) - 1;
        hr->chars = ha->chars + hb->chars;
    }
    return r;
}

/* In-place append for `s = s + x` (OP_APPEND).  Only a uniquely referenced
   buffer (refs == 1) may grow, so a string shared with another variable, a
   list/map or an interned literal is never touched.  Capacity grows by
   doubling so n appends cost O(n) bytes copied overall instead of O(n^2). */
int bx_str_append_inplace(char **ps, const char *tail, size_t n) {
    if (!ps || !*ps) return 0;
    char *s = *ps;
    BxStrHdr *h = ((BxStrHdr *)s) - 1;
    if (h->refs != 1) return 0;
    size_t len = (size_t)h->len;
    if (len > (size_t)INT_MAX || n > (size_t)INT_MAX - len) return 0;
    size_t need = len + n;
    if (need > (size_t)h->cap) {
        size_t ncap = (size_t)h->cap * 2;
        if (ncap < need) ncap = need;
        if (ncap < 32) ncap = 32;
        if (ncap > (size_t)INT_MAX) ncap = (size_t)INT_MAX;
        if (ncap < need) return 0;
        h = (BxStrHdr *)bx_realloc(h, sizeof(BxStrHdr) + ncap + 1);
        h->cap = (int)ncap;
        s = (char *)(h + 1);
    }
    if (n > 0) memmove(s + len, tail, n);
    s[need] = '\0';
    h->len = (int)need;
    /* Keep the cached code-point count valid: adding a tail only adds its
       own code points.  An unknown count stays unknown. */
    if (h->chars >= 0)
        h->chars += (int)str_count_chars(tail, n);
    *ps = s;
    return 1;
}

void bx_str_retain(char *s) {
    if (!s) return;
    BxStrHdr *h = ((BxStrHdr *)s) - 1;
    if (h->refs > 0) h->refs++;
}

void bx_str_release(char *s) {
    if (!s) return;
    BxStrHdr *h = ((BxStrHdr *)s) - 1;
    if (h->refs < 0) return;             /* immortal interned literal */
    if (--h->refs == 0) bx_free(h);
}

/* A plain malloc'd C string owned by the caller (value_to_str and friends). */
static char *str_copy(const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    char *r = (char *)bx_malloc(len + 1);
    memcpy(r, s, len + 1);
    return r;
}

/* Refcounted copy of a C string (refs = 1). */
static char *str_new(const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    char *r = str_alloc_raw(len, 1);
    memcpy(r, s, len + 1);
    ((BxStrHdr *)r)[-1].chars = (int)str_count_chars(r, len);
    return r;
}

BloomValue val_str_take(char *plain) {
    BloomValue v;
    v.type = VAL_STR;
    /* Round 4, item E: takes ownership of `plain` immediately.  If the
       string allocation raises a memory-limit abort, `plain` is freed before
       the longjmp continues, so callers never leak the buffer. */
    ErrorGuard tg;
    error_guard_push(&tg);
    if (setjmp(tg.jmp) != 0) {
        error_guard_pop(&tg);
        bx_free(plain);
        error_rethrow();
    }
    v.s = str_new(plain ? plain : "");
    error_guard_pop(&tg);
    bx_free(plain);
    return v;
}

/* Refcounted copy of exactly len bytes; NUL bytes inside are kept and the
   header records the byte length (used for captured subprocess output). */
BloomValue val_str_bytes(const char *bytes, size_t len) {
    BloomValue v;
    v.type = VAL_STR;
    char *r = bx_str_alloc(len);
    if (len) memcpy(r, bytes, len);
    r[len] = '\0';
    v.s = r;
    return v;
}

size_t val_str_prefix_bytes(void) { return sizeof(BxStrHdr); }

BloomValue val_str_adopt(char *buf, size_t len) {
    BxStrHdr *h = ((BxStrHdr *)buf) - 1;
    h->refs  = 1;
    h->len   = (int)len;
    h->cap   = (int)len;
    h->chars = -1;
    buf[len] = '\0';
    BloomValue v;
    v.type = VAL_STR;
    v.s = buf;
    return v;
}

const char *str_intern(const char *s) {
    if (!s) s = "";
    BxLitTable *t = &g_lits;
    for (int i = 0; i < t->count; i++) {
        if (strcmp(t->table[i], s) == 0)
            return t->table[i];
    }
    if (t->count >= t->cap) {
        int new_cap = t->cap ? t->cap * 2 : 64;
        t->table = (char **)bx_realloc(t->table, (size_t)new_cap * sizeof(char *));
        t->cap = new_cap;
    }
    size_t len = strlen(s);
    char *lit = str_alloc_raw(len, -1);   /* refs < 0: never freed by value_drop */
    memcpy(lit, s, len + 1);
    ((BxStrHdr *)lit)[-1].chars = (int)str_count_chars(lit, len);
    /* Owned table (an embedded instance): bx_lit_table_free frees the string
       header at destroy.  Otherwise the literal stays alive for the process
       (and is registered so leak checkers treat it as reachable). */
    if (!t->owned)
        bx_immortal_add(((BxStrHdr *)lit) - 1);
    t->table[t->count] = lit;
    return t->table[t->count++];
}

/* D6: move the active table out to *dst (TLS becomes empty) / install *src as
   the active table (*src becomes empty).  Used by bx_vm_ctx_enter/leave. */
void bx_lit_table_get(BxLitTable *dst) {
    *dst = g_lits;
    memset(&g_lits, 0, sizeof g_lits);
}

void bx_lit_table_set(BxLitTable *src) {
    g_lits = *src;
    memset(src, 0, sizeof *src);
}

/* Free the pointer table and, when owned, every interned literal.  Strings
   were allocated by str_alloc_raw (header sits right before the chars). */
void bx_lit_table_free(BxLitTable *t) {
    if (!t) return;
    if (t->owned) {
        for (int i = 0; i < t->count; i++)
            if (t->table[i])
                bx_free(((BxStrHdr *)t->table[i]) - 1);
    }
    bx_free(t->table);
    memset(t, 0, sizeof *t);
}

/* Thread exit (tls_cleanup.c): free the pointer table.  For an unowned
   (CLI) table the literal strings stay alive (refs < 0) because chunks handed
   to another thread may still reference them; a table still owned by an
   instance at thread exit is freed with its strings. */
void bx_value_thread_cleanup(void) {
    bx_lit_table_free(&g_lits);
}

/* ─── Refcounted list buffers ───────────────────────────────────────────────── */

BloomValue *bx_list_alloc(int n) {
    BxListHdr *h = (BxListHdr *)bx_malloc(sizeof(BxListHdr) + (size_t)n * sizeof(BloomValue));
    h->refs = 1;
    h->len  = n;
    h->cap  = n;
    BloomValue *items = (BloomValue *)(h + 1);
    for (int i = 0; i < n; i++) items[i] = val_none();
    return items;
}

void bx_list_retain(BloomValue *items) {
    if (!items) return;
    ((BxListHdr *)items)[-1].refs++;
}

static void list_release(BloomValue *items) {
    if (!items) return;
    BxListHdr *h = ((BxListHdr *)items) - 1;
    if (--h->refs > 0) return;
    for (int i = 0; i < h->len; i++) value_drop(&items[i]);
    bx_free(h);
}

/* Make v->list.items unshared before an in-place mutation. */
void bx_list_cow(BloomValue *v) {
    if (!v || v->type != VAL_LIST || !v->list.items) return;
    BxListHdr *h = ((BxListHdr *)v->list.items) - 1;
    if (h->refs == 1) return;
    int n = h->len;
    BloomValue *fresh = bx_list_alloc(n);
    for (int i = 0; i < n; i++) fresh[i] = value_clone(v->list.items[i]);
    h->refs--;
    v->list.items = fresh;
    v->list.len   = n;
}

BloomValue *bx_list_grow(BloomValue *v, int newlen) {
    if (!v->list.items) {
        /* Empty list (items == NULL): reserve amortized capacity so a
           push loop does not reallocate for every item. */
        int cap = newlen > 8 ? newlen : 8;
        BxListHdr *h = (BxListHdr *)bx_malloc(sizeof(BxListHdr) +
                                              (size_t)cap * sizeof(BloomValue));
        h->refs = 1;
        h->len  = newlen;
        h->cap  = cap;
        BloomValue *items = (BloomValue *)(h + 1);
        for (int i = 0; i < newlen; i++) items[i] = val_none();
        v->list.items = items;
        v->list.len   = newlen;
        return items;
    }
    bx_list_cow(v);
    BxListHdr *h = ((BxListHdr *)v->list.items) - 1;
    int oldlen = h->len;
    if (h->cap < 0) h->cap = oldlen;   /* defensive: no header should have this */
    BloomValue *items = (BloomValue *)(h + 1);
    if (newlen > h->cap) {
        /* Amortized growth: capacity doubles (minimum 8), never below the
           requested length.  The logical length in BxListHdr stays len;
           value_drop/COW only ever touch the first len items. */
        int newcap = h->cap > 0 ? h->cap : 8;
        while (newcap < newlen) {
            if (newcap > INT_MAX / 2) { newcap = newlen; break; }
            newcap *= 2;
        }
        h = (BxListHdr *)bx_realloc(h, sizeof(BxListHdr) +
                                   (size_t)newcap * sizeof(BloomValue));
        h->cap = newcap;
        items = (BloomValue *)(h + 1);
    }
    for (int i = oldlen; i < newlen; i++) items[i] = val_none();
    h->len = newlen;
    v->list.items = items;
    v->list.len   = newlen;
    return items;
}

/* Phase 3 loop JIT: append one scalar item to *v (see value.h). */
void bx_jit_list_push(BloomValue *v, int vtype, unsigned long long bits) {
    if (!v || v->type != VAL_LIST) return;
    if (vtype != VAL_INT && vtype != VAL_FLOAT && vtype != VAL_BOOL) return;
    int new_len = v->list.len + 1;
    BloomValue *items = bx_list_grow(v, new_len);
    BloomValue nv = val_none();
    nv.type = (ValueType)vtype;
    if (vtype == VAL_FLOAT) {
        double d;
        memcpy(&d, &bits, sizeof(d));
        nv.f = d;
    } else if (vtype == VAL_INT) {
        nv.i = (long long)bits;
    } else {
        nv.b = (bits != 0) ? 1 : 0;
    }
    items[new_len - 1] = nv;
}

/* Comparator for list.sort(): numbers first (numeric ascending), strings next (lexicographic). */
static int bloom_value_list_sort_cmp(const void *pa, const void *pb) {
    const BloomValue *a = (const BloomValue *)pa;
    const BloomValue *b = (const BloomValue *)pb;

    int catA = (a->type == VAL_INT || a->type == VAL_FLOAT) ? 0 :
               (a->type == VAL_STR) ? 1 : 2;
    int catB = (b->type == VAL_INT || b->type == VAL_FLOAT) ? 0 :
               (b->type == VAL_STR) ? 1 : 2;

    if (catA != catB) return catA - catB;

    if (catA == 0) {
        /* Compare integers exactly: converting int64 to double loses the low
           bits above 2^53, so 9007199254740993 and ...992 compared equal and
           came out unsorted.  When either side is a float, long double (64-bit
           mantissa on x86) represents both the int64 and the double exactly. */
        if (a->type == VAL_INT && b->type == VAL_INT) {
            if (a->i < b->i) return -1;
            if (a->i > b->i) return 1;
            return 0;
        }
        long double da = (a->type == VAL_INT) ? (long double)a->i : (long double)a->f;
        long double db = (b->type == VAL_INT) ? (long double)b->i : (long double)b->f;
        if (da < db) return -1;
        if (da > db) return 1;
        return 0;
    }

    if (catA == 1) {
        return strcmp(a->s, b->s);
    }

    return 0;
}

/* Shared in-place sort for list.sort(): the single routine both the VM
   opcode and SJIT native code call, so the same qsort/comparator runs.
   Returns 1 (without sorting) if any element is not int/float/str, else 0.
   Callers do the len<=1 early-out (which deliberately skips the type check)
   and bx_list_cow() themselves, exactly as before. */
int bx_list_sort_items(BloomValue *items, int len) {
    for (int i = 0; i < len; i++) {
        ValueType t = items[i].type;
        if (!(t == VAL_INT || t == VAL_FLOAT || t == VAL_STR)) return 1;
    }
    qsort(items, (size_t)len, sizeof(BloomValue), bloom_value_list_sort_cmp);
    return 0;
}

/* ─── Constructors ──────────────────────────────────────────────────────────── */

BloomValue val_int(long long i)  { BloomValue v; v.type = VAL_INT;   v.i = i;           return v; }
BloomValue val_float(double f)   { BloomValue v; v.type = VAL_FLOAT; v.f = f;           return v; }
BloomValue val_bool(int b)       { BloomValue v; v.type = VAL_BOOL;  v.b = b ? 1 : 0;  return v; }
BloomValue val_none(void)        { BloomValue v; v.type = VAL_NONE;                     return v; }
BloomValue val_handle(unsigned long long token) {
    BloomValue v;
    memset(&v, 0, sizeof(v));
    v.type = VAL_HANDLE;
    v.h    = token;
    return v;
}
BloomValue val_ref(const char *name) {
    BloomValue v;
    memset(&v, 0, sizeof(v));
    v.type = VAL_REF;
    v.ref  = name;
    return v;
}

BloomValue val_str(const char *s) {
    BloomValue v;
    v.type = VAL_STR;
    v.s    = str_new(s);
    return v;
}

int val_str_set(BloomValue *slot, const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    if (slot->type == VAL_STR && slot->s) {
        BxStrHdr *h = ((BxStrHdr *)slot->s) - 1;
        if (h->refs == 1 && len <= (size_t)h->cap) {
            memcpy(slot->s, s, len + 1);
            h->len = (int)len;
            h->chars = -1;                  /* recount lazily */
            return 1;
        }
    }
    value_drop(slot);
    *slot = val_none();                     /* clean state if val_str aborts */
    *slot = val_str(s);
    return 0;
}

BloomValue val_return(BloomValue inner) {
    BloomValue v;
    v.type = VAL_RETURN;
    v.ret  = (BloomValue *)bx_malloc(sizeof(BloomValue));
    *v.ret = value_clone(inner);
    return v;
}

static void map_init_blank(BloomValue *v) {
    v->type = VAL_MAP;
    v->map.keys = NULL;
    v->map.vals = NULL;
    v->map.states = NULL;
    v->map.len = 0;
    v->map.cap = 0;
    v->map.order = NULL;
    v->map.order_len = 0;
    v->map.order_cap = 0;
    v->map.gen = 0;
    v->map.rc = NULL;
}

/* One allocation holds every non-empty map's arrays and its refcount:
     keys[cap] | vals[cap] | states[cap] | order[order_cap] | rc
   `keys` is therefore the base pointer handed to bx_free(); order_cap always
   equals cap for maps built here, so order never needs to grow separately.
   An empty map (cap == 0) keeps only a standalone rc allocation. */
static void map_storage_alloc(int cap, int order_cap,
                              char ***out_keys, BloomValue **out_vals,
                              uint8_t **out_states, int **out_order,
                              int **out_rc) {
    size_t off_vals   = (size_t)cap * sizeof(char *);
    size_t off_states = off_vals + (size_t)cap * sizeof(BloomValue);
    size_t off_order  = (off_states + (size_t)cap + 3u) & ~(size_t)3u;
    size_t off_rc     = off_order + (size_t)order_cap * sizeof(int);
    size_t total      = off_rc + sizeof(int);
    unsigned char *base = (unsigned char *)bx_calloc(1, total);
    *out_keys   = (char **)base;
    *out_vals   = (BloomValue *)(base + off_vals);
    *out_states = (uint8_t *)(base + off_states);
    *out_order  = (int *)(base + off_order);
    *out_rc     = (int *)(base + off_rc);
    **out_rc = 1;
}

BloomValue val_map_empty(void) {
    BloomValue v;
    map_init_blank(&v);
    v.map.rc = (int *)bx_malloc(sizeof(int));
    *v.map.rc = 1;
    return v;
}

static uint32_t fnv1a_hash_u32(const char *s) {
    uint32_t h = 2166136261u;
    while (s && *s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static int map_find_slot(BloomValue *m, const char *key) {
    if (!m || m->type != VAL_MAP || !key || m->map.cap == 0) return -1;
    uint32_t h = fnv1a_hash_u32(key);
    int mask = m->map.cap - 1;
    int idx = (int)(h & (uint32_t)mask);

    while (1) {
        uint8_t st = m->map.states[idx];
        if (st == 0 /* EMPTY */) return -1;
        if (st == 1 /* LIVE */ && strcmp(m->map.keys[idx], key) == 0) return idx;
        idx = (idx + 1) & mask;
    }
}

/* Make m's map storage unshared before an in-place mutation. */
static void map_cow(BloomValue *m) {
    if (!m || m->type != VAL_MAP || !m->map.rc) return;
    if (*m->map.rc == 1) return;

    BloomValue r;
    map_init_blank(&r);
    r.map.len       = m->map.len;
    r.map.cap       = m->map.cap;
    r.map.order_len = m->map.order_len;
    r.map.order_cap = m->map.cap;
    r.map.gen       = m->map.gen;
    if (m->map.cap > 0) {
        map_storage_alloc(m->map.cap, m->map.cap,
                          &r.map.keys, &r.map.vals, &r.map.states,
                          &r.map.order, &r.map.rc);
        for (int i = 0; i < m->map.cap; i++) {
            r.map.states[i] = m->map.states[i];
            if (m->map.states[i] == 1) {
                r.map.keys[i] = m->map.keys[i];
                bx_str_retain(r.map.keys[i]);
                r.map.vals[i] = value_clone(m->map.vals[i]);
            }
        }
        if (m->map.order_len > 0)
            memcpy(r.map.order, m->map.order,
                   (size_t)m->map.order_len * sizeof(int));
    } else {
        r.map.rc = (int *)bx_malloc(sizeof(int));
        *r.map.rc = 1;
    }
    (*m->map.rc)--;
    *r.map.rc = 1;
    *m = r;
}

static void map_resize(BloomValue *m, int new_cap) {
    char **old_keys = m->map.keys;
    BloomValue *old_vals = m->map.vals;
    uint8_t *old_states = m->map.states;
    int old_cap = m->map.cap;
    int *old_order = m->map.order;
    int *old_rc = m->map.rc;
    int old_order_len = m->map.order_len;

    char **new_keys;
    BloomValue *new_vals;
    uint8_t *new_states;
    int *new_order;
    int *new_rc;
    map_storage_alloc(new_cap, new_cap,
                      &new_keys, &new_vals, &new_states, &new_order, &new_rc);

    m->map.keys = new_keys;
    m->map.vals = new_vals;
    m->map.states = new_states;
    m->map.cap = new_cap;
    m->map.order = new_order;
    m->map.order_cap = new_cap;
    m->map.order_len = 0;
    m->map.rc = new_rc;

    int mask = new_cap - 1;
    for (int oi = 0; oi < old_order_len; oi++) {
        int old_slot = old_order[oi];
        if (old_states[old_slot] != 1) continue;
        const char *key = old_keys[old_slot];
        BloomValue val = old_vals[old_slot];

        uint32_t h = fnv1a_hash_u32(key);
        int idx = (int)(h & (uint32_t)mask);
        while (new_states[idx] == 1) idx = (idx + 1) & mask;

        new_keys[idx] = old_keys[old_slot]; /* move ownership */
        new_vals[idx] = val;                 /* move owned BloomValue payload */
        new_states[idx] = 1;

        m->map.order[m->map.order_len++] = idx;
    }

    if (old_cap > 0 && old_keys) bx_free(old_keys);
    else bx_free(old_rc);
}

void map_set(BloomValue *m, const char *key, BloomValue val) {
    if (!m || m->type != VAL_MAP || !key) return;
    map_cow(m);

    /* Resize if load factor exceeds 75%. */
    if (m->map.cap == 0) {
        map_resize(m, 8);
    } else if ((m->map.len + 1) * 4 >= m->map.cap * 3) {
        map_resize(m, m->map.cap * 2);
    }

    uint32_t h = fnv1a_hash_u32(key);
    int mask = m->map.cap - 1;
    int idx = (int)(h & (uint32_t)mask);
    int first_dead = -1;

    while (1) {
        uint8_t st = m->map.states[idx];
        if (st == 1 /* LIVE */) {
            if (strcmp(m->map.keys[idx], key) == 0) {
                value_drop(&m->map.vals[idx]);
                m->map.vals[idx] = value_clone(val);
                return;
            }
        } else if (st == 2 /* DEAD */) {
            if (first_dead < 0) first_dead = idx;
        } else { /* EMPTY */
            int ins = (first_dead >= 0) ? first_dead : idx;
            m->map.keys[ins] = str_new(key);
            m->map.vals[ins] = value_clone(val);
            m->map.states[ins] = 1;
            m->map.len++;

            /* order_cap == cap and len < cap, so the order array has room. */
            m->map.order[m->map.order_len++] = ins;
            m->map.gen++;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

/* Build a map with exactly three distinct keys in one storage allocation.
   Takes ownership of the three values (no clone, no drop by the caller) —
   the fast path for fixed-shape results such as proc.run():
       #{ "stdout": ..., "stderr": ..., "exit_code": ... }
   Compared with val_map_empty() + 3 x map_set() this skips the standalone
   refcount allocation, the initial resize, the copy-on-write checks and
   the value clones. */
BloomValue val_map_of3(const char *k0, BloomValue v0,
                       const char *k1, BloomValue v1,
                       const char *k2, BloomValue v2) {
    /* Round 4, item E: the map is built in `m` and the three values are moved
       out of `vs` one at a time; a memory-limit abort frees the partial map
       plus every value not yet stored.  `m`, `vs` and `stored` are volatile
       so the cleanup sees their real values after the longjmp. */
    volatile BloomValue m;
    volatile BloomValue vs[3] = { v0, v1, v2 };
    volatile int stored = 0;
    map_init_blank((BloomValue *)&m);
    ErrorGuard g;
    error_guard_push(&g);
    if (setjmp(g.jmp) != 0) {
        error_guard_pop(&g);
        value_drop((BloomValue *)&m);
        for (int j = stored; j < 3; j++) value_drop((BloomValue *)&vs[j]);
        error_rethrow();
    }
    map_storage_alloc(8, 8, (char ***)&m.map.keys, (BloomValue **)&m.map.vals,
                      (uint8_t **)&m.map.states, (int **)&m.map.order,
                      (int **)&m.map.rc);
    m.map.cap = 8;
    m.map.order_cap = 8;
    const char *ks[3] = { k0, k1, k2 };
    int mask = 7;
    for (int i = 0; i < 3; i++) {
        uint32_t h = fnv1a_hash_u32(ks[i]);
        int idx = (int)(h & (uint32_t)mask);
        while (m.map.states[idx] == 1) idx = (idx + 1) & mask;
        m.map.keys[idx] = str_new(ks[i]);
        m.map.vals[idx] = (BloomValue)vs[i];
        m.map.states[idx] = 1;
        m.map.order[m.map.order_len++] = idx;
        m.map.len++;
        stored = i + 1;
    }
    error_guard_pop(&g);
    m.map.gen = 3;
    BloomValue r = (BloomValue)m;
    return r;
}

/* Insert taking ownership of the key string and *val_owned (no clone). */
void map_set_take(BloomValue *m, char *key_owned, BloomValue *val_owned) {
    if (!m || m->type != VAL_MAP || !key_owned || !val_owned) return;
    /* R1: grow / copy-on-write FIRST.  These are the only steps below that can
       raise a memory-limit abort (bx_malloc/bx_realloc).  Until str_new()
       succeeds the caller still owns key_owned and *val_owned, so its abort
       cleanup can free/drop them; after str_new() the plain buffer is freed
       and the insert performs no allocation at all. */
    map_cow(m);

    /* Resize if load factor exceeds 75%. */
    if (m->map.cap == 0) {
        map_resize(m, 8);
    } else if ((m->map.len + 1) * 4 >= m->map.cap * 3) {
        map_resize(m, m->map.cap * 2);
    }

    /* Map keys are refcounted string headers; take a refcounted copy of the
       caller's plain owned string and release the plain buffer. */
    char *key = str_new(key_owned);
    bx_free(key_owned);

    uint32_t h = fnv1a_hash_u32(key);
    int mask = m->map.cap - 1;
    int idx = (int)(h & (uint32_t)mask);
    int first_dead = -1;

    while (1) {
        uint8_t st = m->map.states[idx];
        if (st == 1 /* LIVE */) {
            if (strcmp(m->map.keys[idx], key) == 0) {
                value_drop(&m->map.vals[idx]);
                m->map.vals[idx] = *val_owned;
                *val_owned = val_none();
                bx_str_release(key);
                return;
            }
        } else if (st == 2 /* DEAD */) {
            if (first_dead < 0) first_dead = idx;
        } else { /* EMPTY */
            int ins = (first_dead >= 0) ? first_dead : idx;
            m->map.keys[ins] = key;
            m->map.vals[ins] = *val_owned;
            *val_owned = val_none();
            m->map.states[ins] = 1;
            m->map.len++;

            /* order_cap == cap and len < cap, so the order array has room. */
            m->map.order[m->map.order_len++] = ins;
            m->map.gen++;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

BloomValue map_get(BloomValue *m, const char *key) {
    if (!m || m->type != VAL_MAP || !key) return val_none();
    int slot = map_find_slot(m, key);
    if (slot < 0) return val_none();
    return value_clone(m->map.vals[slot]);
}

BloomValue *map_get_slot_cow(BloomValue *m, const char *key) {
    if (!m || m->type != VAL_MAP || !key) return NULL;
    if (map_find_slot(m, key) < 0) return NULL;
    map_cow(m);
    int slot = map_find_slot(m, key);
    if (slot < 0) return NULL;
    return &m->map.vals[slot];
}

int map_has(BloomValue *m, const char *key) {
    if (!m || m->type != VAL_MAP || !key) return 0;
    return map_find_slot(m, key) >= 0;
}

BloomValue *map_get_ptr(BloomValue *m, const char *key) {
    if (!m || m->type != VAL_MAP || !key) return NULL;
    int slot = map_find_slot(m, key);
    return slot < 0 ? NULL : &m->map.vals[slot];
}

uint32_t map_key_hash(const char *key) {
    return fnv1a_hash_u32(key);
}

static BloomValue val_map_from_fields_impl(int n, const char *const *keys,
                                           const uint32_t *hashes,
                                           BloomValue *vals, int interned) {
    BloomValue v;
    map_init_blank(&v);
    if (n <= 0) {
        v.map.rc = (int *)bx_malloc(sizeof(int));
        *v.map.rc = 1;
        return v;
    }
    /* Smallest power-of-two capacity that holds n fields below the 75% load
       factor map_set() enforces, so the map never resizes while filling. */
    int cap = 8;
    while (n * 4 >= cap * 3) cap *= 2;
    map_storage_alloc(cap, cap, &v.map.keys, &v.map.vals, &v.map.states,
                      &v.map.order, &v.map.rc);
    v.map.cap    = cap;
    v.map.order_cap = cap;
    int mask = cap - 1;
    for (int i = 0; i < n; i++) {
        int idx = (int)(hashes[i] & (uint32_t)mask);
        while (v.map.states[idx] == 1) idx = (idx + 1) & mask;
        if (interned) {
            v.map.keys[idx] = (char *)keys[i];
            bx_str_retain(v.map.keys[idx]);
        } else {
            v.map.keys[idx] = str_new(keys[i]);
        }
        v.map.vals[idx]   = vals[i];   /* ownership moves into the map */
        v.map.states[idx] = 1;
        v.map.order[i]    = idx;
    }
    v.map.len = n;
    v.map.order_len = n;
    v.map.gen = n;
    return v;
}

BloomValue val_map_from_fields(int n, const char *const *keys,
                               const uint32_t *hashes, BloomValue *vals) {
    return val_map_from_fields_impl(n, keys, hashes, vals, 0);
}

BloomValue val_map_from_fields_interned(int n, const char *const *keys,
                                        const uint32_t *hashes,
                                        BloomValue *vals) {
    return val_map_from_fields_impl(n, keys, hashes, vals, 1);
}

void map_del(BloomValue *m, const char *key) {
    if (!m || m->type != VAL_MAP || !key) return;
    int slot = map_find_slot(m, key);
    if (slot < 0) return;
    map_cow(m);
    slot = map_find_slot(m, key);

    /* Remove from insertion-order list. */
    for (int i = 0; i < m->map.order_len; i++) {
        if (m->map.order[i] == slot) {
            for (int j = i; j < m->map.order_len - 1; j++) {
                m->map.order[j] = m->map.order[j + 1];
            }
            m->map.order_len--;
            m->map.gen++;
            break;
        }
    }

    bx_str_release(m->map.keys[slot]);
    m->map.keys[slot] = NULL;
    value_drop(&m->map.vals[slot]);
    m->map.states[slot] = 2 /* DEAD */;
    m->map.len--;
}

/* ─── Snapshot environment bindings as a map (for namespaced imports) ───────── */
BloomValue val_map_from_env(void *env_ptr) {
    BloomValue m = val_map_empty();
    Env *env = (Env *)env_ptr;
    if (!env) return m;
    for (int i = 0; i < env->capacity; i++) {
        if (env->states[i] != 1 /* LIVE */) continue;
        const char *key = env->keys[i];
        if (!key || key[0] == '\x01') continue;  /* skip compiler temporaries */
        map_set(&m, key, env->values[i]);
    }
    return m;
}

/* ─── Deep copy ─────────────────────────────────────────────────────────────── */

BloomValue value_clone(BloomValue v) {
    switch (v.type) {
        case VAL_INT:
        case VAL_FLOAT:
        case VAL_BOOL:
        case VAL_NONE:
        case VAL_HANDLE:
        case VAL_REF:
            return v;

        case VAL_STR: {
            BloomValue r = v;
            bx_str_retain(r.s);
            return r;
        }

        case VAL_LIST: {
            /* Share the items array; a mutation COWs it (bx_list_cow). */
            BloomValue r = v;
            bx_list_retain(r.list.items);
            return r;
        }

        case VAL_MAP: {
            BloomValue r = v;
            if (r.map.rc) (*r.map.rc)++;
            return r;
        }

        case VAL_FUNC: {
            /* Foreign functions keep their immutable name/param_names in the
               refcounted FfiFunc; clones share them (no strdup per read/call). */
            if (ffi_is_foreign(&v)) {
                BloomValue r = v;
                ffi_func_retain(r.func.meta.foreign);
                return r;
            }
            if (bx_hostfn_is(&v)) {
                /* Host function: name lives in the refcounted BxHostFn. */
                BloomValue r = v;
                bx_hostfn_retain(r.func.meta.foreign);
                return r;
            }
            if (v.func.chunk) {
                /* Bytecode function: the chunk owns name/doc/param_names, so a
                   clone shares them and only retains the chunk/env (O(1), no
                   allocation). */
                BloomValue r = v;
                chunk_retain(r.func.chunk);
                r.func.closure_weak = 0;
                if (r.func.closure_env) env_retain(r.func.closure_env);
                return r;
            }
            /* R5: chunkless fallback copies name/doc/param_names with
               bx_malloc/str_copy, which can raise a memory-limit abort.  Keep
               the partial copies in volatile locals so the guard frees them
               before rethrowing. */
            volatile char  *g_name   = NULL;
            volatile char  *g_doc    = NULL;
            char ** volatile g_params = NULL;
            volatile int    g_copied = 0;
            ErrorGuard fg;
            error_guard_push(&fg);
            if (setjmp(fg.jmp) != 0) {
                error_guard_pop(&fg);
                bx_free((void *)g_name);
                bx_free((void *)g_doc);
                if (g_params) {
                    for (int i = 0; i < g_copied; i++)
                        bx_free(g_params[i]);
                    bx_free(g_params);
                }
                error_rethrow();
            }
            g_name = str_copy(v.func.name);
            g_doc  = v.func.meta.doc ? str_copy(v.func.meta.doc) : NULL;
            g_params = (char **)bx_malloc(v.func.pcount * sizeof(char *));
            for (int i = 0; i < v.func.pcount; i++) {
                g_params[i] = str_copy(v.func.param_names[i]);
                g_copied = i + 1;
            }
            BloomValue r;
            r.type             = VAL_FUNC;
            r.func.pcount      = v.func.pcount;
            r.func.min_args    = v.func.min_args;
            r.func.body        = v.func.body;
            r.func.chunk       = NULL;
            r.func.name        = (char *)g_name;
            r.func.meta.doc    = (char *)g_doc;
            r.func.param_names = (char **)g_params;
            r.func.closure_env = v.func.closure_env;
            r.func.closure_weak = 0;
            if (r.func.closure_env) env_retain(r.func.closure_env);
            error_guard_pop(&fg);
            return r;
        }

        case VAL_RETURN: {
            BloomValue r;
            r.type = VAL_RETURN;
            r.ret  = (BloomValue *)bx_malloc(sizeof(BloomValue));
            *r.ret = value_clone(*v.ret);
            return r;
        }

        case VAL_BREAK:
        case VAL_CONTINUE:
            return v;
    }
    return val_none();
}

/* ─── Free owned memory ─────────────────────────────────────────────────────── */

void value_drop(BloomValue *v) {
    if (!v) return;
    switch (v->type) {
        case VAL_STR:
            bx_str_release(v->s);
            v->s = NULL;
            break;

        case VAL_LIST:
            list_release(v->list.items);
            v->list.items = NULL;
            v->list.len   = 0;
            break;

        case VAL_FUNC:
            if (ffi_is_foreign(v)) {
                /* name/param_names belong to FfiFunc; clones only own a ref. */
                ffi_func_release(v->func.meta.foreign);
            } else if (bx_hostfn_is(v)) {
                /* name belongs to BxHostFn; clones only own a ref. */
                bx_hostfn_release(v->func.meta.foreign);
            } else if (v->func.chunk) {
                /* name/doc/param_names are owned by the chunk. */
                chunk_release(v->func.chunk);
                if (v->func.closure_env && !v->func.closure_weak) env_release(v->func.closure_env);
            } else {
                /* Defensive fallback: chunkless non-foreign function owns its
                   own metadata copies. */
                bx_free(v->func.name);
                bx_free(v->func.meta.doc);
                for (int i = 0; i < v->func.pcount; i++)
                    bx_free(v->func.param_names[i]);
                bx_free(v->func.param_names);
                if (v->func.closure_env && !v->func.closure_weak) env_release(v->func.closure_env);
            }
            v->func.closure_env = NULL;
            v->func.closure_weak = 0;
            v->func.name        = NULL;
            v->func.meta.foreign = NULL;
            v->func.param_names = NULL;
            v->func.chunk       = NULL;
            break;

        case VAL_MAP:
            if (v->map.rc && --(*v->map.rc) > 0) {
                v->map.rc = NULL;
                v->map.keys = NULL;
                v->map.vals = NULL;
                v->map.states = NULL;
                v->map.order = NULL;
                v->map.len = 0;
                v->map.cap = 0;
                v->map.order_len = 0;
                v->map.order_cap = 0;
                v->map.gen = 0;
                break;
            }
            for (int i = 0; i < v->map.cap; i++) {
                if (v->map.states && v->map.states[i] == 1 /* LIVE */) {
                    bx_str_release(v->map.keys[i]);
                    value_drop(&v->map.vals[i]);
                }
            }
            if (v->map.cap > 0 && v->map.keys) bx_free(v->map.keys);
            else bx_free(v->map.rc);
            v->map.keys = NULL;
            v->map.vals = NULL;
            v->map.states = NULL;
            v->map.order = NULL;
            v->map.rc = NULL;
            v->map.len = 0;
            v->map.cap = 0;
            v->map.order_len = 0;
            v->map.order_cap = 0;
            v->map.gen = 0;
            break;

        case VAL_RETURN:
            if (v->ret) {
                value_drop(v->ret);
                bx_free(v->ret);
                v->ret = NULL;
            }
            break;

        default:
            break;
    }
}

/* ─── Truthy test ───────────────────────────────────────────────────────────── */

int value_truthy(BloomValue v) {
    switch (v.type) {
        case VAL_INT:   return v.i != 0;
        case VAL_FLOAT: return v.f != 0.0;
        case VAL_STR:   return v.s && v.s[0] != '\0';
        case VAL_BOOL:  return v.b;
        case VAL_NONE:  return 0;
        case VAL_HANDLE: return 1;   /* a live handle is always truthy */
        case VAL_REF:   return 0;
        case VAL_LIST:  return v.list.len > 0;
        case VAL_MAP:   return v.map.len > 0;
        default:        return 1;
    }
}

/* ─── Convert to display string (caller must free) ─────────────────────────── */

char *value_to_str(BloomValue v) {
    char buf[128];
    switch (v.type) {
        case VAL_INT:
            snprintf(buf, sizeof(buf), "%lld", v.i);
            return str_copy(buf);

        case VAL_FLOAT: {
            snprintf(buf, sizeof(buf), "%.17g", v.f);
            /* Keep the int/float distinction visible: an integral or
               fixed-point float always shows a decimal point (10.0, not 10).
               Exponent forms (1e+20), inf and nan are left as printed. */
            if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E') &&
                !strchr(buf, 'n') && !strchr(buf, 'i')) {
                size_t bl = strlen(buf);
                if (bl + 2 < sizeof(buf)) { buf[bl] = '.'; buf[bl + 1] = '0'; buf[bl + 2] = '\0'; }
            }
            return str_copy(buf);
        }

        case VAL_STR:
            return str_copy(v.s ? v.s : "");

        case VAL_BOOL:
            return str_copy(v.b ? "true" : "false");

        case VAL_NONE:
            return str_copy("none");

        case VAL_HANDLE:
            return str_copy("handle");

        case VAL_REF:
            return str_copy("ref");

        case VAL_FUNC:
            snprintf(buf, sizeof(buf), "<function %s>", v.func.name ? v.func.name : "?");
            return str_copy(buf);

        case VAL_LIST: {
            /* Round 4, item E: a memory-limit abort inside bx_malloc /
               bx_realloc / the recursive value_to_str() frees the partial
               buffer and the item string held here. */
            size_t volatile cap = 64;
            size_t pos = 0;
            char *volatile out = NULL;
            char *volatile item_s = NULL;
            ErrorGuard lg;
            error_guard_push(&lg);
            if (setjmp(lg.jmp) != 0) {
                error_guard_pop(&lg);
                if (item_s) bx_free((void *)item_s);
                if (out) bx_free((void *)out);
                error_rethrow();
            }
            out = (char *)bx_malloc(cap);

            out[pos++] = '[';
            for (int i = 0; i < v.list.len; i++) {
                BloomValue it = v.list.items[i];
                item_s = value_to_str(it);
                size_t item_len = strlen((const char *)item_s);
                while (pos + item_len + 4 >= cap) {
                    cap *= 2;
                    out = (char *)bx_realloc((void *)out, cap);
                }
                if (it.type == VAL_STR) {
                    out[pos++] = '"';
                    memcpy((char *)out + pos, (const char *)item_s, item_len); pos += item_len;
                    out[pos++] = '"';
                } else {
                    memcpy((char *)out + pos, (const char *)item_s, item_len); pos += item_len;
                }
                bx_free((void *)item_s); item_s = NULL;
                if (i < v.list.len - 1) { out[pos++] = ','; out[pos++] = ' '; }
            }
            out[pos++] = ']';
            out[pos]   = '\0';
            error_guard_pop(&lg);
            return (char *)out;
        }
        case VAL_MAP: {
            /* Round 4, item E: see VAL_LIST above. */
            size_t volatile cap = 64;
            size_t pos = 0;
            char *volatile out = NULL;
            char *volatile item_s = NULL;
            ErrorGuard mg;
            error_guard_push(&mg);
            if (setjmp(mg.jmp) != 0) {
                error_guard_pop(&mg);
                if (item_s) bx_free((void *)item_s);
                if (out) bx_free((void *)out);
                error_rethrow();
            }
            out = (char *)bx_malloc(cap);
            out[pos++] = '#';
            out[pos++] = '{';
            for (int oi = 0; oi < v.map.order_len; oi++) {
                int slot = v.map.order[oi];
                const char *key = v.map.keys[slot];
                BloomValue val = v.map.vals[slot];
                item_s = value_to_str(val);
                size_t key_len = strlen(key);
                size_t item_len = strlen((const char *)item_s);
                while (pos + key_len + item_len + 8 >= cap) {
                    cap *= 2;
                    out = (char *)bx_realloc((void *)out, cap);
                }
                out[pos++] = '"';
                memcpy((char *)out + pos, key, key_len); pos += key_len;
                out[pos++] = '"';
                out[pos++] = ':';
                out[pos++] = ' ';
                if (val.type == VAL_STR) out[pos++] = '"';
                memcpy((char *)out + pos, (const char *)item_s, item_len); pos += item_len;
                if (val.type == VAL_STR) out[pos++] = '"';
                if (oi < v.map.order_len - 1) { out[pos++] = ','; out[pos++] = ' '; }
                bx_free((void *)item_s); item_s = NULL;
            }
            out[pos++] = '}';
            out[pos] = '\0';
            error_guard_pop(&mg);
            return (char *)out;
        }

        default:
            return str_copy("<unknown>");
    }
}

/* ─── Print to stdout (no newline) ─────────────────────────────────────────── */

void value_print(BloomValue v) {
    char *s = value_to_str(v);
    printf("%s", s);
    bx_free(s);
}

/* ─── Type name ─────────────────────────────────────────────────────────────── */

const char *value_type_name(ValueType t) {
    switch (t) {
        case VAL_INT:    return "int";
        case VAL_FLOAT:  return "float";
        case VAL_STR:    return "str";
        case VAL_BOOL:   return "bool";
        case VAL_NONE:   return "none";
        case VAL_LIST:   return "list";
        case VAL_FUNC:   return "func";
        case VAL_MAP:    return "map";
        case VAL_RETURN: return "return";
        case VAL_BREAK:  return "break";
        case VAL_CONTINUE: return "continue";
        case VAL_HANDLE:   return "handle";
        case VAL_REF:      return "ref";
        default:           return "unknown";
    }
}

/* ─── Equality comparison ───────────────────────────────────────────────────── */

int value_equals(BloomValue a, BloomValue b) {
    if (a.type != b.type) return 0;
    switch (a.type) {
        case VAL_INT:    return a.i == b.i;
        case VAL_FLOAT:  return a.f == b.f;
        case VAL_BOOL:   return a.b == b.b;
        case VAL_NONE:   return 1;
        case VAL_STR:    return strcmp(a.s, b.s) == 0;
        case VAL_LIST:
            if (a.list.len != b.list.len) return 0;
            for (int i = 0; i < a.list.len; i++) {
                if (!value_equals(a.list.items[i], b.list.items[i])) return 0;
            }
            return 1;
        case VAL_MAP:
            if (a.map.len != b.map.len) return 0;
            for (int oi = 0; oi < a.map.order_len; oi++) {
                int slot = a.map.order[oi];
                const char *key = a.map.keys[slot];
                int bslot = map_find_slot((BloomValue *)&b, key);
                if (bslot < 0) return 0;
                if (!value_equals(a.map.vals[slot], b.map.vals[bslot])) return 0;
            }
            return 1;
        case VAL_FUNC:
            return 0;
        case VAL_HANDLE:
            return a.h == b.h;
        default: return 0;
    }
}
