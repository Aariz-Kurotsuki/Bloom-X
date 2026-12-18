/* 14_json — build 10,000 JSON objects, parse, stringify, re-parse, checksum
   Self-contained mini JSON DOM: recursive-descent parser plus a serializer
   writing into a growable buffer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal JVal;
struct JVal {
    JType type;
    double num;
    int b;
    char *str;          /* J_STR value */
    int len;            /* J_ARR items / J_OBJ members */
    JVal **items;       /* J_ARR items / J_OBJ values */
    char **keys;        /* J_OBJ member keys */
};

static JVal *jnew(JType t) {
    JVal *v = calloc(1, sizeof *v);
    if (!v) exit(1);
    v->type = t;
    return v;
}
static char *jdup(const char *s, size_t n) {
    char *r = malloc(n + 1);
    if (!r) exit(1);
    memcpy(r, s, n);
    r[n] = '\0';
    return r;
}
static void jpush(JVal *v, JVal *item) {
    JVal **p = realloc(v->items, sizeof *p * (size_t)(v->len + 1));
    if (!p) exit(1);
    v->items = p;
    v->items[v->len++] = item;
}
static void jobj_add(JVal *o, char *key, JVal *val) {
    JVal **pi = realloc(o->items, sizeof *pi * (size_t)(o->len + 1));
    char **pk = realloc(o->keys, sizeof *pk * (size_t)(o->len + 1));
    if (!pi || !pk) exit(1);
    o->items = pi;
    o->keys = pk;
    o->keys[o->len] = key;
    o->items[o->len] = val;
    o->len++;
}

/* ── parser ─────────────────────────────────────────────────────────────── */

typedef struct { const char *s; size_t i; } P;

static void skip_ws(P *p) {
    while (p->s[p->i] == ' ' || p->s[p->i] == '\n' || p->s[p->i] == '\t' || p->s[p->i] == '\r')
        p->i++;
}

static char *parse_string(P *p) {
    if (p->s[p->i] == '"') p->i++;
    size_t start = p->i;
    while (p->s[p->i] && p->s[p->i] != '"') {
        if (p->s[p->i] == '\\' && p->s[p->i + 1]) p->i++;
        p->i++;
    }
    char *r = jdup(p->s + start, p->i - start);
    if (p->s[p->i] == '"') p->i++;
    return r;
}

static JVal *parse_value(P *p) {
    skip_ws(p);
    char c = p->s[p->i];
    if (c == '{') {
        JVal *o = jnew(J_OBJ);
        p->i++;
        skip_ws(p);
        if (p->s[p->i] == '}') { p->i++; return o; }
        for (;;) {
            skip_ws(p);
            char *key = parse_string(p);
            skip_ws(p);
            if (p->s[p->i] == ':') p->i++;
            jobj_add(o, key, parse_value(p));
            skip_ws(p);
            if (p->s[p->i] == ',') { p->i++; continue; }
            if (p->s[p->i] == '}') p->i++;
            return o;
        }
    }
    if (c == '[') {
        JVal *a = jnew(J_ARR);
        p->i++;
        skip_ws(p);
        if (p->s[p->i] == ']') { p->i++; return a; }
        for (;;) {
            jpush(a, parse_value(p));
            skip_ws(p);
            if (p->s[p->i] == ',') { p->i++; continue; }
            if (p->s[p->i] == ']') p->i++;
            return a;
        }
    }
    if (c == '"') {
        JVal *s = jnew(J_STR);
        s->str = parse_string(p);
        return s;
    }
    if (strncmp(p->s + p->i, "true", 4) == 0)  { p->i += 4; JVal *v = jnew(J_BOOL); v->b = 1; return v; }
    if (strncmp(p->s + p->i, "false", 5) == 0) { p->i += 5; return jnew(J_BOOL); }
    if (strncmp(p->s + p->i, "null", 4) == 0)  { p->i += 4; return jnew(J_NULL); }
    char *end = NULL;
    double d = strtod(p->s + p->i, &end);
    if (end == p->s + p->i) { p->i++; return jnew(J_NULL); }   /* malformed: skip */
    p->i = (size_t)(end - p->s);
    JVal *n = jnew(J_NUM);
    n->num = d;
    return n;
}

