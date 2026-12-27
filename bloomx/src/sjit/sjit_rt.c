/* sjit/sjit_rt.c — string runtime helpers for SJIT native code (Stage 1).
 *
 * These mirror the OP_STR_* / string comparison implementations of vm.c
 * exactly.  A differential test against the VM-only build guards every one.
 */
#include "sjit_rt.h"
#include "sjit_internal.h"
#include "sjit_x64.h"
#include "../error.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Build a refcounted string of exactly len bytes directly (one allocation,
   no plain buffer + copy round-trip).  The UTF-8 char count stays lazy
   (chars = -1), which is the same cache state bx_str_concat can produce. */
static char *rt_str_copy(const char *p) {
    size_t n = strlen(p);
    char *r = bx_str_alloc(n);
    memcpy(r, p, n + 1);
    return r;
}

char *sjit_rt_concat(const char *a, const char *b) {
    return bx_str_concat(a, b);
}

/* Concatenate n byte strings in one allocation and one pass.  The caller
   keeps ownership of the inputs and releases them after the call, exactly
   like a chain of binary sjit_rt_concat calls.  Result bytes are identical. */
char *sjit_rt_concat_n(const char *const *parts, long long n) {
    size_t total = 0;
    for (long long i = 0; i < n; i++) total += strlen(parts[i] ? parts[i] : "");
    char *r = bx_str_alloc(total);
    char *p = r;
    for (long long i = 0; i < n; i++) {
        const char *s = parts[i] ? parts[i] : "";
        size_t len = strlen(s);
        memcpy(p, s, len);
        p += len;
    }
    *p = '\0';
    return r;
}

/* Polish 5: mirror vm.c op_OP_STR_REPLACE.  Replace every non-overlapping
   occurrence of `old` (left to right, scanning past the inserted text like
   the VM's strstr loop) with `nw`.  Empty `old` returns a copy of `s`. */
char *sjit_rt_replace(const char *s, const char *old, const char *nw) {
    if (strlen(old) == 0) return rt_str_copy(s);
    size_t slen = strlen(s), oldlen = strlen(old), newlen = strlen(nw);
    int count = 0;
    const char *p = s;
    while ((p = strstr(p, old)) != NULL) { count++; p += oldlen; }
    size_t out_len = slen - (size_t)count * oldlen + (size_t)count * newlen;
    char *r = bx_str_alloc(out_len);
    char *w = r;
    p = s;
    const char *found;
    while ((found = strstr(p, old)) != NULL) {
        size_t pre = (size_t)(found - p);
        memcpy(w, p, pre); w += pre;
        memcpy(w, nw, newlen); w += newlen;
        p = found + oldlen;
    }
    strcpy(w, p);
    return r;
}

/* Byte-wise upper/lower, matching vm.c OP_STR_UPPER / OP_STR_LOWER. */
char *sjit_rt_upper(const char *s) {
    size_t n = strlen(s);
    char *buf = bx_str_alloc(n);
    for (size_t i = 0; i < n; i++) buf[i] = (char)toupper((unsigned char)s[i]);
    buf[n] = '\0';
    return buf;
}

char *sjit_rt_lower(const char *s) {
    size_t n = strlen(s);
    char *buf = bx_str_alloc(n);
    for (size_t i = 0; i < n; i++) buf[i] = (char)tolower((unsigned char)s[i]);
    buf[n] = '\0';
    return buf;
}

char *sjit_rt_trim(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
    char *result = bx_str_alloc(len);
    memcpy(result, s, len);
    result[len] = '\0';
    return result;
}

int sjit_rt_strcmp(const char *a, const char *b) {
    return strcmp(a, b);
}

long long sjit_rt_len_str(const char *s) {
    return (long long)bx_str_chars(s);
}

/* str.from(int/float/bool): same text as value_to_str, written straight
   into one refcounted buffer instead of a plain temporary + copy. */
char *sjit_rt_from_int(long long v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", v);
    return rt_str_copy(tmp);
}

