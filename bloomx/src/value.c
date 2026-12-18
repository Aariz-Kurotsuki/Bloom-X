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

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ─── String interning (compile-time literals only) ────────────────────────── */
static char **intern_table = NULL;
static int intern_count = 0;
static int intern_cap = 0;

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
    if (--h->refs == 0) free(h);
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
    v.s = str_new(plain ? plain : "");
    free(plain);
    return v;
}

const char *str_intern(const char *s) {
    if (!s) s = "";
    for (int i = 0; i < intern_count; i++) {
        if (strcmp(intern_table[i], s) == 0)
            return intern_table[i];
    }
    if (intern_count >= intern_cap) {
        int new_cap = intern_cap ? intern_cap * 2 : 64;
        intern_table = (char **)bx_realloc(intern_table, (size_t)new_cap * sizeof(char *));
        intern_cap = new_cap;
    }
    size_t len = strlen(s);
    char *lit = str_alloc_raw(len, -1);   /* immortal: never freed by value_drop */
    memcpy(lit, s, len + 1);
    ((BxStrHdr *)lit)[-1].chars = (int)str_count_chars(lit, len);
    intern_table[intern_count] = lit;
    return intern_table[intern_count++];
}

/* ─── Refcounted list buffers ───────────────────────────────────────────────── */

BloomValue *bx_list_alloc(int n) {
    BxListHdr *h = (BxListHdr *)bx_malloc(sizeof(BxListHdr) + (size_t)n * sizeof(BloomValue));
    h->refs = 1;
    h->len  = n;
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
    free(h);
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
        v->list.items = bx_list_alloc(newlen);
        v->list.len   = newlen;
        return v->list.items;
    }
    bx_list_cow(v);
    BxListHdr *h = ((BxListHdr *)v->list.items) - 1;
    int oldlen = h->len;
    h = (BxListHdr *)bx_realloc(h, sizeof(BxListHdr) + (size_t)newlen * sizeof(BloomValue));
    h->len = newlen;
    BloomValue *items = (BloomValue *)(h + 1);
    for (int i = oldlen; i < newlen; i++) items[i] = val_none();
    v->list.items = items;
    v->list.len   = newlen;
    return items;
}

/* ─── Constructors ──────────────────────────────────────────────────────────── */

BloomValue val_int(long long i)  { BloomValue v; v.type = VAL_INT;   v.i = i;           return v; }
BloomValue val_float(double f)   { BloomValue v; v.type = VAL_FLOAT; v.f = f;           return v; }
BloomValue val_bool(int b)       { BloomValue v; v.type = VAL_BOOL;  v.b = b ? 1 : 0;  return v; }
BloomValue val_none(void)        { BloomValue v; v.type = VAL_NONE;                     return v; }

BloomValue val_str(const char *s) {
    BloomValue v;
    v.type = VAL_STR;
    v.s    = str_new(s);
    return v;
}

BloomValue val_return(BloomValue inner) {
    BloomValue v;
    v.type = VAL_RETURN;
    v.ret  = (BloomValue *)bx_malloc(sizeof(BloomValue));
    *v.ret = value_clone(inner);
    return v;
}

