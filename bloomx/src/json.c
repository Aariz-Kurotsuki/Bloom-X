/*
 * bloomx/json.c — portable scalar C99 JSON parser + stringifier.
 *
 * Mapping: object -> map, array -> list, string -> str, number -> int or
 * float, true/false -> bool, null -> none.
 *
 * The parser is recursive descent with a hard nesting limit of
 * BX_MAX_PARSE_DEPTH (the same limit used by eval and the BloomX parser).  It
 * never longjmps: every failure returns 0 with a message in err, and all
 * partially built values are released before returning.  The VM handler is
 * responsible for calling error_runtime() so invalid JSON is catchable with
 * try/catch.
 *
 * Duplicate keys: see the comment in json.h and the "json.*" section of
 * LANGUAGE.md.  Internally the map key stored for an occurrence is:
 *   - real keys not starting with "~bx_json_": the key itself;
 *   - real keys starting with "~bx_json_": "~bx_json_esc_" + key;
 *   - repeated occurrences (permissive mode): "~bx_json_dup_<n>_" + stored
 *     key, n starting at 2, skipping any tag already present.
 * stringify() reverses the tagging, so permissive round-trips keep literal
 * duplicate keys.
 */

#include "json.h"
#include "error.h"
#include "json_backend.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep JSON input/output within the same single-request safety ceiling used by
   the checked allocator (64 MB).  The parser returns a clean error instead of
   longjmping through bx_malloc. */
#define BX_JSON_MAX_BYTES ((size_t)64u * 1024u * 1024u)
#define BX_JSON_MAX_NUMBER 4096

/* ─── error helper ─────────────────────────────────────────────────────────── */

typedef struct {
    char  *buf;
    size_t cap;
} JErr;

static void jerr_set(JErr *e, const char *fmt, ...) {
    if (!e || !e->buf || e->cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->buf, e->cap, fmt, ap);
    va_end(ap);
}

/* ─── growable byte buffer ─────────────────────────────────────────────────── */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} JBytes;

static int jb_reserve(JBytes *b, size_t extra, JErr *e) {
    if (extra > BX_JSON_MAX_BYTES ||
        b->len > BX_JSON_MAX_BYTES - extra - 1) {
        jerr_set(e, "JSON value exceeds the 64 MB limit");
        return 0;
    }
    size_t need = b->len + extra + 1;
    if (need > b->cap) {
        size_t nc = b->cap ? b->cap : 64;
        while (nc < need) {
            if (nc > BX_JSON_MAX_BYTES / 2) { nc = BX_JSON_MAX_BYTES; break; }
            nc *= 2;
        }
        char *nb = (char *)bx_realloc(b->buf, nc);
        if (!nb) {
            jerr_set(e, "out of memory while building JSON");
            return 0;
        }
        b->buf = nb;
        b->cap = nc;
    }
    return 1;
}

static int jb_putc(JBytes *b, char c, JErr *e) {
    if (!jb_reserve(b, 1, e)) return 0;
    b->buf[b->len++] = c;
    b->buf[b->len] = '\0';
    return 1;
}

static int jb_putmem(JBytes *b, const char *s, size_t n, JErr *e) {
    if (!jb_reserve(b, n, e)) return 0;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return 1;
}

/* ─── parser ───────────────────────────────────────────────────────────────── */

/* R1 abort-cleanup registry: a memory-limit abort inside bx_malloc/bx_realloc
   longjmps out of the parser.  So that it cannot abandon partial work, every
   in-progress container, pending child value, transient owned char* and
   in-flight string buffer lives in one of these fixed pools (inside a plain
   malloc'd JParseCtx owned by bx_json_parse, never charged to the budget)
   instead of a C stack local.  Each pool is used as a stack (push/pop) and
   sized from BX_MAX_PARSE_DEPTH; on abort the guard in bx_json_parse frees
   every entry still live.  The ctx is heap-allocated so its contents stay
   well-defined after the longjmp. */
#define J_VSLOT_MAX (2 * BX_MAX_PARSE_DEPTH + 8)
#define J_PSLOT_MAX (3 * BX_MAX_PARSE_DEPTH + 16)
#define J_BSLOT_MAX (BX_MAX_PARSE_DEPTH + 4)