char *sjit_rt_from_float(double v) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%.17g", v);
    /* Keep the int/float distinction visible: an integral or fixed-point
       float always shows a decimal point (same rule as value_to_str). */
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E') &&
        !strchr(buf, 'n') && !strchr(buf, 'i')) {
        size_t bl = strlen(buf);
        if (bl + 2 < sizeof(buf)) { buf[bl] = '.'; buf[bl + 1] = '0'; buf[bl + 2] = '\0'; }
    }
    return rt_str_copy(buf);
}

char *sjit_rt_from_bool(long long b) {
    return rt_str_copy(b ? "true" : "false");
}

long long sjit_rt_starts_with(const char *s, const char *prefix) {
    size_t plen = strlen(prefix);
    return strncmp(s, prefix, plen) == 0 ? 1 : 0;
}

long long sjit_rt_ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    return (slen >= suflen && strcmp(s + slen - suflen, suffix) == 0) ? 1 : 0;
}

long long sjit_rt_has(const char *s, const char *sub) {
    return strstr(s, sub) != NULL ? 1 : 0;
}

/* UTF-8 sequence byte length (same lenient rules as vm.c's helper). */
static size_t utf8_seq_len(const unsigned char *p) {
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

long long sjit_rt_index(const char *s, const char *sub) {
    const char *found = strstr(s, sub);
    if (!found) return -1;
    long long idx = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (p < (const unsigned char *)found) {
        p += utf8_seq_len(p);
        idx++;
    }
    return idx;
}

char *sjit_rt_repeat(const char *s, long long n, SjitExec *ex) {
    if (n < 0) {
        if (ex) snprintf(ex->err, sizeof(ex->err),
                         "str.repeat() count must be non-negative");
        return NULL;
    }
    size_t slen = strlen(s);
    size_t rep = (size_t)n;
    if (rep != 0 && slen > (SIZE_MAX / rep)) {
        if (ex) snprintf(ex->err, sizeof(ex->err), "str.repeat() size overflow");
        return NULL;
    }
    size_t out_len = slen * rep;
    if (out_len >= (size_t)BX_STR_REPEAT_MAX_BYTES) {
        if (ex) snprintf(ex->err, sizeof(ex->err),
                         "str.repeat() result too large: %zu bytes (limit is %zu MB)",
                         out_len, (size_t)BX_STR_REPEAT_MAX_BYTES / (1024u * 1024u));
        return NULL;
    }
    char *buf = bx_str_alloc(out_len);
    char *p = buf;
    for (size_t i = 0; i < rep; i++) {
        memcpy(p, s, slen);
        p += slen;
    }
    buf[out_len] = '\0';
    return buf;
}

void sjit_rt_split(const char *s, const char *delim, BloomValue *out) {
    out->type = VAL_LIST;
    out->list.len = 0;
    out->list.items = NULL;
    size_t dlen = strlen(delim);
    if (dlen == 0) {
        size_t slen = strlen(s);
        out->list.items = bx_list_alloc((int)slen);
        for (size_t i = 0; i < slen; i++) {
            char *one = bx_str_alloc(1);
            one[0] = s[i];
            one[1] = '\0';
            BloomValue sv;
            memset(&sv, 0, sizeof(sv));
            sv.type = VAL_STR;
            sv.s = one;
            out->list.items[i] = sv;
        }
        out->list.len = (int)slen;
        return;
    }
    const char *p = s;
    while (1) {
        const char *found = strstr(p, delim);
        size_t seg_len = found ? (size_t)(found - p) : strlen(p);
        char *seg = bx_str_alloc(seg_len);
        memcpy(seg, p, seg_len);
        seg[seg_len] = '\0';
        int new_len = out->list.len + 1;
        bx_list_grow(out, new_len);
        BloomValue sv;
        memset(&sv, 0, sizeof(sv));
        sv.type = VAL_STR;
        sv.s = seg;                       /* segment's refcount moves into the list */
        out->list.items[new_len - 1] = sv;
        if (!found) break;
        p = found + dlen;
    }
}

/* Same text as value_to_str for the scalar item types SJIT lists can hold,
   written to a stack buffer (no heap temporary per item).  Returns the
   length, or -1 when the caller should fall back to value_to_str. */
static int fmt_scalar_buf(char *buf, size_t cap, BloomValue v) {
    int n = -1;
    switch (v.type) {
        case VAL_INT:
            n = snprintf(buf, cap, "%lld", v.i);
            break;
        case VAL_FLOAT: {
            n = snprintf(buf, cap, "%.17g", v.f);
            if (n >= 0 && (size_t)n < cap &&
                !strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E') &&
                !strchr(buf, 'n') && !strchr(buf, 'i')) {
                if ((size_t)n + 2 < cap) {
                    buf[n] = '.';
                    buf[n + 1] = '0';
                    buf[n + 2] = '\0';
                    n += 2;
                }
            }
            break;
        }
        case VAL_BOOL:
            n = snprintf(buf, cap, "%s", v.b ? "true" : "false");
            break;
        case VAL_NONE:
            n = snprintf(buf, cap, "none");
            break;
        default:
            return -1;
    }
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}

/* Text and byte length of one join item without allocating for scalars.
   *owned is set when the returned pointer must be freed (fallback path). */
static const char *join_item_text(BloomValue v, char *tmp, size_t cap,
                                  size_t *len, char **owned) {
    *owned = NULL;
    if (v.type == VAL_STR) {
        const char *s = v.s ? v.s : "";
        *len = strlen(s);
        return s;
    }
    int n = fmt_scalar_buf(tmp, cap, v);
    if (n >= 0) { *len = (size_t)n; return tmp; }
    char *s = value_to_str(v);
    *owned = s;
    *len = strlen(s);
    return s;
}

char *sjit_rt_join(const BloomValue *lst, const char *sep) {
    size_t seplen = strlen(sep);
    int n = lst->list.len;
    /* Single pass into one growing refcounted buffer.  Scalar items are
       formatted on the stack (no per-item heap temporary); result bytes are
       identical to a sequence of value_to_str + copies. */
    size_t cap = 64;
    char *buf = bx_str_alloc(cap - 1);
    BxStrHdr *h = ((BxStrHdr *)buf) - 1;
    h->cap = (int)cap;
    h->len = 0;
    size_t pos = 0;
    for (int i = 0; i < n; i++) {
        char tmp[128], *owned;
        size_t ilen;
        const char *s = join_item_text(lst->list.items[i], tmp, sizeof(tmp),
                                        &ilen, &owned);
        size_t need = pos + ilen + (i < n - 1 ? seplen : 0);
        if (need + 1 > cap) {
            size_t ncap = cap;
            while (ncap < need + 1) ncap *= 2;
            h = (BxStrHdr *)bx_realloc(h, sizeof(BxStrHdr) + ncap + 1);
            h->cap = (int)ncap;
            cap = ncap;
            buf = (char *)(h + 1);
        }
        memcpy(buf + pos, s, ilen);
        pos += ilen;
        if (owned) bx_free(owned);
        if (i < n - 1) {
            memcpy(buf + pos, sep, seplen);
            pos += seplen;
        }
    }
    buf[pos] = '\0';
    h->len = (int)pos;
    return buf;
}

void sjit_rt_zero_val(BloomValue *v) {
    if (!v) return;
    memset(v, 0, sizeof(*v));
    v->type = VAL_NONE;
}

void sjit_rt_clone_list(BloomValue *dst, const BloomValue *src) {
    *dst = value_clone(*src);
}

void sjit_rt_drop_val(BloomValue *v) {
    value_drop(v);
}

/* Stage 5c: overwrite *dst (the runtime-owned entry snapshot) with the final
   capture-cell value.  Scalars copy, strings retain a new reference; boxes
   are cloned with value_clone (refcount bump, COW on later mutation). */
static BloomValue mk_scalar(long long type, unsigned long long payload);

void sjit_rt_cap_export_scalar(BloomValue *dst, unsigned long long payload,
                               long long type) {
    BloomValue old = *dst;
    *dst = mk_scalar(type, payload);
    if (dst->type == VAL_STR && dst->s) bx_str_retain(dst->s);
    value_drop(&old);
}

void sjit_rt_cap_export_box(BloomValue *dst, const BloomValue *src) {
    BloomValue old = *dst;
    *dst = value_clone(*src);
    value_drop(&old);
}

/* U1b: settle the owned cells copied out of a dead native frame after a
   helper longjmp.  Mirrors what the native epilogue plus run_spec_finish
   would have done: capture cells are exported (written) or released (not
   written), owned locals/temps are released.  Values arrive in snaps[] (copied
   by run_spec before any call could reuse the dead frame's stack). */
void sjit_rt_abort_settle(const struct SjitSlot *ds, union SjitSnap *snaps,
                          int count, BloomValue *const *env_slots,
                          const struct SjitCap *caps, int nc) {
    for (int i = 0; i < count; i++) {
        const SjitSlot *d = &ds[i];
        int ci = d->cap;
        int is_cap_written = (ci >= 0 && ci < nc && env_slots[ci] &&
                              caps[ci].written);
        if (d->kind == SJIT_SLOT_BOX) {
            BloomValue *v = &snaps[i].box;
            if (is_cap_written) {
                value_drop(env_slots[ci]);
                *env_slots[ci] = *v;
                v->type = VAL_NONE;
            } else {
                value_drop(v);
            }
        } else if (d->kind == SJIT_SLOT_STR) {
            char *str = snaps[i].str;
            if (!str) continue;
            snaps[i].str = NULL;
            if (is_cap_written) {
                value_drop(env_slots[ci]);
                env_slots[ci]->type = VAL_STR;
                env_slots[ci]->s = str;
            } else {
                bx_str_release(str);
            }
        } else { /* SJIT_SLOT_SCALAR: capture cell only, no owned payload */
            if (ci < 0 || ci >= nc || !env_slots[ci]) continue;
            if (caps[ci].written) {
                BloomValue old = *env_slots[ci];
                *env_slots[ci] = mk_scalar(d->type, snaps[i].bits);
                value_drop(&old);
            }
        }
    }
}

/* ── List runtime helpers (Stage 3) ─────────────────────────────────────────
 * Each mirrors the VM's list opcode (or the VM's COW primitive) exactly:
 * the same bx_list_cow / bx_list_grow / value_clone / value_drop /
 * bx_list_sort_items calls in the same order, and the same error text.
 * A value passed as (type, payload) carries ownership of its payload (one
 * string reference) and is moved into the list only on success; on error the
 * caller still owns its temporaries and the error epilogue releases them.
 */

static void rt_set_err(SjitExec *ex, const char *msg) {
    if (ex) snprintf(ex->err, sizeof(ex->err), "%s", msg);
}

void sjit_rt_set_err(SjitExec *ex, const char *msg) {
    rt_set_err(ex, msg);
}

/* Exact int64-vs-double three-way compare, mirroring vm.c cmp_int_double and
   num_cmp byte for byte (including unordered NaN = 2).  The double is passed
   as its raw bit pattern so generated code can keep floats in GPRs. */
static int rt_cmp_int_double(long long i, double d) {
    if (d != d) return 2;
    if (d >= 9223372036854775808.0) return -1;
    if (d < -9223372036854775808.0) return 1;
    long long ti = (long long)d;
    if (i < ti) return -1;
    if (i > ti) return 1;
    double t = (double)ti;
    if (d > t) return -1;
    if (d < t) return 1;
    return 0;
}

long long sjit_rt_num_cmp(long long a_bits, long long a_is_float,
                          long long b_bits, long long b_is_float) {
    if (!a_is_float && !b_is_float) {
        long long ai = a_bits, bi = b_bits;
        return (ai > bi) - (ai < bi);
    }
    if (!a_is_float) {
        double bd; memcpy(&bd, &b_bits, sizeof(bd));
        return rt_cmp_int_double(a_bits, bd);
    }
    if (!b_is_float) {
        double ad; memcpy(&ad, &a_bits, sizeof(ad));
        int r = rt_cmp_int_double(b_bits, ad);
        return r == 2 ? 2 : -r;
    }
    double ad, bd;
    memcpy(&ad, &a_bits, sizeof(ad));
    memcpy(&bd, &b_bits, sizeof(bd));
    if (ad != ad || bd != bd) return 2;
    return (ad > bd) - (ad < bd);
}

static BloomValue mk_scalar(long long type, unsigned long long payload) {
    BloomValue v;
    memset(&v, 0, sizeof(v));
    v.type = (ValueType)type;
    switch (type) {
        case VAL_INT:   v.i = (long long)payload; break;
        case VAL_FLOAT: memcpy(&v.f, &payload, sizeof(v.f)); break;
        case VAL_BOOL:  v.b = (int)(payload & 1u); break;
        case VAL_STR:   v.s = (char *)(uintptr_t)payload; break;
        default: break;  /* VAL_NONE */
    }
    return v;
}

void sjit_rt_list_new(BloomValue *dst, long long n) {
    dst->type = VAL_LIST;
    dst->list.items = bx_list_alloc((int)n);
    dst->list.len = (int)n;
}

void sjit_rt_list_set(BloomValue *dst, long long idx, long long type,
                      unsigned long long payload) {
    dst->list.items[idx] = mk_scalar(type, payload);
}

int sjit_rt_list_get(const BloomValue *lst, long long idx, BloomValue *out,
                     SjitExec *ex) {
    if (lst->type != VAL_LIST) { rt_set_err(ex, "type is not subscriptable"); return 1; }
    long long i = idx;
    if (i < 0) i += lst->list.len;
    if (i < 0 || i >= lst->list.len) { rt_set_err(ex, "list index out of range"); return 1; }
    *out = value_clone(lst->list.items[i]);
    return 0;
}

/* Byte length of the UTF-8 sequence at p (1..4), invalid bytes count as 1.
   Same rules as vm.c's bx_utf8_seq_len so string iteration matches the VM. */
static size_t rt_utf8_seq_len(const unsigned char *p) {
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

int sjit_rt_str_get(const char *s, long long idx, BloomValue *out,
                    SjitExec *ex) {
    if (!s) { rt_set_err(ex, "string index out of range"); return 1; }
    const BxStrHdr *h = ((const BxStrHdr *)s) - 1;
    size_t n = (size_t)bx_str_chars(s);
    long long i = idx < 0 ? idx + (long long)n : idx;
    if (i < 0 || i >= (long long)n) {
        rt_set_err(ex, "string index out of range");
        return 1;
    }
    const unsigned char *p = (const unsigned char *)s;
    if ((size_t)h->len == n) {
        p += i;
    } else {
        for (long long c = 0; c < i; c++) p += rt_utf8_seq_len(p);
    }
    size_t len = rt_utf8_seq_len(p);
    char *buf = bx_str_alloc(len);
    memcpy(buf, p, len);
    buf[len] = '\0';
    out->type = VAL_STR;
    out->s = buf;
    return 0;
}

/* P4: str.bytes(s) — byte length from the string header (vm.c OP_STR_BYTES). */
long long sjit_rt_str_bytes(const char *s) {
    return (long long)bx_str_byte_len(s);
}

/* P4: str.char(s, idx) — UTF-8 code point at idx (negative counts from the
   end), same decoding rules as sjit_rt_str_get / vm.c bx_utf8_char_at; the
   range error carries the VM's str.char() message.  Writes an owned VAL_STR
   into *out on success and returns 0, or sets ex->err and returns 1. */
int sjit_rt_str_char(const char *s, long long idx, BloomValue *out,
                     SjitExec *ex) {
    if (!s) { rt_set_err(ex, "str.char() index out of range"); return 1; }
    const BxStrHdr *h = ((const BxStrHdr *)s) - 1;
    size_t n = (size_t)bx_str_chars(s);
    long long i = idx < 0 ? idx + (long long)n : idx;
    if (i < 0 || i >= (long long)n) {
        rt_set_err(ex, "str.char() index out of range");
        return 1;
    }
    const unsigned char *p = (const unsigned char *)s;
    if ((size_t)h->len == n) {
        p += i;
    } else {
        for (long long c = 0; c < i; c++) p += rt_utf8_seq_len(p);
    }
    size_t len = rt_utf8_seq_len(p);
    char *buf = bx_str_alloc(len);
    memcpy(buf, p, len);
    buf[len] = '\0';
    out->type = VAL_STR;
    out->s = buf;
    return 0;
}

int sjit_rt_list_write(BloomValue *lst, long long idx, long long type,
                       unsigned long long payload, SjitExec *ex) {
    if (lst->type != VAL_LIST) { rt_set_err(ex, "index assign: not a list"); return 1; }
    long long i = idx;
    if (i < 0) i += lst->list.len;
    if (i < 0 || i >= lst->list.len) { rt_set_err(ex, "list index out of range"); return 1; }
    BloomValue nv = mk_scalar(type, payload);
    bx_list_cow(lst);
    value_drop(&lst->list.items[i]);
    lst->list.items[i] = nv;
    return 0;
}

int sjit_rt_list_push(BloomValue *lst, long long type, unsigned long long payload,
                      SjitExec *ex) {
    if (lst->type != VAL_LIST) { rt_set_err(ex, "push_list: not a list"); return 1; }
    BloomValue nv = mk_scalar(type, payload);
    int new_len = lst->list.len + 1;
    bx_list_grow(lst, new_len);
    lst->list.items[new_len - 1] = nv;
    return 0;
}

int sjit_rt_list_pop(BloomValue *lst, BloomValue *out, SjitExec *ex) {
    if (lst->type != VAL_LIST) { rt_set_err(ex, "list.pop(): not a list"); return 1; }
    if (lst->list.len == 0) { rt_set_err(ex, "list.pop() called on empty list"); return 1; }
    bx_list_cow(lst);
    int last = lst->list.len - 1;
    BloomValue item = lst->list.items[last];
    lst->list.items[last] = val_none();
    lst->list.len = last;
    ((BxListHdr *)lst->list.items)[-1].len = last;
    *out = item;
    return 0;
}

int sjit_rt_list_sort(BloomValue *lst, SjitExec *ex) {
    if (lst->type != VAL_LIST) { rt_set_err(ex, "list.sort(): not a list"); return 1; }
    if (lst->list.len <= 1) return 0;      /* VM: no COW, no type check */
    bx_list_cow(lst);
    if (bx_list_sort_items(lst->list.items, lst->list.len)) {
        rt_set_err(ex, "list.sort(): only int/float/str supported");
        return 1;
    }
    return 0;
}

int sjit_rt_list_first(const BloomValue *lst, BloomValue *out, SjitExec *ex) {
    if (lst->type != VAL_LIST || lst->list.len == 0) {
        rt_set_err(ex, "list.first() called on empty list");
        return 1;
    }
    *out = value_clone(lst->list.items[0]);
    return 0;
}

int sjit_rt_list_last(const BloomValue *lst, BloomValue *out, SjitExec *ex) {
    if (lst->type != VAL_LIST || lst->list.len == 0) {
        rt_set_err(ex, "list.last() called on empty list");
        return 1;
    }
    *out = value_clone(lst->list.items[lst->list.len - 1]);
    return 0;
}

/* Polish 5: mirror vm.c op_OP_LIST_SLICE exactly (index normalisation,
   clamping and cloned items; empty slice has items == NULL). */
int sjit_rt_list_slice(const BloomValue *lst, long long start, long long end,
                       BloomValue *out, SjitExec *ex) {
    if (lst->type != VAL_LIST) {
        rt_set_err(ex, "list.slice() requires a list");
        return 1;
    }
    long long len = lst->list.len;
    if (start < 0) start += len;
    if (end < 0) end += len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start > len) start = len;
    if (end < start) end = start;
    out->type = VAL_LIST;
    out->list.len = (int)(end - start);
    if (out->list.len > 0) {
        out->list.items = bx_list_alloc(out->list.len);
        if (!out->list.items) {
            out->type = VAL_NONE;
            out->list.len = 0;
            rt_set_err(ex, "memory allocation failed in list.slice()");
            return 1;
        }
        for (int i = 0; i < out->list.len; i++)
            out->list.items[i] = value_clone(lst->list.items[(int)start + i]);
    } else {
        out->list.items = NULL;
    }
    return 0;
}

int sjit_rt_list_merge(const BloomValue *a, const BloomValue *b,
                       BloomValue *out, SjitExec *ex) {
    if (a->type != VAL_LIST || b->type != VAL_LIST) {
        rt_set_err(ex, "list.merge() requires two lists");
        return 1;
    }
    int total = a->list.len + b->list.len;
    BloomValue *items = bx_list_alloc(total);
    for (int i = 0; i < a->list.len; i++)
        items[i] = value_clone(a->list.items[i]);
    for (int i = 0; i < b->list.len; i++)
        items[a->list.len + i] = value_clone(b->list.items[i]);
    out->type = VAL_LIST;
    out->list.items = items;
    out->list.len = total;
    return 0;
}

/* ── Map runtime helpers (Stage 4) ──────────────────────────────────────────
 * Thin wrappers around value.c's map primitives (val_map_empty / map_set /
 * map_get / map_has / map_del) and the same insertion-order loops the VM's
 * OP_MAP_KEYS / OP_MAP_VALS use.  No hash table or COW logic is duplicated
 * here.  The runtime type checks are defensive: the compiler only emits
 * these ops for statically-typed map locals and string keys, so a failed
 * check means a miscompiled shape and declines are preferred instead.
 */

void sjit_rt_map_new(BloomValue *dst) {
    *dst = val_map_empty();
}

int sjit_rt_map_set(BloomValue *m, const char *key, long long type,
                    unsigned long long payload, SjitExec *ex) {
    if (m->type != VAL_MAP) { rt_set_err(ex, "index assign: not a list"); return 1; }
    BloomValue nv = mk_scalar(type, payload);
    map_set(m, key, nv);             /* clones the value, COWs when shared */
    return 0;
}

int sjit_rt_map_get(const BloomValue *m, const char *key, BloomValue *out,
                    SjitExec *ex) {
    if (m->type != VAL_MAP) { rt_set_err(ex, "type is not subscriptable"); return 1; }
    *out = map_get((BloomValue *)m, key);
    return 0;
}

int sjit_rt_map_has(const BloomValue *m, const char *key, BloomValue *out,
                    SjitExec *ex) {
    if (m->type != VAL_MAP) { rt_set_err(ex, "map.has() requires (map, string)"); return 1; }
    *out = val_bool(map_has((BloomValue *)m, key));
    return 0;
}

int sjit_rt_map_del(BloomValue *m, const char *key, SjitExec *ex) {
    if (m->type != VAL_MAP) { rt_set_err(ex, "map.del() requires (map, string)"); return 1; }
    map_del(m, key);                 /* missing key: no-op, no COW split */
    return 0;
}

int sjit_rt_map_keys(const BloomValue *m, BloomValue *out, SjitExec *ex) {
    if (m->type != VAL_MAP) { rt_set_err(ex, "map.keys() requires a map"); return 1; }
    out->type = VAL_LIST;
    out->list.items = bx_list_alloc(m->map.len);
    out->list.len = m->map.len;
    for (int oi = 0; oi < m->map.order_len; oi++) {
        int slot = m->map.order[oi];
        out->list.items[oi] = val_str(m->map.keys[slot]);
    }
    return 0;
}

int sjit_rt_map_vals(const BloomValue *m, BloomValue *out, SjitExec *ex) {
    if (m->type != VAL_MAP) { rt_set_err(ex, "map.vals() requires a map"); return 1; }
    out->type = VAL_LIST;
    out->list.items = bx_list_alloc(m->map.len);
    out->list.len = m->map.len;
    for (int oi = 0; oi < m->map.order_len; oi++) {
        int slot = m->map.order[oi];
        out->list.items[oi] = value_clone(m->map.vals[slot]);
    }
    return 0;
}

int sjit_rt_map_merge(const BloomValue *a, const BloomValue *b,
                      BloomValue *out, SjitExec *ex) {
    if (a->type != VAL_MAP || b->type != VAL_MAP) {
        rt_set_err(ex, "map.merge() requires (map, map)");
        return 1;
    }
    *out = val_map_empty();
    for (int oi = 0; oi < a->map.order_len; oi++) {
        int slot = a->map.order[oi];
        map_set(out, a->map.keys[slot], a->map.vals[slot]);
    }
    for (int oi = 0; oi < b->map.order_len; oi++) {
        int slot = b->map.order[oi];
        const char *key = b->map.keys[slot];
        if (map_has(out, key)) map_del(out, key);
        map_set(out, key, b->map.vals[slot]);
    }
    return 0;
}