static JVal *jparse(const char *text) {
    P p = { text, 0 };
    return parse_value(&p);
}

static JVal *obj_get(JVal *o, const char *key) {
    if (o->type != J_OBJ) return NULL;
    for (int i = 0; i < o->len; i++)
        if (strcmp(o->keys[i], key) == 0) return o->items[i];
    return NULL;
}

static void jfree(JVal *v) {
    if (!v) return;
    free(v->str);
    for (int i = 0; i < v->len; i++) {
        jfree(v->items[i]);
        if (v->keys) free(v->keys[i]);
    }
    free(v->items);
    free(v->keys);
    free(v);
}

/* ── serializer ─────────────────────────────────────────────────────────── */

typedef struct { char *buf; size_t len, cap; } Out;

static void out_reserve(Out *o, size_t extra) {
    if (o->len + extra + 1 <= o->cap) return;
    while (o->len + extra + 1 > o->cap) o->cap *= 2;
    o->buf = realloc(o->buf, o->cap);
    if (!o->buf) exit(1);
}
static void out_ch(Out *o, char c) { out_reserve(o, 1); o->buf[o->len++] = c; }
static void out_str(Out *o, const char *s) {
    size_t n = strlen(s);
    out_reserve(o, n);
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}

static void ser(JVal *v, Out *o) {
    switch (v->type) {
        case J_NULL: out_str(o, "null"); break;
        case J_BOOL: out_str(o, v->b ? "true" : "false"); break;
        case J_NUM: {
            char tmp[40];
            int n = snprintf(tmp, sizeof tmp, "%.17g", v->num);
            out_reserve(o, (size_t)n);
            memcpy(o->buf + o->len, tmp, (size_t)n);
            o->len += (size_t)n;
            break;
        }
        case J_STR:
            out_ch(o, '"');
            for (const char *s = v->str; *s; s++) {
                if (*s == '"' || *s == '\\') out_ch(o, '\\');
                out_ch(o, *s);
            }
            out_ch(o, '"');
            break;
        case J_ARR:
            out_ch(o, '[');
            for (int i = 0; i < v->len; i++) {
                if (i) out_ch(o, ',');
                ser(v->items[i], o);
            }
            out_ch(o, ']');
            break;
        case J_OBJ:
            out_ch(o, '{');
            for (int i = 0; i < v->len; i++) {
                if (i) out_ch(o, ',');
                JVal k = {0};
                k.type = J_STR;
                k.str = v->keys[i];
                ser(&k, o);
                out_ch(o, ':');
                ser(v->items[i], o);
            }
            out_ch(o, '}');
            break;
    }
}

int main(void) {
    const int n = 10000;
    Out text = { malloc(1 << 21), 0, 1 << 21 };
    Out out = { malloc(1 << 22), 0, 1 << 22 };
    if (!text.buf || !out.buf) return 1;
    out_ch(&text, '[');
    for (int i = 0; i < n; i++) {
        char buf[160];
        int k = snprintf(buf, sizeof buf,
                         "{\"id\":%d,\"ok\":true,\"tags\":[\"alpha\",\"beta\"],\"score\":%.17g}",
                         i, (double)i * 1.5);
        if (i) out_ch(&text, ',');
        out_reserve(&text, (size_t)k);
        memcpy(text.buf + text.len, buf, (size_t)k);
        text.len += (size_t)k;
    }
    out_ch(&text, ']');
    text.buf[text.len] = '\0';

    JVal *doc = jparse(text.buf);
    ser(doc, &out);
    out.buf[out.len] = '\0';
    JVal *doc2 = jparse(out.buf);

    long long sum_ids = 0;
    double sum_scores = 0.0;
    for (int i = 0; i < doc2->len; i++) {
        JVal *item = doc2->items[i];
        sum_ids += (long long)obj_get(item, "id")->num;
        sum_scores += obj_get(item, "score")->num;
    }
    printf("%d %d %lld %lld\n", doc->len, doc2->len, sum_ids, (long long)(sum_scores * 2.0));

    jfree(doc);
    jfree(doc2);
    free(text.buf);
    free(out.buf);
    return 0;
}