typedef struct {
    const char *s;
    size_t      len;
    size_t      pos;
    int         strict;
    JErr        err;
    void      (*warn)(const char *msg);
    BloomValue *vslot;   int nvslot;   /* in-progress containers / pending values */
    char      **pslot;   int npslot;   /* owned plain char* buffers               */
    JBytes     *bslot;   int nbslot;   /* in-flight jparse_string buffers         */
} JParser;

typedef struct {
    JParser    j;
    BloomValue vslot[J_VSLOT_MAX];
    char      *pslot[J_PSLOT_MAX];
    JBytes     bslot[J_BSLOT_MAX];
} JParseCtx;

static BloomValue *j_vpush(JParser *j) {
    if (j->nvslot >= J_VSLOT_MAX) {
        jerr_set(&j->err, "JSON nesting too deep: max %d", BX_MAX_PARSE_DEPTH);
        return NULL;
    }
    BloomValue *v = &j->vslot[j->nvslot++];
    *v = val_none();
    return v;
}

/* Pop the top value slot WITHOUT dropping it: callers either move the value
   to its destination first or call value_drop() themselves. */
static void j_vpop(JParser *j) {
    if (j->nvslot > 0) j->nvslot--;
}

static char **j_ppush(JParser *j) {
    if (j->npslot >= J_PSLOT_MAX) {
        jerr_set(&j->err, "JSON nesting too deep: max %d", BX_MAX_PARSE_DEPTH);
        return NULL;
    }
    char **p = &j->pslot[j->npslot++];
    *p = NULL;
    return p;
}

static JBytes *j_bpush(JParser *j) {
    if (j->nbslot >= J_BSLOT_MAX) {
        jerr_set(&j->err, "JSON nesting too deep: max %d", BX_MAX_PARSE_DEPTH);
        return NULL;
    }
    JBytes *b = &j->bslot[j->nbslot++];
    b->buf = NULL;
    b->len = 0;
    b->cap = 0;
    return b;
}

/* Abort path only: release every still-live registry entry.  The entries are
   disjoint (a pending child value is registered in its parent only until it
   is moved into the parent's container, and value_drop/bx_free do not
   allocate), and they live in the heap ctx, not in frames the longjmp
   unwound. */
static void j_registry_release(JParser *j) {
    while (j->nvslot > 0) value_drop(&j->vslot[--j->nvslot]);
    while (j->npslot > 0) bx_free(j->pslot[--j->npslot]);
    while (j->nbslot > 0) bx_free(j->bslot[--j->nbslot].buf);
}

static int j_isdigit(char c) {
    return c >= '0' && c <= '9';
}

static void j_skip_ws(JParser *j) {
    while (j->pos < j->len) {
        char c = j->s[j->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') j->pos++;
        else break;
    }
}

static int j_hex4(JParser *j, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        if (j->pos >= j->len) return 0;
        char c = j->s[j->pos++];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static void j_utf8_encode(unsigned cp, char *out, size_t *n) {
    if (cp <= 0x7Fu) {
        out[0] = (char)cp;
        *n = 1;
    } else if (cp <= 0x7FFu) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        *n = 2;
    } else if (cp <= 0xFFFFu) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        *n = 3;
    } else {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        *n = 4;
    }
}

/* Parse a JSON string at j->pos (which must be '"').  Returns a malloc'd
   NUL-terminated string in *out.  Fast path copies runs with no escapes.
   The in-flight buffer lives in a registry bslot, so a memory-limit abort
   inside jb_reserve/jb_putmem is released by bx_json_parse's guard. */