BloomValue val_map_empty(void) {
    BloomValue v;
    v.type = VAL_MAP;
    v.map.keys = NULL;
    v.map.vals = NULL;
    v.map.states = NULL;
    v.map.len = 0;
    v.map.cap = 0;
    v.map.order = NULL;
    v.map.order_len = 0;
    v.map.order_cap = 0;
    v.map.gen = 0;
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

    BloomValue r = val_map_empty();   /* fresh rc = 1, no arrays yet */
    r.map.len       = m->map.len;
    r.map.cap       = m->map.cap;
    r.map.order_len = m->map.order_len;
    r.map.order_cap = m->map.order_len;
    r.map.gen       = m->map.gen;
    if (m->map.cap > 0) {
        r.map.keys   = (char **)bx_calloc((size_t)m->map.cap, sizeof(char *));
        r.map.vals   = (BloomValue *)bx_calloc((size_t)m->map.cap, sizeof(BloomValue));
        r.map.states = (uint8_t *)bx_calloc((size_t)m->map.cap, sizeof(uint8_t));
        for (int i = 0; i < m->map.cap; i++) {
            r.map.states[i] = m->map.states[i];
            if (m->map.states[i] == 1) {
                r.map.keys[i] = str_copy(m->map.keys[i]);
                r.map.vals[i] = value_clone(m->map.vals[i]);
            }
        }
    }
    if (m->map.order_len > 0) {
        r.map.order = (int *)bx_malloc((size_t)m->map.order_len * sizeof(int));
        memcpy(r.map.order, m->map.order, (size_t)m->map.order_len * sizeof(int));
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
    int old_order_cap = m->map.order_cap;
    int *old_order = m->map.order;
    int old_order_len = m->map.order_len;

    char **new_keys = (char **)bx_calloc((size_t)new_cap, sizeof(char *));
    BloomValue *new_vals = (BloomValue *)bx_calloc((size_t)new_cap, sizeof(BloomValue));
    uint8_t *new_states = (uint8_t *)bx_calloc((size_t)new_cap, sizeof(uint8_t));

    int *new_order = (int *)bx_malloc((size_t)old_order_len * sizeof(int));

    m->map.keys = new_keys;
    m->map.vals = new_vals;
    m->map.states = new_states;
    m->map.cap = new_cap;
    m->map.order = new_order;
    m->map.order_cap = old_order_len > 0 ? old_order_len : 0;
    m->map.order_len = 0;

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

    free(old_states);
    free(old_keys);
    free(old_vals);
    free(old_order);

    (void)old_cap;
    (void)old_order_cap;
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
            m->map.keys[ins] = str_copy(key);
            m->map.vals[ins] = value_clone(val);
            m->map.states[ins] = 1;
            m->map.len++;

            if (m->map.order_len >= m->map.order_cap) {
                int new_cap = m->map.order_cap ? m->map.order_cap * 2 : 8;
                m->map.order = (int *)bx_realloc(m->map.order, (size_t)new_cap * sizeof(int));
                m->map.order_cap = new_cap;
            }
            m->map.order[m->map.order_len++] = ins;
            m->map.gen++;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

/* Insert taking ownership of the key string and *val_owned (no clone). */
void map_set_take(BloomValue *m, char *key_owned, BloomValue *val_owned) {
    if (!m || m->type != VAL_MAP || !key_owned || !val_owned) return;
    map_cow(m);

    /* Resize if load factor exceeds 75%. */
    if (m->map.cap == 0) {
        map_resize(m, 8);
    } else if ((m->map.len + 1) * 4 >= m->map.cap * 3) {
        map_resize(m, m->map.cap * 2);
    }

    uint32_t h = fnv1a_hash_u32(key_owned);
    int mask = m->map.cap - 1;
    int idx = (int)(h & (uint32_t)mask);
    int first_dead = -1;

    while (1) {
        uint8_t st = m->map.states[idx];
        if (st == 1 /* LIVE */) {
            if (strcmp(m->map.keys[idx], key_owned) == 0) {
                value_drop(&m->map.vals[idx]);
                m->map.vals[idx] = *val_owned;
                *val_owned = val_none();
                free(key_owned);
                return;
            }
        } else if (st == 2 /* DEAD */) {
            if (first_dead < 0) first_dead = idx;
        } else { /* EMPTY */
            int ins = (first_dead >= 0) ? first_dead : idx;
            m->map.keys[ins] = key_owned;
            m->map.vals[ins] = *val_owned;
            *val_owned = val_none();
            m->map.states[ins] = 1;
            m->map.len++;

            if (m->map.order_len >= m->map.order_cap) {
                int new_cap = m->map.order_cap ? m->map.order_cap * 2 : 8;
                m->map.order = (int *)bx_realloc(m->map.order, (size_t)new_cap * sizeof(int));
                m->map.order_cap = new_cap;
            }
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

    free(m->map.keys[slot]);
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
            BloomValue r;
            r.type             = VAL_FUNC;
            r.func.pcount      = v.func.pcount;
            r.func.min_args    = v.func.min_args;
            r.func.body        = v.func.body;
            r.func.chunk       = v.func.chunk;
            chunk_retain(r.func.chunk);
            r.func.name        = str_copy(v.func.name);
            r.func.doc         = v.func.doc ? str_copy(v.func.doc) : NULL;
            r.func.param_names = (char **)bx_malloc(v.func.pcount * sizeof(char *));
            for (int i = 0; i < v.func.pcount; i++)
                r.func.param_names[i] = str_copy(v.func.param_names[i]);
            r.func.closure_env = v.func.closure_env;
            r.func.closure_weak = 0;
            if (r.func.closure_env) env_retain(r.func.closure_env);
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
            free(v->func.name);
            free(v->func.doc);
            for (int i = 0; i < v->func.pcount; i++)
                free(v->func.param_names[i]);
            free(v->func.param_names);
            chunk_release(v->func.chunk);
            if (v->func.closure_env && !v->func.closure_weak) env_release(v->func.closure_env);
            v->func.closure_env = NULL;
            v->func.closure_weak = 0;
            v->func.name        = NULL;
            v->func.doc         = NULL;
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
                    free(v->map.keys[i]);
                    value_drop(&v->map.vals[i]);
                }
            }
            free(v->map.keys);
            free(v->map.vals);
            free(v->map.states);
            free(v->map.order);
            free(v->map.rc);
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
                free(v->ret);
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

        case VAL_FLOAT:
            snprintf(buf, sizeof(buf), "%.17g", v.f);
            return str_copy(buf);

        case VAL_STR:
            return str_copy(v.s ? v.s : "");

        case VAL_BOOL:
            return str_copy(v.b ? "true" : "false");

        case VAL_NONE:
            return str_copy("none");

        case VAL_FUNC:
            snprintf(buf, sizeof(buf), "<function %s>", v.func.name ? v.func.name : "?");
            return str_copy(buf);

        case VAL_LIST: {
            size_t cap = 64, pos = 0;
            char  *out = (char *)bx_malloc(cap);

            out[pos++] = '[';
            for (int i = 0; i < v.list.len; i++) {
                BloomValue it = v.list.items[i];
                char *item_s = value_to_str(it);
                size_t item_len = strlen(item_s);
                while (pos + item_len + 4 >= cap) {
                    cap *= 2;
                    out = (char *)bx_realloc(out, cap);
                }
                if (it.type == VAL_STR) {
                    out[pos++] = '"';
                    memcpy(out + pos, item_s, item_len); pos += item_len;
                    out[pos++] = '"';
                } else {
                    memcpy(out + pos, item_s, item_len); pos += item_len;
                }
                free(item_s);
                if (i < v.list.len - 1) { out[pos++] = ','; out[pos++] = ' '; }
            }
            out[pos++] = ']';
            out[pos]   = '\0';
            return out;
        }
        case VAL_MAP: {
            size_t cap = 64, pos = 0;
            char *out = (char *)bx_malloc(cap);
            out[pos++] = '#';
            out[pos++] = '{';
            for (int oi = 0; oi < v.map.order_len; oi++) {
                int slot = v.map.order[oi];
                const char *key = v.map.keys[slot];
                BloomValue val = v.map.vals[slot];
                char *item_s = value_to_str(val);
                size_t key_len = strlen(key);
                size_t item_len = strlen(item_s);
                while (pos + key_len + item_len + 8 >= cap) {
                    cap *= 2;
                    out = (char *)bx_realloc(out, cap);
                }
                out[pos++] = '"';
                memcpy(out + pos, key, key_len); pos += key_len;
                out[pos++] = '"';
                out[pos++] = ':';
                out[pos++] = ' ';
                if (val.type == VAL_STR) out[pos++] = '"';
                memcpy(out + pos, item_s, item_len); pos += item_len;
                if (val.type == VAL_STR) out[pos++] = '"';
                if (oi < v.map.order_len - 1) { out[pos++] = ','; out[pos++] = ' '; }
                free(item_s);
            }
            out[pos++] = '}';
            out[pos] = '\0';
            return out;
        }

        default:
            return str_copy("<unknown>");
    }
}

/* ─── Print to stdout (no newline) ─────────────────────────────────────────── */

void value_print(BloomValue v) {
    char *s = value_to_str(v);
    printf("%s", s);
    free(s);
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
        default: return 0;
    }
}
