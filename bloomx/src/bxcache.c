/* bxcache.c — compiled-program cache (.bxc): parsed-AST serialization.
 *
 * Format details and the reasoning for caching the AST instead of raw
 * bytecode are in bxcache.h.  Everything here uses plain malloc/free and never
 * raises a Bloom-X error: a broken cache must only ever cost a cache miss.
 *
 * AST payload layout (recursive, little-endian):
 *   node    := u8 0                       (NULL node, e.g. absent default)
 *            | u8 1, u16 type, u8 flags, i32 line, i32 col,
 *              i64 int_val, u64 float_bits, i32 bool_val,
 *              str str_val, str namespace, str index_var, str return_type,
 *              u32 child_count, node child_count,
 *              u32 param_count,
 *                (str param_name, str param_type, node param_default)*
 *   str     := u32 len | u32 0xFFFFFFFF (NULL) + len raw bytes
 *   flags   := bit0 throttle, bit1 grouped
 *
 * Bump BXCACHE_FORMAT_VERSION (and the signature) whenever the ASTNode layout
 * or this encoding changes; old files then miss and are rewritten.
 */
#include "bxcache.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
/* realpath is XSI; not declared under -std=c99 with only _POSIX_C_SOURCE. */
extern char *realpath(const char *restrict path, char *restrict resolved_path);
#endif

#include "version.h"
#include "value.h"
#include "env.h"
#include "vm.h"
#include "jit/jit_config.h"

#define BXCACHE_FORMAT_VERSION 4u
#define BXCACHE_MAX_FILE       (64u * 1024u * 1024u)
#define BXCACHE_MAX_DEPTH      4096
#define BXCACHE_MAX_CHILDREN   4000000u
#define BXCACHE_MAX_NODE_TYPE  ((unsigned)NODE_CALLBACK)

static int g_cache_enabled = 1;

void bxcache_set_enabled(int on) { g_cache_enabled = on ? 1 : 0; }