static int jparse_string(JParser *j, char **out) {
    if (j->pos >= j->len || j->s[j->pos] != '"') {
        jerr_set(&j->err, "expected string in JSON");
        return 0;
    }
    JBytes *b = j_bpush(j);
    if (!b) return 0;
    j->pos++;

    while (j->pos < j->len) {
        size_t run = 0;
        while (j->pos + run < j->len) {
            unsigned char c = (unsigned char)j->s[j->pos + run];
            if (c == '"' || c == '\\' || c < 0x20) break;
            run++;
        }
        if (run > 0) {
            if (!jb_putmem(b, j->s + j->pos, run, &j->err))
                goto fail;
            j->pos += run;
        }
        if (j->pos >= j->len) {
            jerr_set(&j->err, "unterminated JSON string");
            goto fail;
        }
        char c = j->s[j->pos];
        if (c == '"') {
            j->pos++;
            if (!jb_reserve(b, 0, &j->err))
                goto fail;
            b->buf[b->len] = '\0';
            *out = b->buf;
            b->buf = NULL;               /* ownership passed to the caller */
            j->nbslot--;
            return 1;
        }
        if ((unsigned char)c < 0x20) {
            jerr_set(&j->err, "unescaped control character in JSON string");
            goto fail;
        }
        /* backslash escape */
        j->pos++;
        if (j->pos >= j->len) {
            jerr_set(&j->err, "unterminated escape in JSON string");
            goto fail;
        }
        char e = j->s[j->pos++];
        char chbuf[4];
        size_t chn = 1;
        switch (e) {
            case '"':  chbuf[0] = '"';  break;
            case '\\': chbuf[0] = '\\'; break;
            case '/':  chbuf[0] = '/';  break;
            case 'b':  chbuf[0] = '\b'; break;
            case 'f':  chbuf[0] = '\f'; break;
            case 'n':  chbuf[0] = '\n'; break;
            case 'r':  chbuf[0] = '\r'; break;
            case 't':  chbuf[0] = '\t'; break;
            case 'u': {
                unsigned cp = 0;
                if (!j_hex4(j, &cp)) {
                    jerr_set(&j->err, "invalid \\u escape in JSON string");
                    goto fail;
                }
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    /* high surrogate — must be followed by a low surrogate */
                    if (j->pos + 1 >= j->len || j->s[j->pos] != '\\' ||
                        j->s[j->pos + 1] != 'u') {
                        jerr_set(&j->err,
                                 "invalid surrogate pair in JSON string");
                        goto fail;
                    }
                    j->pos += 2;
                    unsigned lo = 0;
                    if (!j_hex4(j, &lo) || lo < 0xDC00u || lo > 0xDFFFu) {
                        jerr_set(&j->err,
                                 "invalid surrogate pair in JSON string");
                        goto fail;
                    }
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    jerr_set(&j->err,
                             "invalid lone low surrogate in JSON string");
                    goto fail;
                }
                if (cp == 0) {
                    /* BloomX strings are NUL-terminated C strings. */
                    jerr_set(&j->err,
                             "\\u0000 is not supported in BloomX JSON strings");
                    goto fail;
                }
                j_utf8_encode(cp, chbuf, &chn);
                break;
            }
            default:
                jerr_set(&j->err, "invalid escape sequence '\\%c' in JSON string",
                         e);
                goto fail;
        }
        if (!jb_putmem(b, chbuf, chn, &j->err))
            goto fail;
    }

    jerr_set(&j->err, "unterminated JSON string");
fail:
    bx_free(b->buf);
    b->buf = NULL;
    j->nbslot--;
    return 0;
}

/* Parse a JSON number using the strict RFC 8259 grammar.  Integer-looking
   values that fit in long long become VAL_INT; decimals, exponents, and
   out-of-range integers become VAL_FLOAT. */
static int jparse_number(JParser *j, BloomValue *out) {
    const char *s = j->s;
    size_t n = j->len;
    size_t i = j->pos;
    size_t start = i;

    if (i < n && s[i] == '-') i++;
    if (i >= n) {
        jerr_set(&j->err, "incomplete JSON number");
        return 0;
    }
    if (s[i] == '0') {
        i++;
        if (i < n && j_isdigit(s[i])) {
            jerr_set(&j->err, "invalid JSON number: leading zero");
            return 0;
        }
    } else if (s[i] >= '1' && s[i] <= '9') {
        while (i < n && j_isdigit(s[i])) i++;
    } else {
        jerr_set(&j->err, "invalid JSON number");
        return 0;
    }

    int is_float = 0;
    if (i < n && s[i] == '.') {
        is_float = 1;
        i++;
        if (i >= n || !j_isdigit(s[i])) {
            jerr_set(&j->err, "invalid JSON number: expected digit after '.'");
            return 0;
        }
        while (i < n && j_isdigit(s[i])) i++;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        is_float = 1;
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (i >= n || !j_isdigit(s[i])) {
            jerr_set(&j->err, "invalid JSON number: expected exponent digits");
            return 0;
        }
        while (i < n && j_isdigit(s[i])) i++;
    }

    size_t toklen = i - start;
    if (toklen > BX_JSON_MAX_NUMBER) {
        jerr_set(&j->err, "JSON number literal too long");
        return 0;
    }
    char tok[BX_JSON_MAX_NUMBER + 1];
    memcpy(tok, s + start, toklen);
    tok[toklen] = '\0';

    if (!is_float) {
        char *endp = NULL;
        errno = 0;
        long long iv = strtoll(tok, &endp, 10);
        if (errno != ERANGE && endp && *endp == '\0') {
            *out = val_int(iv);
            j->pos = i;
            return 1;
        }
    }

    {
        char *endp = NULL;
        errno = 0;
        double dv = strtod(tok, &endp);
        if (!endp || *endp != '\0' || !isfinite(dv) ||
            (errno == ERANGE && (dv == HUGE_VAL || dv == -HUGE_VAL))) {
            jerr_set(&j->err, "JSON number out of range");
            return 0;
        }
        *out = val_float(dv);
        j->pos = i;
        return 1;
    }
}

static int jparse_value(JParser *j, BloomValue *out, int depth);

static int jparse_value(JParser *j, BloomValue *out, int depth);

/* Store one object key in *map, handling reserved-prefix escaping and
   duplicate keys.  Returns a malloc'd stored key (ownership passes to the
   caller, which keeps it in a registry pslot until map_set_take frees it), or
   NULL on strict error / slot exhaustion.  The in-flight copies live in
   registry pslots so a memory-limit abort cannot abandon them. */
static char *jstore_key(JParser *j, BloomValue *map, const char *key) {
    size_t klen = strlen(key);
    size_t esc_len = strlen(BX_JSON_ESC_PREFIX);
    size_t pre_len = strlen(BX_JSON_PREFIX);

    char **base = j_ppush(j);
    if (!base) return NULL;
    if (strncmp(key, BX_JSON_PREFIX, pre_len) == 0) {
        *base = (char *)bx_malloc(esc_len + klen + 1);
        if (!*base) {
            jerr_set(&j->err, "out of memory while parsing JSON");
            j->npslot--;
            return NULL;
        }
        memcpy(*base, BX_JSON_ESC_PREFIX, esc_len);
        memcpy(*base + esc_len, key, klen + 1);
    } else {
        *base = (char *)bx_malloc(klen + 1);
        if (!*base) {
            jerr_set(&j->err, "out of memory while parsing JSON");
            j->npslot--;
            return NULL;
        }
        memcpy(*base, key, klen + 1);
    }

    if (!map_has(map, *base)) {
        char *r = *base;
        j->npslot--;
        return r;
    }

    if (j->strict) {
        jerr_set(&j->err, "duplicate key '%s' in JSON object", key);
        bx_free(*base);
        j->npslot--;
        return NULL;
    }

    size_t base_len = strlen(*base);
    size_t dup_len = strlen(BX_JSON_DUP_PREFIX);
    char **tag = j_ppush(j);
    if (!tag) {
        bx_free(*base);
        j->npslot--;
        return NULL;
    }
    for (int n = 2; ; n++) {
        size_t need = dup_len + 24 + base_len + 1;
        *tag = (char *)bx_malloc(need);
        if (!*tag) {
            jerr_set(&j->err, "out of memory while parsing JSON");
            bx_free(*base);
            j->npslot--;
            j->npslot--;
            return NULL;
        }
        snprintf(*tag, need, "%s%d_%s", BX_JSON_DUP_PREFIX, n, *base);
        if (!map_has(map, *tag)) {
            if (j->warn) {
                char msg[512];
                snprintf(msg, sizeof(msg),
                         "duplicate key '%s' in object, stored separately as '%s'",
                         key, *tag);
                j->warn(msg);
            }
            char *r = *tag;
            bx_free(*base);
            j->npslot--;                 /* tag */
            j->npslot--;                 /* base */
            return r;
        }
        bx_free(*tag);
        *tag = NULL;
    }
}