static int env_flag(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

int bxcache_enabled(void) {
    if (!g_cache_enabled) return 0;
    return env_flag("BLOOMX_NO_CACHE") ? 0 : 1;
}

static void cache_debug(const char *what, const char *path, const char *why) {
    if (!env_flag("BLOOMX_CACHE_DEBUG")) return;
    if (why && *why) fprintf(stderr, "bxcache: %s %s [%s]\n", what, path, why);
    else             fprintf(stderr, "bxcache: %s %s\n", what, path);
}

/* ─── hashing ──────────────────────────────────────────────────────────────── */

static uint64_t fnv1a64(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* ─── cache location ───────────────────────────────────────────────────────── */

static int cache_dir(char *out, size_t cap) {
    const char *dir = getenv("BLOOMX_CACHE_DIR");
    if (dir && *dir) {
        if (strlen(dir) >= cap) return 0;
        strcpy(out, dir);
        return 1;
    }
#ifdef _WIN32
    return 0;
#else
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) {
        int n = snprintf(out, cap, "%s/bloomx", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(out, cap, "%s/.cache/bloomx", home);
        return n > 0 && (size_t)n < cap;
    }
    return 0;
#endif
}

/* Canonical form of `identity` when the path resolves, else the input. */
static void canonical_identity(const char *identity, char *out, size_t cap) {
#ifdef _WIN32
    (void)identity;
    out[0] = '\0';
    return;
#else
    char buf[4096];
    if (realpath(identity, buf) && strlen(buf) < cap) {
        strcpy(out, buf);
        return;
    }
    if (strlen(identity) < cap) {
        strcpy(out, identity);
        return;
    }
    out[0] = '\0';
#endif
}

int bxcache_path_for(const char *identity, char *out, size_t out_size) {
    if (!identity || !*identity || !out || out_size == 0) return 0;
    char dir[768];
    if (!cache_dir(dir, sizeof(dir))) return 0;

    char canon[1024];
    canonical_identity(identity, canon, sizeof(canon));
    if (!canon[0]) return 0;

    /* Sanitized base name (for humans reading the cache directory). */
    const char *base = strrchr(canon, '/');
    base = base ? base + 1 : canon;
    char prefix[49];
    size_t pi = 0;
    for (const unsigned char *p = (const unsigned char *)base; *p && pi < 48; p++) {
        int ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                 (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-';
        prefix[pi++] = ok ? (char)*p : '_';
    }
    prefix[pi] = '\0';
    if (pi == 0) { strcpy(prefix, "prog"); }

    uint64_t key = fnv1a64(canon, strlen(canon));
    int n = snprintf(out, out_size, "%s/%s-%016llx.bxc", dir, prefix,
                     (unsigned long long)key);
    return n > 0 && (size_t)n < out_size;
}

#ifndef _WIN32
static int ensure_dir(const char *path) {
    char tmp[1200];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return 0;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return 0;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return 0;
    return 1;
}
#endif

/* ─── growable byte buffer (save side) ─────────────────────────────────────── */

typedef struct {
    uint8_t *data;
    size_t   len, cap;
    int      err;
} Buf;

static void buf_reserve(Buf *b, size_t extra) {
    if (b->err) return;
    if (extra > BXCACHE_MAX_FILE || b->len > BXCACHE_MAX_FILE - extra) {
        b->err = 1;
        return;
    }
    size_t need = b->len + extra;
    if (need <= b->cap) return;
    size_t ncap = b->cap ? b->cap : 1024;
    while (ncap < need) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) { b->err = 1; return; }
    b->data = nd;
    b->cap = ncap;
}

static void buf_bytes(Buf *b, const void *p, size_t n) {
    buf_reserve(b, n);
    if (b->err) return;
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void buf_u8(Buf *b, uint8_t v) { buf_bytes(b, &v, 1); }

static void buf_u32(Buf *b, uint32_t v) {
    uint8_t t[4] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF),
                     (uint8_t)((v >> 16) & 0xFF), (uint8_t)((v >> 24) & 0xFF) };
    buf_bytes(b, t, 4);
}

static void buf_u64(Buf *b, uint64_t v) {
    uint8_t t[8];
    for (int i = 0; i < 8; i++) t[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
    buf_bytes(b, t, 8);
}

static void buf_i32(Buf *b, int32_t v) { buf_u32(b, (uint32_t)v); }
static void buf_i64(Buf *b, int64_t v) { buf_u64(b, (uint64_t)v); }

static void buf_str(Buf *b, const char *s) {
    if (!s) { buf_u32(b, 0xFFFFFFFFu); return; }
    size_t len = strlen(s);
    if (len >= 0xFFFFFFFEu) { b->err = 1; return; }
    buf_u32(b, (uint32_t)len);
    buf_bytes(b, s, len);
}

static void write_node(Buf *b, const ASTNode *n, int depth) {
    if (b->err) return;
    if (!n) { buf_u8(b, 0); return; }
    if (depth > BXCACHE_MAX_DEPTH) { b->err = 1; return; }
    buf_u8(b, 1);
    buf_u32(b, (uint32_t)(uint16_t)n->type);
    uint8_t flags = (uint8_t)((n->throttle ? 1 : 0) | (n->grouped ? 2 : 0));
    buf_u8(b, flags);
    buf_i32(b, n->line);
    buf_i32(b, n->col);
    buf_i64(b, (int64_t)n->int_val);
    uint64_t fbits = 0;
    memcpy(&fbits, &n->float_val, sizeof(fbits));
    buf_u64(b, fbits);
    buf_i32(b, n->bool_val);
    buf_str(b, n->str_val);
    buf_str(b, n->namespace);
    buf_str(b, n->index_var);
    buf_str(b, n->return_type);

    uint32_t cc = n->child_count < 0 ? 0u : (uint32_t)n->child_count;
    buf_u32(b, cc);
    for (uint32_t i = 0; i < cc; i++)
        write_node(b, n->children ? n->children[i] : NULL, depth + 1);

    uint32_t pc = n->param_count < 0 ? 0u : (uint32_t)n->param_count;
    buf_u32(b, pc);
    for (uint32_t i = 0; i < pc; i++) {
        buf_str(b, n->param_names ? n->param_names[i] : NULL);
        buf_str(b, n->param_types ? n->param_types[i] : NULL);
        write_node(b, n->param_defaults ? n->param_defaults[i] : NULL, depth + 1);
    }
}

/* ─── bounded reader (load side) ───────────────────────────────────────────── */

typedef struct {
    const uint8_t *p;
    size_t         len, pos;
    int            err;
} Rd;

static int rd_need(Rd *r, size_t n) {
    if (r->err || n > r->len - r->pos) { r->err = 1; return 0; }
    return 1;
}

static uint8_t rd_u8(Rd *r) {
    if (!rd_need(r, 1)) return 0;
    return r->p[r->pos++];
}

static uint32_t rd_u32(Rd *r) {
    if (!rd_need(r, 4)) return 0;
    const uint8_t *q = r->p + r->pos;
    r->pos += 4;
    return (uint32_t)q[0] | ((uint32_t)q[1] << 8) | ((uint32_t)q[2] << 16) |
           ((uint32_t)q[3] << 24);
}

static uint64_t rd_u64(Rd *r) {
    if (!rd_need(r, 8)) return 0;
    const uint8_t *q = r->p + r->pos;
    r->pos += 8;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)q[i]) << (8 * i);
    return v;
}

static int32_t rd_i32(Rd *r) { return (int32_t)rd_u32(r); }
static int64_t rd_i64(Rd *r) { return (int64_t)rd_u64(r); }

static char *rd_str(Rd *r) {
    uint32_t len = rd_u32(r);
    if (r->err) return NULL;
    if (len == 0xFFFFFFFFu) return NULL;
    if (!rd_need(r, (size_t)len)) return NULL;
    /* AST strings live in bx_ blocks: ast_free() releases them with bx_free(). */
    char *s = (char *)bx_malloc((size_t)len + 1);
    if (!s) { r->err = 1; return NULL; }
    if (len) memcpy(s, r->p + r->pos, len);
    s[len] = '\0';
    r->pos += len;
    return s;
}

static ASTNode *read_node(Rd *r, int depth) {
    if (r->err) return NULL;
    uint8_t present = rd_u8(r);
    if (r->err || !present) return NULL;
    if (present != 1) { r->err = 1; return NULL; }
    if (depth > BXCACHE_MAX_DEPTH) { r->err = 1; return NULL; }

    ASTNode *n = (ASTNode *)bx_calloc(1, sizeof(ASTNode));
    if (!n) { r->err = 1; return NULL; }

    uint32_t type = rd_u32(r);
    if (r->err || type > BXCACHE_MAX_NODE_TYPE) { r->err = 1; ast_free(n); return NULL; }
    n->type = (NodeType)type;
    uint8_t flags = rd_u8(r);
    n->throttle = (flags & 1) ? 1 : 0;
    n->grouped  = (flags & 2) ? 1 : 0;
    n->line     = rd_i32(r);
    n->col      = rd_i32(r);
    n->int_val  = (long long)rd_i64(r);
    uint64_t fbits = rd_u64(r);
    memcpy(&n->float_val, &fbits, sizeof(fbits));
    n->bool_val = rd_i32(r);
    n->str_val     = rd_str(r);
    if (r->err) { ast_free(n); return NULL; }
    n->namespace   = rd_str(r);
    if (r->err) { ast_free(n); return NULL; }
    n->index_var   = rd_str(r);
    if (r->err) { ast_free(n); return NULL; }
    n->return_type = rd_str(r);
    if (r->err) { ast_free(n); return NULL; }

    uint32_t cc = rd_u32(r);
    /* Each child encodes as at least one byte, so a count larger than the
       bytes left in the payload is forged: reject before allocating. */
    if (r->err || cc > BXCACHE_MAX_CHILDREN ||
        (size_t)cc > r->len - r->pos) { r->err = 1; ast_free(n); return NULL; }
    if (cc > 0) {
        n->children = (ASTNode **)bx_calloc((size_t)cc, sizeof(ASTNode *));
        if (!n->children) { r->err = 1; ast_free(n); return NULL; }
        n->child_count = (int)cc;
        n->child_cap = (int)cc;
        for (uint32_t i = 0; i < cc; i++) {
            n->children[i] = read_node(r, depth + 1);
            if (r->err) { ast_free(n); return NULL; }
        }
    }

    uint32_t pc = rd_u32(r);
    /* Each param needs >= 4 (name len) + 4 (type len) + 1 (default node)
       bytes; bound the allocation by what the payload can actually hold. */
    if (r->err || pc > BXCACHE_MAX_CHILDREN ||
        (size_t)pc > (r->len - r->pos) / 9) { r->err = 1; ast_free(n); return NULL; }
    if (pc > 0) {
        n->param_names    = (char **)bx_calloc((size_t)pc, sizeof(char *));
        n->param_types    = (char **)bx_calloc((size_t)pc, sizeof(char *));
        n->param_defaults = (ASTNode **)bx_calloc((size_t)pc, sizeof(ASTNode *));
        if (!n->param_names || !n->param_types || !n->param_defaults) {
            bx_free(n->param_names);
            bx_free(n->param_types);
            bx_free(n->param_defaults);
            n->param_names = NULL;
            n->param_types = NULL;
            n->param_defaults = NULL;
            r->err = 1; ast_free(n); return NULL;
        }
        n->param_count = (int)pc;
        for (uint32_t i = 0; i < pc; i++) {
            n->param_names[i] = rd_str(r);
            if (r->err || !n->param_names[i]) { r->err = 1; ast_free(n); return NULL; }
            n->param_types[i] = rd_str(r);
            if (r->err) { ast_free(n); return NULL; }
            n->param_defaults[i] = read_node(r, depth + 1);
            if (r->err) { ast_free(n); return NULL; }
        }
    }
    return n;
}