static int jparse_object(JParser *j, BloomValue *out, int depth) {
    BloomValue *map = j_vpush(j);
    if (!map) return 0;
    *map = val_map_empty();
    j->pos++; /* '{' */
    j_skip_ws(j);
    if (j->pos < j->len && j->s[j->pos] == '}') {
        j->pos++;
        *out = *map;
        j_vpop(j);
        return 1;
    }

    for (;;) {
        j_skip_ws(j);
        if (j->pos >= j->len || j->s[j->pos] != '"') {
            jerr_set(&j->err, "expected string key in JSON object");
            goto fail;
        }
        char **key = j_ppush(j);
        if (!key) goto fail;
        if (!jparse_string(j, key)) { j->npslot--; goto fail; }
        j_skip_ws(j);
        if (j->pos >= j->len || j->s[j->pos] != ':') {
            jerr_set(&j->err, "expected ':' after JSON object key");
            bx_free(*key);
            j->npslot--;
            goto fail;
        }
        j->pos++;

        BloomValue *val = j_vpush(j);
        if (!val) { bx_free(*key); j->npslot--; goto fail; }
        if (!jparse_value(j, val, depth + 1)) {
            j_vpop(j);
            bx_free(*key);
            j->npslot--;
            goto fail;
        }
        /* stored is NULL while jstore_key runs (a registered NULL is
           harmless); jstore_key registers its own in-flight copies. */
        char **stored = j_ppush(j);
        if (!stored) {
            value_drop(val);
            j_vpop(j);
            bx_free(*key);
            j->npslot--;
            goto fail;
        }
        *stored = jstore_key(j, map, *key);
        bx_free(*key);
        j->npslot--;                     /* key */
        if (!*stored) {
            value_drop(val);
            j_vpop(j);
            j->npslot--;                 /* stored (NULL) */
            goto fail;
        }
        /* val moves into map.  map_set_take grows the map first and only then
           allocates the refcounted key, so an abort inside it leaves *stored
           (registered) and val (registered) to the guard, and nothing
           allocates after the plain key is freed. */
        map_set_take(map, *stored, val);
        j->npslot--;                     /* stored */
        j_vpop(j);                       /* val, now none */

        j_skip_ws(j);
        if (j->pos >= j->len) {
            jerr_set(&j->err, "unterminated JSON object");
            goto fail;
        }
        if (j->s[j->pos] == ',') {
            j->pos++;
            continue;
        }
        if (j->s[j->pos] == '}') {
            j->pos++;
            break;
        }
        jerr_set(&j->err, "expected ',' or '}' in JSON object");
        goto fail;
    }

    *out = *map;
    j_vpop(j);
    return 1;

fail:
    value_drop(map);
    j_vpop(j);
    return 0;
}

static int jparse_array(JParser *j, BloomValue *out, int depth) {
    BloomValue *list = j_vpush(j);
    if (!list) return 0;
    list->type = VAL_LIST;
    list->list.items = NULL;
    list->list.len = 0;
    size_t len = 0, cap = 0;
    j->pos++; /* '[' */
    j_skip_ws(j);
    if (j->pos < j->len && j->s[j->pos] == ']') {
        j->pos++;
        *out = *list;
        j_vpop(j);
        return 1;
    }

    for (;;) {
        BloomValue *val = j_vpush(j);
        if (!val) goto fail;
        if (!jparse_value(j, val, depth + 1)) goto fail;

        if (len >= cap) {
            size_t nc = cap ? cap * 2 : 8;
            if (nc > BX_JSON_MAX_BYTES / sizeof(BloomValue)) {
                jerr_set(&j->err, "JSON array too large");
                goto fail;
            }
            bx_list_grow(list, (int)nc);   /* refcounted buffer, slots VAL_NONE */
            cap = nc;
        }
        list->list.items[len++] = *val; /* ownership moved into items */
        *val = val_none();
        j_vpop(j);

        j_skip_ws(j);
        if (j->pos >= j->len) {
            jerr_set(&j->err, "unterminated JSON array");
            goto fail;
        }
        if (j->s[j->pos] == ',') {
            j->pos++;
            continue;
        }
        if (j->s[j->pos] == ']') {
            j->pos++;
            break;
        }
        jerr_set(&j->err, "expected ',' or ']' in JSON array");
        goto fail;
    }

    {
        list->list.len = (int)len;
        ((BxListHdr *)list->list.items)[-1].len = (int)len;
        *out = *list;
    }
    j_vpop(j);
    return 1;

fail:
    if (&j->vslot[j->nvslot - 1] != list) {
        /* a registered pending value above `list`: drop it before the list
           (it is not one of the list's items) */
        value_drop(&j->vslot[--j->nvslot]);
    }
    value_drop(list);
    j_vpop(j);
    return 0;
}

static int jparse_value(JParser *j, BloomValue *out, int depth) {
    j_skip_ws(j);
    if (j->pos >= j->len) {
        jerr_set(&j->err, "unexpected end of JSON input");
        return 0;
    }
    char c = j->s[j->pos];

    if (c == '{' || c == '[') {
        if (depth >= BX_MAX_PARSE_DEPTH) {
            jerr_set(&j->err, "JSON nesting too deep: max %d",
                     BX_MAX_PARSE_DEPTH);
            return 0;
        }
        if (c == '{') return jparse_object(j, out, depth);
        return jparse_array(j, out, depth);
    }

    if (c == '"') {
        char **sp = j_ppush(j);
        if (!sp) return 0;
        if (!jparse_string(j, sp)) { j->npslot--; return 0; }
        char *plain = *sp;
        *sp = NULL;                      /* val_str_take owns it (and frees it
                                            itself if its allocation aborts) */
        j->npslot--;
        *out = val_str_take(plain);
        return 1;
    }

    if (c == 't') {
        if (j->len - j->pos >= 4 && memcmp(j->s + j->pos, "true", 4) == 0) {
            j->pos += 4;
            *out = val_bool(1);
            return 1;
        }
        jerr_set(&j->err, "invalid JSON literal (expected 'true')");
        return 0;
    }
    if (c == 'f') {
        if (j->len - j->pos >= 5 && memcmp(j->s + j->pos, "false", 5) == 0) {
            j->pos += 5;
            *out = val_bool(0);
            return 1;
        }
        jerr_set(&j->err, "invalid JSON literal (expected 'false')");
        return 0;
    }
    if (c == 'n') {
        if (j->len - j->pos >= 4 && memcmp(j->s + j->pos, "null", 4) == 0) {
            j->pos += 4;
            *out = val_none();
            return 1;
        }
        jerr_set(&j->err, "invalid JSON literal (expected 'null')");
        return 0;
    }
    if (c == '-' || j_isdigit(c)) return jparse_number(j, out);

    jerr_set(&j->err, "unexpected character '%c' in JSON", c);
    return 0;
}

int bx_json_parse(const char *text, size_t len, int strict,
                  BloomValue *out, char *err, size_t err_cap,
                  void (*warn)(const char *msg)) {
    if (!out) return 0;
    *out = val_none();
    if (err && err_cap) err[0] = '\0';
    if (!text) {
        if (err) snprintf(err, err_cap, "JSON input is null");
        return 0;
    }
    if (len > BX_JSON_MAX_BYTES) {
        if (err) snprintf(err, err_cap, "JSON input exceeds the 64 MB limit");
        return 0;
    }

    /* R1: the parser state and its abort-cleanup pools live in one plain
       malloc'd ctx (not charged to the memory budget, so the pools cannot
       abort).  On a memory-limit abort the guard releases every in-progress
       container, pending value and buffer the registry still holds, frees the
       ctx and rethrows. */
    JParseCtx *cx = (JParseCtx *)calloc(1, sizeof(JParseCtx));
    if (!cx) {
        if (err) snprintf(err, err_cap, "out of memory while parsing JSON");
        return 0;
    }
    JParser *j = &cx->j;
    j->s = text;
    j->len = len;
    j->pos = 0;
    j->strict = strict;
    j->err.buf = err;
    j->err.cap = err_cap;
    j->warn = warn;
    j->vslot = cx->vslot;
    j->pslot = cx->pslot;
    j->bslot = cx->bslot;

    ErrorGuard pg;
    error_guard_push(&pg);
    if (setjmp(pg.jmp) != 0) {
        error_guard_pop(&pg);
        j_registry_release(j);
        free(cx);
        error_rethrow();
    }

    j_skip_ws(j);
    if (j->pos >= j->len) {
        jerr_set(&j->err, "empty JSON input");
        error_guard_pop(&pg);
        free(cx);
        return 0;
    }

    BloomValue v = val_none();
    if (!jparse_value(j, &v, 0)) {
        error_guard_pop(&pg);
        free(cx);
        return 0;
    }

    j_skip_ws(j);
    if (j->pos != j->len) {
        jerr_set(&j->err, "trailing characters after JSON value");
        value_drop(&v);
        error_guard_pop(&pg);
        free(cx);
        return 0;
    }
    error_guard_pop(&pg);
    free(cx);
    *out = v;
    return 1;
}