/* ─── signature ────────────────────────────────────────────────────────────── */

static void build_signature(char *out, size_t cap) {
    snprintf(out, cap, "bloomx=%s;fmt=%u;slot=%d;jit=%d;ptr=%u",
             BLOOMX_VERSION, BXCACHE_FORMAT_VERSION,
             (int)BLOOMX_SLOT_FASTPATH, (int)BLOOMX_JIT_FASTPATH,
             (unsigned)(sizeof(void *) * 8));
}

/* ─── load ─────────────────────────────────────────────────────────────────── */

ASTNode *bxcache_load(const char *identity, const char *source, size_t source_len) {
    if (!identity || !source || !bxcache_enabled()) return NULL;
    char path[1200];
    if (!bxcache_path_for(identity, path, sizeof(path))) return NULL;

    FILE *f = fopen(path, "rb");
    if (!f) { cache_debug("miss", path, "no file"); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); cache_debug("miss", path, "seek"); return NULL; }
    long fsz = ftell(f);
    if (fsz < 0 || (unsigned long)fsz > BXCACHE_MAX_FILE) {
        fclose(f); cache_debug("miss", path, "bad size"); return NULL;
    }
    rewind(f);
    uint8_t *file = (uint8_t *)malloc((size_t)fsz + 1);
    if (!file) { fclose(f); cache_debug("miss", path, "out of memory"); return NULL; }
    size_t got = fread(file, 1, (size_t)fsz, f);
    fclose(f);
    if (got != (size_t)fsz) { free(file); cache_debug("miss", path, "short read"); return NULL; }

    const char *why = "corrupt header";
    Rd r = { file, (size_t)fsz, 0, 0 };
    ASTNode *ast = NULL;

    if (fsz < 20 || memcmp(file, "BXBX", 4) != 0) goto miss;
    r.pos = 4;
    if (rd_u32(&r) != BXCACHE_FORMAT_VERSION) { why = "format version"; goto miss; }
    {
        uint32_t sig_len = rd_u32(&r);
        char sig[160];
        build_signature(sig, sizeof(sig));
        if (r.err || sig_len != strlen(sig) || !rd_need(&r, sig_len) ||
            memcmp(r.p + r.pos, sig, sig_len) != 0) {
            why = "compiler signature";
            goto miss;
        }
        r.pos += sig_len;
    }
    {
        uint64_t slen = rd_u64(&r), shash = rd_u64(&r);
        if (r.err) goto miss;
        if (slen != (uint64_t)source_len) { why = "source size"; goto miss; }
        if (shash != fnv1a64(source, source_len)) { why = "source hash"; goto miss; }
    }
    {
        uint64_t plen = rd_u64(&r), phash = rd_u64(&r);
        if (r.err) goto miss;
        if (r.len - r.pos != plen) { why = "payload length"; goto miss; }
        if (phash != fnv1a64(r.p + r.pos, (size_t)plen)) { why = "payload hash"; goto miss; }
        Rd pr = { r.p + r.pos, (size_t)plen, 0, 0 };
        ast = read_node(&pr, 0);
        if (!ast || pr.err || pr.pos != pr.len) {
            if (ast) ast_free(ast);
            ast = NULL;
            why = "payload decode";
            goto miss;
        }
    }
    free(file);
    cache_debug("hit", path, NULL);
    return ast;