/* ─── stringifier ──────────────────────────────────────────────────────────── */

/* Format a double with the shortest of %.15g/%.16g/%.17g that round-trips
   through strtod().  Caller guarantees the value is finite.  The 15-digit
   case is by far the most common, so it is tried first and the 17-digit
   fallback is emitted without re-checking. */
static void j_format_double(double d, char *buf, size_t cap) {
    snprintf(buf, cap, "%.15g", d);
    char *end = NULL;
    double back = strtod(buf, &end);
    if (end && *end == '\0' && back == d) return;
    snprintf(buf, cap, "%.16g", d);
    end = NULL;
    back = strtod(buf, &end);
    if (end && *end == '\0' && back == d) return;
    snprintf(buf, cap, "%.17g", d);
}

static int jout_string(JBytes *o, const char *s, JErr *e) {
    if (!jb_putc(o, '"', e)) return 0;
    if (!s) s = "";
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        /* fast path: copy a run of characters that need no escaping */
        const unsigned char *start = p;
        while (*p >= 0x20 && *p != '"' && *p != '\\') p++;
        if (p > start && !jb_putmem(o, (const char *)start, (size_t)(p - start), e))
            return 0;
        if (!*p) break;
        unsigned char c = *p++;
        switch (c) {
            case '"':  if (!jb_putmem(o, "\\\"", 2, e)) return 0; break;
            case '\\': if (!jb_putmem(o, "\\\\", 2, e)) return 0; break;
            case '\b': if (!jb_putmem(o, "\\b", 2, e)) return 0; break;
            case '\f': if (!jb_putmem(o, "\\f", 2, e)) return 0; break;
            case '\n': if (!jb_putmem(o, "\\n", 2, e)) return 0; break;
            case '\r': if (!jb_putmem(o, "\\r", 2, e)) return 0; break;
            case '\t': if (!jb_putmem(o, "\\t", 2, e)) return 0; break;
            default: {
                /* Control characters (< 0x20) are escaped; the run scanner
                   above guarantees that is the only thing reaching here. */
                char esc[7];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                if (!jb_putmem(o, esc, 6, e)) return 0;
                break;
            }
        }
    }
    return jb_putc(o, '"', e);
}

/* Reverse the internal key tagging (see json.h). */
static const char *jvisible_key(const char *key) {
    size_t dup_len = strlen(BX_JSON_DUP_PREFIX);
    size_t esc_len = strlen(BX_JSON_ESC_PREFIX);
    if (strncmp(key, BX_JSON_DUP_PREFIX, dup_len) == 0) {
        const char *p = key + dup_len;
        const char *q = p;
        while (*q >= '0' && *q <= '9') q++;
        if (q > p && *q == '_') key = q + 1;
    }
    if (strncmp(key, BX_JSON_ESC_PREFIX, esc_len) == 0) key += esc_len;
    return key;
}

static int jout_value(JBytes *o, BloomValue v, int depth, JErr *e) {
    switch (v.type) {
        case VAL_NONE:
            return jb_putmem(o, "null", 4, e);

        case VAL_BOOL:
            return v.b ? jb_putmem(o, "true", 4, e)
                       : jb_putmem(o, "false", 5, e);

        case VAL_INT: {
            char buf[24];
            char *q = buf + sizeof(buf);
            unsigned long long u;
            int neg = v.i < 0;
            u = neg ? (unsigned long long)(-(v.i + 1)) + 1ull
                    : (unsigned long long)v.i;
            do { *--q = (char)('0' + (u % 10)); u /= 10; } while (u);
            if (neg) *--q = '-';
            return jb_putmem(o, q, (size_t)(buf + sizeof(buf) - q), e);
        }

        case VAL_FLOAT: {
            if (!isfinite(v.f)) {
                jerr_set(e, "cannot serialize non-finite float to JSON");
                return 0;
            }
            char buf[64];
            j_format_double(v.f, buf, sizeof(buf));
            int need_dot = 1;
            for (const char *p = buf; *p; p++) {
                if (*p == '.' || *p == 'e' || *p == 'E') { need_dot = 0; break; }
            }
            if (!jb_putmem(o, buf, strlen(buf), e)) return 0;
            if (need_dot && !jb_putmem(o, ".0", 2, e)) return 0;
            return 1;
        }

        case VAL_STR:
            return jout_string(o, v.s, e);

        case VAL_LIST: {
            if (depth >= BX_MAX_PARSE_DEPTH) {
                jerr_set(e, "JSON nesting too deep to serialize: max %d",
                         BX_MAX_PARSE_DEPTH);
                return 0;
            }
            if (!jb_putc(o, '[', e)) return 0;
            for (int i = 0; i < v.list.len; i++) {
                if (i > 0 && !jb_putc(o, ',', e)) return 0;
                if (!jout_value(o, v.list.items[i], depth + 1, e)) return 0;
            }
            return jb_putc(o, ']', e);
        }

        case VAL_MAP: {
            if (depth >= BX_MAX_PARSE_DEPTH) {
                jerr_set(e, "JSON nesting too deep to serialize: max %d",
                         BX_MAX_PARSE_DEPTH);
                return 0;
            }
            if (!jb_putc(o, '{', e)) return 0;
            int first = 1;
            for (int oi = 0; oi < v.map.order_len; oi++) {
                int slot = v.map.order[oi];
                if (!v.map.states || v.map.states[slot] != 1) continue;
                if (!first && !jb_putc(o, ',', e)) return 0;
                first = 0;
                const char *key = jvisible_key(v.map.keys[slot]);
                if (!jout_string(o, key, e)) return 0;
                if (!jb_putc(o, ':', e)) return 0;
                if (!jout_value(o, v.map.vals[slot], depth + 1, e)) return 0;
            }
            return jb_putc(o, '}', e);
        }

        case VAL_FUNC:
            jerr_set(e, "cannot serialize function to JSON");
            return 0;

        case VAL_RETURN:
        case VAL_BREAK:
        case VAL_CONTINUE:
        default:
            jerr_set(e, "cannot serialize internal value to JSON");
            return 0;
    }
}

int bx_json_stringify(BloomValue value, char **out,
                      char *err, size_t err_cap) {
    if (out) *out = NULL;
    if (err && err_cap) err[0] = '\0';

    JErr e;
    e.buf = err;
    e.cap = err_cap;

    /* Round 4, item E: `o` is volatile so the cleanup below sees the buffer
       actually allocated when a memory-limit abort fires inside jb_reserve()
       (bx_realloc). */
    volatile JBytes o;
    o.buf = NULL;
    o.len = 0;
    o.cap = 0;

    ErrorGuard sg;
    error_guard_push(&sg);
    if (setjmp(sg.jmp) != 0) {
        error_guard_pop(&sg);
        bx_free((void *)o.buf);
        error_rethrow();
    }
    int ok = jout_value((JBytes *)&o, value, 0, &e) &&
             jb_reserve((JBytes *)&o, 0, &e);
    error_guard_pop(&sg);
    if (!ok) {
        bx_free((void *)o.buf);
        return 0;
    }
    if (out) {
        *out = (char *)o.buf;
    } else {
        bx_free((void *)o.buf);
    }
    return 1;
}

/* ─── backend table ────────────────────────────────────────────────────────── */

static const BxJsonBackend k_scalar_backend = {
    "scalar",
    bx_json_parse,
    bx_json_stringify
};

const BxJsonBackend *bx_json_scalar_backend(void) {
    return &k_scalar_backend;
}

const BxJsonBackend *bx_json_backend_default(void) {
    /* Default build: scalar only.  A future SIMD backend can be selected here. */
    return &k_scalar_backend;
}