miss:
    free(file);
    cache_debug("miss", path, why);
    return NULL;
}

/* ─── save ─────────────────────────────────────────────────────────────────── */

int bxcache_save(const char *identity, const char *source, size_t source_len,
                 const ASTNode *ast) {
    if (!identity || !source || !ast || !bxcache_enabled()) return 0;
    char path[1200];
    if (!bxcache_path_for(identity, path, sizeof(path))) return 0;

    Buf payload = { 0 };
    write_node(&payload, ast, 0);
    /* Leave room for the file header so the saved file always fits the
       loader's BXCACHE_MAX_FILE limit (otherwise it would miss forever). */
    if (payload.err || payload.len > BXCACHE_MAX_FILE - 1024u) {
        free(payload.data);
        cache_debug("skip", path, "serialize failed");
        return 0;
    }

    char sig[160], dir[768];
    build_signature(sig, sizeof(sig));
    if (!cache_dir(dir, sizeof(dir))) { free(payload.data); return 0; }
#ifndef _WIN32
    if (!ensure_dir(dir)) {
        free(payload.data);
        cache_debug("skip", path, "cannot create cache dir");
        return 0;
    }
#else
    free(payload.data);
    return 0;
#endif

    Buf file = { 0 };
    buf_bytes(&file, "BXBX", 4);
    buf_u32(&file, BXCACHE_FORMAT_VERSION);
    buf_u32(&file, (uint32_t)strlen(sig));
    buf_bytes(&file, sig, strlen(sig));
    buf_u64(&file, (uint64_t)source_len);
    buf_u64(&file, fnv1a64(source, source_len));
    buf_u64(&file, (uint64_t)payload.len);
    buf_u64(&file, fnv1a64(payload.data, payload.len));
    buf_bytes(&file, payload.data, payload.len);
    free(payload.data);
    if (file.err) {
        free(file.data);
        cache_debug("skip", path, "out of memory");
        return 0;
    }

#ifndef _WIN32
    char tmp[1300];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) {
        free(file.data);
        cache_debug("skip", path, "path too long");
        return 0;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(file.data); cache_debug("skip", path, "cannot write"); return 0; }
    size_t wrote = fwrite(file.data, 1, file.len, f);
    int close_rc = fclose(f);
    free(file.data);
    if (wrote != file.len || close_rc != 0) {
        remove(tmp);
        cache_debug("skip", path, "write failed");
        return 0;
    }
    if (rename(tmp, path) != 0) {
        remove(tmp);
        cache_debug("skip", path, "rename failed");
        return 0;
    }
    cache_debug("saved", path, NULL);
    return 1;
#else
    free(file.data);
    return 0;
#endif
}
