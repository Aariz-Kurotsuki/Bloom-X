/*
 * bloomx/vm.c — Stage 4
 * Compiler (AST → bytecode) + Stack-based VM executor.
 *
 * Pipeline:
 *   ASTNode* → compile_node() → Chunk (bytecode)
 *   Chunk    → vm_run()       → BloomValue (result)
 *
 * Variable storage reuses the existing Env chain from eval.c.
 * The value stack is for expression intermediates only.
 */

#include "vm.h"
#include "error.h"
#include "limit.h"
#include "tls_cleanup.h"
#include "lexer.h"
#include "help.h"
#include "json.h"
#include "net.h"
#include "proc.h"
#include "json_backend.h"
#include "jit/jit_runner.h"
#include "jit/jit_loop_runner.h"
#include "jit/jit_func_runner.h"
#include "jit/jit_diag.h"
#include "jit/jit_config.h"
#include "bxcache.h"
#include "sjit/sjit.h"
#include "ffi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <sys/resource.h>
#include <time.h>
#include <ctype.h>

/* ── io.append_file open-handle cache ──────────────────────────────────────── */
/* Append loops call io.append_file() once per piece; re-opening the file on
   every call costs an open + close each time (20k appends: ~150 ms).  One
   cached append handle keeps pieces in stdio's buffer.  It is flushed/closed
   when the same path is touched by read_file / write_file / delete_file (so
   ordering between io.* calls is unchanged) and at process exit. */
static FILE *g_af_fp = NULL;
static char *g_af_path = NULL;

static void io_append_close(void) {
    if (g_af_fp) { fclose(g_af_fp); g_af_fp = NULL; }
    free(g_af_path); g_af_path = NULL;
}

static void io_append_sync(const char *path) {
    if (g_af_fp && g_af_path && path && strcmp(g_af_path, path) == 0)
        io_append_close();
}

#if BLOOMX_SLOT_STATS
/* Diagnostic only (built with -DBLOOMX_SLOT_STATS=1): counts executed
   variable accesses per path and prints a summary to stderr at exit. */
static BX_TLS unsigned long g_slot_get_hit, g_slot_get_fallback, g_slot_set_hit, g_slot_set_fallback;
static BX_TLS unsigned long g_name_get, g_name_set;
static void slot_stats_dump(void) {
    unsigned long hits = g_slot_get_hit + g_slot_set_hit;
    unsigned long miss = g_slot_get_fallback + g_slot_set_fallback;
    unsigned long name = g_name_get + g_name_set;
    unsigned long total = hits + miss + name;
    fprintf(stderr,
            "slot-stats: total=%lu fast_slot=%lu (get_hit=%lu set_hit=%lu) "
            "slot_fallback=%lu (get=%lu set=%lu) name_path=%lu (get=%lu set=%lu)\n",
            total, hits, g_slot_get_hit, g_slot_set_hit,
            miss, g_slot_get_fallback, g_slot_set_fallback,
            name, g_name_get, g_name_set);
}
__attribute__((constructor)) static void slot_stats_init(void) { atexit(slot_stats_dump); }
#endif

#ifdef _WIN32
#include <windows.h>
#endif

/* For sys builtins */
#ifdef __linux__
#include <sys/sysinfo.h>
#include <time.h>
#endif
#if !defined(_WIN32)
#include <unistd.h>
#include <fcntl.h>
/* realpath is XSI; not declared under -std=c99 with only _POSIX_C_SOURCE. */
extern char *realpath(const char *restrict path, char *restrict resolved_path);
#endif

/* stdlib path override (from BLOOMX_STDLIB env var); set by main.c. */
BX_TLS char *g_bloomx_stdlib_path = NULL;

static BX_TLS char *g_script_dir = NULL;

/* Current nesting depth of eval(str); bounded by BX_MAX_PARSE_DEPTH. */
static BX_TLS int g_eval_depth = 0;

/* ── Native stack headroom guard for nested eval(str) ──
   Each eval level recurses through vm_run() + parser + compiler C frames
   (vm_run alone is ~27 KB at -O3 and ~29 KB at -O0; the parser/compiler add
   roughly 10-17 KB).  The 256-level cap fits in a default 8 MB stack for the
   release build, but not for debug/ASan builds or a smaller stack limit,
   where the process would SIGSEGV before the cap could fire.  Before each
   eval recursion OP_EVAL compares the address of a local (stack pointer)
   against the outermost vm_run() anchor and RLIMIT_STACK, and raises the
   same catchable E200 error when less than BX_EVAL_STACK_MARGIN bytes
   remain.  A plain pass/fail test — one subtraction and a compare — not an
   analysis pass.  When RLIMIT_STACK is unlimited the check is skipped and
   only the depth cap applies. */
#define BX_EVAL_STACK_MARGIN ((size_t)512 * 1024)

static BX_TLS char  *g_eval_stack_base  = NULL;
static BX_TLS size_t g_eval_stack_limit = 0;   /* RLIMIT_STACK bytes; 0 = no limit */
static BX_TLS int    g_eval_stack_queried = 0;

static void eval_stack_query_limit(void) {
    g_eval_stack_queried = 1;
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 &&
        rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0)
        g_eval_stack_limit = (size_t)rl.rlim_cur;
}

/* True when less than BX_EVAL_STACK_MARGIN bytes of native stack remain
   below the outermost vm_run() anchor. */
static int eval_stack_nearly_full(char *here) {
    if (!g_eval_stack_base) return 0;
    if (!g_eval_stack_queried) eval_stack_query_limit();
    if (g_eval_stack_limit == 0) return 0;
    if (here >= g_eval_stack_base) return 0;   /* not growing downward here */
    size_t used = (size_t)(g_eval_stack_base - here);
    return used + BX_EVAL_STACK_MARGIN >= g_eval_stack_limit;
}

/* json.parse() permissive-mode warnings (duplicate keys) go to stderr. */
static void json_warn_cb(const char *msg) {
    fprintf(stderr, "warning: %s\n", msg);
}

static void append_path(char *buf, size_t size, const char *path) {
    size_t cur = strlen(buf);
    if (cur > 0) {
        strncat(buf, ", ", size - cur - 1);
        cur += 2;
    }
    strncat(buf, path, size - cur - 1);
}

/* ── UTF-8 helpers ───────────────────────────────────────────────────────────
   BloomX strings are UTF-8 byte sequences; character positions count Unicode
   code points. Invalid bytes decode leniently as one character each. */

/* Byte length of the UTF-8 sequence starting at p (1..4). Invalid lead or
   continuation bytes count as 1 (lenient). p must point into a NUL-terminated
   string. */
static size_t bx_utf8_seq_len(const unsigned char *p) {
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

/* Return a malloc'd copy of character idx (negative counts from the end),
   or NULL when the index is out of range.  `s` must be a refcounted string
   (a BloomValue.s buffer): the code-point count comes from the cached
   BxStrHdr.chars via bx_str_chars(), so idx and the length are O(1).  When
   every code point is one byte (byte length == character count, i.e. ASCII
   or lenient invalid bytes) the character is addressed by its byte offset
   directly; otherwise we walk from the start. */
static char *bx_utf8_char_at(const char *s, long long idx, long long *char_count) {
    const BxStrHdr *h = ((const BxStrHdr *)s) - 1;
    size_t n = (size_t)bx_str_chars(s);
    if (char_count) *char_count = (long long)n;
    long long i = idx < 0 ? idx + (long long)n : idx;
    if (i < 0 || i >= (long long)n) return NULL;
    const unsigned char *p = (const unsigned char *)s;
    if ((size_t)h->len == n) {
        p += i;
    } else {
        for (long long c = 0; c < i; c++) p += bx_utf8_seq_len(p);
    }
    size_t len = bx_utf8_seq_len(p);
    char *buf = (char *)bx_malloc(len + 1);
    memcpy(buf, p, len);
    buf[len] = '\0';
    return buf;
}

#if !defined(_WIN32)
/* Directory containing the running bloomx binary ("" if unknown). Cached.
   Used to find a stdlib/ folder shipped next to the executable. */
static const char *bx_exe_dir(void) {
    /* Per-thread cache (bx_tls.h): the value is the same on every thread, but
       a shared lazy init is a data race under TSan (P2 phase A). */
    static BX_TLS char dir[1024];
    static BX_TLS int ready = 0;
    if (!ready) {
        ready = 1;
        ssize_t n = readlink("/proc/self/exe", dir, sizeof(dir) - 1);
        if (n > 0) {
            dir[n] = '\0';
            char *slash = strrchr(dir, '/');
            if (slash) *slash = '\0';
            else dir[0] = '\0';
        } else {
            dir[0] = '\0';
        }
    }
    return dir;
}
#endif

/* Resolve import path with fallback chain */
static FILE *resolve_import_path(const char *path, char **out_resolved_path, char *error_buf, size_t error_buf_size) {
    FILE *f = NULL;
    char resolved[512];
    error_buf[0] = '\0';

    /* 1. Absolute path */
    if (path[0] == '/') {
        f = fopen(path, "r");
        if (f) {
            *out_resolved_path = bx_strdup(path);
            return f;
        }
        append_path(error_buf, error_buf_size, path);
        return NULL;
    }

    /* 2. Short name (no slash, no .bx) → stdlib */
    if (!strchr(path, '/') && !strstr(path, ".bx")) {
        /* Try BLOOMX_STDLIB */
        if (g_bloomx_stdlib_path) {
            snprintf(resolved, sizeof(resolved), "%s/%s.bx", g_bloomx_stdlib_path, path);
            f = fopen(resolved, "r");
            if (f) {
                *out_resolved_path = bx_strdup(resolved);
                return f;
            }
            append_path(error_buf, error_buf_size, resolved);
        }
#if !defined(_WIN32)
        /* Try <dir of bloomx binary>/stdlib/ (portable/standalone packages) */
        {
            const char *exedir = bx_exe_dir();
            if (exedir[0]) {
                snprintf(resolved, sizeof(resolved), "%s/stdlib/%s.bx", exedir, path);
                f = fopen(resolved, "r");
                if (f) {
                    *out_resolved_path = bx_strdup(resolved);
                    return f;
                }
                append_path(error_buf, error_buf_size, resolved);
            }
        }
#endif
        /* Try /usr/local/lib/bloomx/stdlib/ */
        snprintf(resolved, sizeof(resolved), "/usr/local/lib/bloomx/stdlib/%s.bx", path);
        f = fopen(resolved, "r");
        if (f) {
            *out_resolved_path = bx_strdup(resolved);
            return f;
        }
        append_path(error_buf, error_buf_size, resolved);
        return NULL;
    }

    /* 3. Relative → resolve from calling script's directory */
    if (g_script_dir) {
        snprintf(resolved, sizeof(resolved), "%s/%s", g_script_dir, path);
        f = fopen(resolved, "r");
        if (f) {
            *out_resolved_path = bx_strdup(resolved);
            return f;
        }
        append_path(error_buf, error_buf_size, resolved);
    }

    /* New Fallback 1: BLOOMX_STDLIB env var + /path.bx (if not already .bx) */
    if (g_bloomx_stdlib_path) {
        const char *suffix = (strlen(path) >= 3) ? (path + strlen(path) - 3) : NULL;
        if (suffix && strcmp(suffix, ".bx") == 0) { // path already ends with .bx
            snprintf(resolved, sizeof(resolved), "%s/%s", g_bloomx_stdlib_path, path);
        } else {
            snprintf(resolved, sizeof(resolved), "%s/%s.bx", g_bloomx_stdlib_path, path);
        }
        f = fopen(resolved, "r");
        if (f) {
            *out_resolved_path = bx_strdup(resolved);
            return f;
        }
        append_path(error_buf, error_buf_size, resolved);
    }

    /* Fallback 2: <dir of bloomx binary>/stdlib/ and /usr/local/lib/bloomx/stdlib/
       — use bare name only */
    {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        const char *suffix = (strlen(base) >= 3) ? (base + strlen(base) - 3) : NULL;
        int has_bx = (suffix && strcmp(suffix, ".bx") == 0);
#if !defined(_WIN32)
        {
            const char *exedir = bx_exe_dir();
            if (exedir[0]) {
                snprintf(resolved, sizeof(resolved), "%s/stdlib/%s%s",
                         exedir, base, has_bx ? "" : ".bx");
                f = fopen(resolved, "r");
                if (f) {
                    *out_resolved_path = bx_strdup(resolved);
                    return f;
                }
                append_path(error_buf, error_buf_size, resolved);
            }
        }
#endif
        snprintf(resolved, sizeof(resolved), "/usr/local/lib/bloomx/stdlib/%s%s",
                 base, has_bx ? "" : ".bx");
        f = fopen(resolved, "r");
        if (f) {
            *out_resolved_path = bx_strdup(resolved);
            return f;
        }
        append_path(error_buf, error_buf_size, resolved);
    }

    /* 4. Fallback: CWD + "/" + path */
    f = fopen(path, "r");
    if (f) {
        *out_resolved_path = bx_strdup(path);
        return f;
    }
    append_path(error_buf, error_buf_size, path);

    return NULL;
}

/* FNV-1a 32-bit hash (Opt 5: used by chunk_add_name). */
static uint32_t fnv1a_hash_u32(const char *s) {
    uint32_t h = 2166136261u;
    while (s && *s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

/* ════════════════════════════════════════════════════════════════════════════
 * CHUNK — bytecode container
 * ═══════════════════════════════════════════════════════════════════════════*/

void chunk_init(Chunk *c) {
    memset(c, 0, sizeof(Chunk));
    c->sjit_func_site = -1;
}

static void chunk_destroy(Chunk *c) {
    if (!c) return;
    bx_free(c->code);
    bx_free(c->lines);
    bx_free(c->cols);
    for (int i = 0; i < c->const_count; i++)
        value_drop(&c->consts[i]);
    bx_free(c->consts);
    bx_free(c->const_hash);
    /* Chunk names are interned (bx_intern): never freed here. */
    bx_free(c->names);
    bx_free(c->name_hashes);
    bx_free(c->name_hash);
    for (int i = 0; i < c->runner_count; i++)
        jit_runner_free((JitRunner *)c->runners[i]);
    bx_free(c->runners);
    for (int i = 0; i < c->loop_runner_count; i++)
        jit_loop_runner_free((JitLoopRunner *)c->loop_runners[i]);
    bx_free(c->loop_runners);
    /* Item 9c (M1): leaf function-body JIT runner (lazily attached). */
    if (c->func_runner) jit_func_runner_free((JitFuncRunner *)c->func_runner);
    c->func_runner = NULL;
    /* SJIT sites (each frees its specializations' W^X code buffers). */
    for (int i = 0; i < c->sjit_site_count; i++)
        sjit_site_free(c->sjit_sites ? c->sjit_sites[i] : NULL);
    bx_free(c->sjit_sites);
    /* Item 9b: the function-definition AST copy travels with the function's
       chunk, so it is freed here (ast_free) once no closure retains it. */
    if (c->func_ast) ast_free((ASTNode *)c->func_ast);
    /* Function display metadata is owned by the chunk and shared by all
       clones of the function value (see VAL_FUNC in value_clone/value_drop). */
    bx_free(c->func_name);
    bx_free(c->func_doc);
    for (int i = 0; i < c->func_pcount; i++) bx_free(c->func_param_names[i]);
    bx_free(c->func_param_names);
    memset(c, 0, sizeof(Chunk));
}

void chunk_free(Chunk *c) {
    chunk_destroy(c);
}

void chunk_retain(Chunk *c) {
    if (c) c->refcount++;
}

void chunk_release(Chunk *c) {
    if (!c || c->refcount <= 0) return;
    c->refcount--;
    if (c->refcount == 0) {
        chunk_destroy(c);
        bx_free(c);
    }
}

void chunk_emit_col(Chunk *c, uint8_t byte, int line, int col) {
    if (c->count >= c->capacity) {
        int new_cap = c->capacity ? c->capacity * 2 : 64;
        uint8_t *new_code  = (uint8_t *)bx_realloc(c->code,  (size_t)new_cap);
        int *new_lines     = (int *)    bx_realloc(c->lines, (size_t)new_cap * sizeof(int));
        int *new_cols      = (int *)    bx_realloc(c->cols,  (size_t)new_cap * sizeof(int));
        c->code = new_code;
        c->lines = new_lines;
        c->cols = new_cols;
        c->capacity = new_cap;
    }
    c->code[c->count]  = byte;
    c->lines[c->count] = line;
    c->cols[c->count]  = col;
    c->count++;
}

void chunk_emit(Chunk *c, uint8_t byte, int line) {
    chunk_emit_col(c, byte, line, 0);
}

/* Two immutable literal constants are the same pool entry when their type
   and value match.  Composite values (list/map) are never deduped — the pool
   only ever holds literals, but declining anything else keeps the pool safe
   if that ever changes.  Floats compare by bit pattern so 0.0 / -0.0 and
   distinct NaNs stay distinct (no observable change either way, but it keeps
   the pool a pure identity map).  Strings compare by value (pointer equality
   first: interned literals share one pointer). */
static int const_same(BloomValue a, BloomValue b) {
    if (a.type != b.type) return 0;
    switch (a.type) {
        case VAL_INT:   return a.i == b.i;
        case VAL_BOOL:  return a.b == b.b;
        case VAL_NONE:  return 1;
        case VAL_FLOAT: {
            uint64_t ba, bb;
            memcpy(&ba, &a.f, sizeof ba);
            memcpy(&bb, &b.f, sizeof bb);
            return ba == bb;
        }
        case VAL_STR:
            if (a.s == b.s) return 1;
            if (!a.s || !b.s) return 0;
            return strcmp(a.s, b.s) == 0;
        case VAL_FUNC:
            /* Functions are identified by their code chunk and name; the
               compiler never re-creates an equal one, so this only merges an
               accidental re-add of the very same function value. */
            return a.func.chunk == b.func.chunk &&
                   a.func.closure_env == b.func.closure_env &&
                   a.func.name && b.func.name && strcmp(a.func.name, b.func.name) == 0;
        default:
            return 0;
    }
}

static int const_dedupable(BloomValue v) {
    return v.type == VAL_INT || v.type == VAL_FLOAT || v.type == VAL_BOOL ||
           v.type == VAL_NONE || v.type == VAL_STR || v.type == VAL_FUNC;
}

/* Hash consistent with const_same(): equal values always hash the same. */
static uint32_t const_hash_value(BloomValue v) {
    uint64_t h = 1469598103934665603ULL;
    switch (v.type) {
        case VAL_INT:   h ^= (uint64_t)v.i; break;
        case VAL_BOOL:  h ^= (uint64_t)(v.b ? 2u : 1u); break;
        case VAL_NONE:  h ^= 3u; break;
        case VAL_FLOAT: {
            uint64_t b = 0;
            memcpy(&b, &v.f, sizeof b);
            h ^= b;
            break;
        }
        case VAL_STR:
            if (v.s) {
                for (const unsigned char *p = (const unsigned char *)v.s; *p; p++) {
                    h ^= (uint64_t)*p;
                    h *= 1099511628211ULL;
                }
            } else {
                h ^= 0x5A5A5A5Au;
            }
            break;
        case VAL_FUNC:
            h ^= (uint64_t)(uintptr_t)v.func.chunk;
            h *= 1099511628211ULL;
            h ^= (uint64_t)(uintptr_t)v.func.closure_env;
            h *= 1099511628211ULL;
            if (v.func.name) {
                for (const unsigned char *p = (const unsigned char *)v.func.name; *p; p++) {
                    h ^= (uint64_t)*p;
                    h *= 1099511628211ULL;
                }
            }
            break;
        default: break;
    }
    h *= 1099511628211ULL;
    return (uint32_t)(h ^ (h >> 32));
}

static void const_hash_rebuild(Chunk *c, int new_cap) {
    int *nt = (int *)bx_malloc((size_t)new_cap * sizeof(int));
    for (int i = 0; i < new_cap; i++) nt[i] = -1;
    int mask = new_cap - 1;
    for (int i = 0; i < c->const_count; i++) {
        if (!const_dedupable(c->consts[i])) continue;
        int idx = (int)(const_hash_value(c->consts[i]) & (uint32_t)mask);
        while (nt[idx] != -1) idx = (idx + 1) & mask;
        nt[idx] = i + 1;
    }
    bx_free(c->const_hash);
    c->const_hash = nt;
    c->const_hash_cap = new_cap;
}

int chunk_add_const(Chunk *c, BloomValue v) {
    /* Dedupe: every literal occurrence used to append a fresh entry, so a
       function with >256 literal occurrences failed to compile even when it
       only used a handful of distinct values.  A hash index keyed by value
       makes the lookup O(1) (a linear scan here was quadratic on programs
       with many distinct literals).  The incoming value's ownership is
       dropped on a hit. */
    int dedupe = const_dedupable(v);
    if (dedupe) {
        if (c->const_hash_cap == 0) const_hash_rebuild(c, 16);
        else if ((c->const_count + 1) * 10 >= c->const_hash_cap * 7)
            const_hash_rebuild(c, c->const_hash_cap * 2);
        int mask = c->const_hash_cap - 1;
        int idx = (int)(const_hash_value(v) & (uint32_t)mask);
        while (c->const_hash[idx] != -1) {
            int existing = c->const_hash[idx] - 1;
            if (const_same(c->consts[existing], v)) {
                BloomValue tmp = v;
                value_drop(&tmp);
                return existing;
            }
            idx = (idx + 1) & mask;
        }
    }
    if (c->const_count >= c->const_cap) {
        int new_cap = c->const_cap ? c->const_cap * 2 : 16;
        BloomValue *new_consts = (BloomValue *)bx_realloc(c->consts, (size_t)new_cap * sizeof(BloomValue));
        c->consts = new_consts;
        c->const_cap = new_cap;
    }
    int new_idx = c->const_count++;
    c->consts[new_idx] = v;
    if (dedupe) {
        int mask = c->const_hash_cap - 1;
        int idx = (int)(const_hash_value(v) & (uint32_t)mask);
        while (c->const_hash[idx] != -1) idx = (idx + 1) & mask;
        c->const_hash[idx] = new_idx + 1;
    }
    return new_idx;
}

/* Attach a JIT runner to the chunk (owned by it).  The index is a u8
   operand, so at most 255 runners per chunk.  Returns -1 if full. */
int chunk_add_runner(Chunk *c, void *runner) {
    if (c->runner_count >= 255) return -1;
    if (c->runner_count >= c->runner_cap) {
        int new_cap = c->runner_cap ? c->runner_cap * 2 : 8;
        if (new_cap > 255) new_cap = 255;
        void **nr = (void **)bx_realloc(c->runners, (size_t)new_cap * sizeof(void *));
        if (!nr) return -1;
        c->runners = nr;
        c->runner_cap = new_cap;
    }
    c->runners[c->runner_count] = runner;
    return c->runner_count++;
}

/* Attach a whole-loop JIT runner to the chunk (owned by it).  Same u8 index
   limit as chunk_add_runner.  Returns -1 if full. */
int chunk_add_loop_runner(Chunk *c, void *runner) {
    if (c->loop_runner_count >= 255) return -1;
    if (c->loop_runner_count >= c->loop_runner_cap) {
        int new_cap = c->loop_runner_cap ? c->loop_runner_cap * 2 : 8;
        if (new_cap > 255) new_cap = 255;
        void **nr = (void **)bx_realloc(c->loop_runners, (size_t)new_cap * sizeof(void *));
        if (!nr) return -1;
        c->loop_runners = nr;
        c->loop_runner_cap = new_cap;
    }
    c->loop_runners[c->loop_runner_count] = runner;
    return c->loop_runner_count++;
}

/* Attach an SJIT site descriptor to the chunk (owned by it).  Indices are a
   u8 in markers; 255 is reserved for legacy Stage 0 markers. */
static int chunk_add_sjit_site(Chunk *c, void *site) {
    if (c->sjit_site_count >= 255) return -1;
    if (c->sjit_site_count >= c->sjit_site_cap) {
        int new_cap = c->sjit_site_cap ? c->sjit_site_cap * 2 : 4;
        if (new_cap > 255) new_cap = 255;
        void **ns = (void **)bx_realloc(c->sjit_sites, (size_t)new_cap * sizeof(void *));
        if (!ns) return -1;
        c->sjit_sites = ns;
        c->sjit_site_cap = new_cap;
    }
    c->sjit_sites[c->sjit_site_count] = site;
    return c->sjit_site_count++;
}

int chunk_add_name(Chunk *c, const char *name) {
    /* Opt 5: hashed name pool lookup (FNV-1a + linear probing). */
    if (c->name_hash_cap == 0) {
        c->name_hash_cap = 16;
        c->name_hash = (int *)bx_malloc((size_t)c->name_hash_cap * sizeof(int));
        for (int i = 0; i < c->name_hash_cap; i++) c->name_hash[i] = -1;
    } else if ((c->name_count + 1) * 10 >= c->name_hash_cap * 7) {
        /* Keep hash table under ~70% load factor. */
        int new_cap = c->name_hash_cap * 2;
        int *new_hash = (int *)bx_malloc((size_t)new_cap * sizeof(int));
        for (int i = 0; i < new_cap; i++) new_hash[i] = -1;

        int mask = new_cap - 1;
        for (int i = 0; i < c->name_count; i++) {
            uint32_t h = fnv1a_hash_u32(c->names[i]);
            int idx = (int)(h & (uint32_t)mask);
            while (new_hash[idx] != -1) idx = (idx + 1) & mask;
            new_hash[idx] = i + 1; /* store (name_idx + 1) */
        }
        bx_free(c->name_hash);
        c->name_hash = new_hash;
        c->name_hash_cap = new_cap;
    }

    int mask = c->name_hash_cap - 1;
    uint32_t h = fnv1a_hash_u32(name);
    int idx = (int)(h & (uint32_t)mask);

    while (1) {
        int slot = c->name_hash[idx];
        if (slot == -1) break;
        int existing = slot - 1;
        if (strcmp(c->names[existing], name) == 0) return existing;
        idx = (idx + 1) & mask;
    }

    if (c->name_count >= c->name_cap) {
        c->name_cap = c->name_cap ? c->name_cap * 2 : 16;
        c->names = (char **)bx_realloc(c->names, c->name_cap * sizeof(char *));
        c->name_hashes = (uint32_t *)bx_realloc(c->name_hashes,
                                                (size_t)c->name_cap * sizeof(uint32_t));
    }
    /* Intern the name: env keys compare by pointer on the hot slot paths. */
    c->names[c->name_count] = (char *)bx_intern(name);
    if (c->name_hashes) c->name_hashes[c->name_count] = h;

    int new_idx = c->name_count++;

    /* Insert into hash table. */
    idx = (int)(h & (uint32_t)mask);
    while (c->name_hash[idx] != -1) idx = (idx + 1) & mask;
    c->name_hash[idx] = new_idx + 1;

    return new_idx;
}

/* ════════════════════════════════════════════════════════════════════════════
 * MODULE CACHE — Stage 6
 * ═══════════════════════════════════════════════════════════════════════════*/

#define MODULE_FREE    0
#define MODULE_LOADING 1
#define MODULE_LOADED  2

typedef struct {
    char *path;   /* canonical path (heap-owned) */
    Env  *env;    /* module globals once loaded */
    int   state;  /* MODULE_FREE / LOADING / LOADED */
} ModuleCacheEntry;

/* Thread-local state (bx_tls.h): swapped with the instance by
   bx_vm_ctx_enter/leave, so each thread has its own copy and two threads on
   two instances never touch each other's module cache / dirs / args. */
static BX_TLS ModuleCacheEntry *g_modules = NULL;
static BX_TLS int              g_module_count = 0;
static BX_TLS int              g_module_cap = 0;
static BX_TLS char           **g_script_args = NULL;
static BX_TLS int              g_script_argc = 0;

int g_bx_jit_fastpath = 1;

/* Embedding experiment: `</>` / exit(code) raises an error instead of ending
   the process while an embedded call is active. */
BX_TLS int g_bx_exit_intercept = 0;

void vm_set_script_args(int argc, char **argv) {
    g_script_argc = argc;
    g_script_args = argv;
}

void vm_set_script_dir(const char *dir) {
    if (g_script_dir) bx_free(g_script_dir);
    g_script_dir = dir ? bx_strdup(dir) : NULL;
}

/* Two imported bindings count as the same value when scalars/lists/maps are
   equal (value_equals handles ints, floats, bools, none, str, deep lists and
   maps) or when two functions are the same code object (same chunk and AST
   body, which is what a second import of the same module yields). */
static int same_imported_value(BloomValue a, BloomValue b) {
    if (a.type != b.type) return 0;
    if (a.type == VAL_FUNC) {
        if (ffi_is_foreign(&a) || ffi_is_foreign(&b))
            return ffi_foreign_ptr(&a) == ffi_foreign_ptr(&b) &&
                   a.func.chunk == b.func.chunk;
        if (bx_hostfn_is(&a) || bx_hostfn_is(&b))
            return a.func.meta.foreign == b.func.meta.foreign;
        return a.func.chunk == b.func.chunk && a.func.body == b.func.body;
    }
    return value_equals(a, b);
}

static BloomValue *env_get_ptr_local_only(Env *env, const char *key);
static BX_TLS int g_preload_in_progress = 0;
static BX_TLS int g_list_helpers_missing = 0;   /* stdlib/list.bx cannot be resolved */
static int is_preloaded_list_name(const char *name);
static void preload_list_into(Env *env, VM *vm);
static BloomValue vm_get_var(Env *env, const char *name, int line, VM *vm);

/* Enter / leave an instance context (see BxVmCtx in vm.h).  Pure pointer/int
   moves, no allocation:
     bx_vm_ctx_enter(inst, outer): outer <- globals; globals <- inst; inst zeroed
     bx_vm_ctx_leave(inst, outer): inst  <- globals; globals <- outer; outer zeroed
   Enter + leave are the hot path of every embedding call, so each one moves
   every field exactly once (a generic swap would move each field twice). */
BX_TLS BxVmCtx *g_bx_cur_ctx = NULL;
/* P1: stop byte of the entered instance's time limit (NULL = unlimited/CLI).
   JIT compilers emit checkpoints only when this is non-NULL at compile time;
   the interpreter tests it at OP_LOOP / OP_CALL. */
BX_TLS volatile unsigned char *g_bx_limit_flag = NULL;
/* D2: default proc.run timeout of the entered instance in ms (0 = none; the
   CLI and unlimited hosts that do not configure one).  Swapped by enter/leave
   exactly like g_bx_limit_flag. */
BX_TLS uint64_t g_bx_proc_timeout_ms = 0;
/* D1: capability mask of the entered embedded instance (NULL = no gate: the
   CLI, host-side setup, bridge/LSP compiles).  Swapped by enter/leave like
   g_bx_limit_flag; the pointee is an instance field that cannot change while
   the instance is running (bloomx_set_capabilities is refused then). */
BX_TLS const unsigned *g_bx_caps = NULL;

/* D2: the entered instance's time budget is used up: the watchdog set the
   stop byte, or the deadline itself has passed (covers the instant before
   the watchdog thread gets to run; the deadline is read-only while armed). */
static int limit_expired(void) {
    if (!g_bx_limit_flag) return 0;
    if (__atomic_load_n(g_bx_limit_flag, __ATOMIC_ACQUIRE)) return 1;
    const BxLimitBlock *b = (const BxLimitBlock *)(uintptr_t)g_bx_limit_flag;
    return b->deadline_ns != 0 && bx_limit_mono_ns() >= b->deadline_ns;
}

/* D2: raise the uncatchable time-limit error (E901) if the budget has run
   out.  Called after every operation that can block (sys.sleep, proc.run,
   OP_READ, io.* file ops, net.* calls, host functions, FFI calls): without
   it a call whose script finishes right after the blocking operation came
   back BX_OK even though the budget was already gone.  When no time limit is
   active this is one pointer test (the CLI pays nothing). */
static void limit_check(VM *vm, int line, int col) {
    if (limit_expired()) bx_limit_exceeded(vm, line, col);
}

/* D1: capability gate.  g_bx_caps is NULL whenever no embedded instance is
   entered (CLI, bridge/LSP compiles, host-side setup) -> every capability is
   allowed, exactly as before.  When an instance is entered, its mask decides:
   a missing bit turns the operation into an ordinary catchable runtime error
   (E300) and the instance stays usable.  This is a policy gate inside the VM,
   not an OS sandbox. */
static int cap_denied(unsigned cap) {
    return g_bx_caps != NULL && (*g_bx_caps & cap) == 0;
}

static const char *cap_name(unsigned cap) {
    switch (cap) {
        case BX_CAP_IO:     return "BX_CAP_IO";
        case BX_CAP_PROC:   return "BX_CAP_PROC";
        case BX_CAP_NET:    return "BX_CAP_NET";
        case BX_CAP_FFI:    return "BX_CAP_FFI";
        case BX_CAP_IMPORT: return "BX_CAP_IMPORT";
        default:            return "BX_CAP_UNKNOWN";
    }
}

/* what: the builtin name shown in the message, e.g. "io.read_file". */
static void cap_require(VM *vm, unsigned cap, int line, int col, const char *what) {
    if (cap_denied(cap))
        error_runtime(vm, line, col, "capability denied: %s (%s)", what, cap_name(cap));
}

/* D1: foreign-block policy for each compile entry point:
   1 = allowed, 2 = denied by the entered instance's mask, 0 = rejected as
   before for eval() / the REPL in the CLI. */
static int caps_foreign_module(void) {
    if (!g_bx_caps) return 1;                       /* CLI: scripts keep foreign */
    return (*g_bx_caps & BX_CAP_FFI) ? 1 : 2;
}
static int caps_foreign_seeded(void) {
    if (!g_bx_caps) return 0;                       /* CLI eval()/REPL: rejected */
    return (*g_bx_caps & BX_CAP_FFI) ? 1 : 2;
}
static int caps_foreign_script(void) {
    if (!g_bx_caps) return 1;
    return (*g_bx_caps & BX_CAP_FFI) ? 1 : 2;
}

void bx_vm_ctx_enter(BxVmCtx *inst, BxVmCtx *outer) {
    outer->stdlib_path          = g_bloomx_stdlib_path;          g_bloomx_stdlib_path          = inst->stdlib_path;          inst->stdlib_path = NULL;
    outer->script_dir           = g_script_dir;                  g_script_dir                  = inst->script_dir;           inst->script_dir = NULL;
    outer->script_args          = g_script_args;                 g_script_args                 = inst->script_args;          inst->script_args = NULL;
    outer->script_argc          = g_script_argc;                 g_script_argc                 = inst->script_argc;          inst->script_argc = 0;
    outer->modules              = (void *)g_modules;             g_modules                     = (ModuleCacheEntry *)inst->modules; inst->modules = NULL;
    outer->module_count         = g_module_count;                g_module_count                = inst->module_count;         inst->module_count = 0;
    outer->module_cap           = g_module_cap;                  g_module_cap                  = inst->module_cap;           inst->module_cap = 0;
    outer->preload_in_progress  = g_preload_in_progress;         g_preload_in_progress         = inst->preload_in_progress;  inst->preload_in_progress = 0;
    outer->list_helpers_missing = g_list_helpers_missing;        g_list_helpers_missing        = inst->list_helpers_missing; inst->list_helpers_missing = 0;
    outer->limit_flag           = g_bx_limit_flag;               g_bx_limit_flag               = inst->limit_flag;           inst->limit_flag = NULL;
    outer->proc_timeout_ms      = g_bx_proc_timeout_ms;          g_bx_proc_timeout_ms          = inst->proc_timeout_ms;      inst->proc_timeout_ms = 0;
    outer->caps                 = g_bx_caps;                     g_bx_caps                     = inst->caps;                 inst->caps = NULL;
    outer->ffi_handles          = (void *)bx_ffi_handles;       bx_ffi_handles                = (BxFfiHandleSlot *)inst->ffi_handles; inst->ffi_handles = NULL;
    outer->ffi_handle_cap       = bx_ffi_handle_cap;            bx_ffi_handle_cap             = inst->ffi_handle_cap;       inst->ffi_handle_cap = 0;
    bx_ffi_handle_hint_reset();
    bx_lit_table_get(&outer->lits);   bx_lit_table_set(&inst->lits);
    bx_name_table_get(&outer->names); bx_name_table_set(&inst->names);
    outer->prev_ctx             = (void *)g_bx_cur_ctx;
    g_bx_cur_ctx = inst;
}

void bx_vm_ctx_leave(BxVmCtx *inst, BxVmCtx *outer) {
    inst->stdlib_path          = g_bloomx_stdlib_path;          g_bloomx_stdlib_path          = outer->stdlib_path;          outer->stdlib_path = NULL;
    inst->script_dir           = g_script_dir;                  g_script_dir                  = outer->script_dir;           outer->script_dir = NULL;
    inst->script_args          = g_script_args;                 g_script_args                 = outer->script_args;          outer->script_args = NULL;
    inst->script_argc          = g_script_argc;                 g_script_argc                 = outer->script_argc;          outer->script_argc = 0;
    inst->modules              = (void *)g_modules;             g_modules                     = (ModuleCacheEntry *)outer->modules; outer->modules = NULL;
    inst->module_count         = g_module_count;                g_module_count                = outer->module_count;         outer->module_count = 0;
    inst->module_cap           = g_module_cap;                  g_module_cap                  = outer->module_cap;           outer->module_cap = 0;
    inst->preload_in_progress  = g_preload_in_progress;         g_preload_in_progress         = outer->preload_in_progress;  outer->preload_in_progress = 0;
    inst->list_helpers_missing = g_list_helpers_missing;        g_list_helpers_missing        = outer->list_helpers_missing; outer->list_helpers_missing = 0;
    inst->limit_flag           = g_bx_limit_flag;               g_bx_limit_flag               = outer->limit_flag;           outer->limit_flag = NULL;
    inst->proc_timeout_ms      = g_bx_proc_timeout_ms;          g_bx_proc_timeout_ms          = outer->proc_timeout_ms;      outer->proc_timeout_ms = 0;
    inst->caps                 = g_bx_caps;                     g_bx_caps                     = outer->caps;                 outer->caps = NULL;
    inst->ffi_handles          = (void *)bx_ffi_handles;       bx_ffi_handles                = (BxFfiHandleSlot *)outer->ffi_handles; outer->ffi_handles = NULL;
    inst->ffi_handle_cap       = bx_ffi_handle_cap;            bx_ffi_handle_cap             = outer->ffi_handle_cap;      outer->ffi_handle_cap = 0;
    bx_ffi_handle_hint_reset();
    bx_lit_table_get(&inst->lits);    bx_lit_table_set(&outer->lits);
    bx_name_table_get(&inst->names);  bx_name_table_set(&outer->names);
    g_bx_cur_ctx = (BxVmCtx *)outer->prev_ctx;
    outer->prev_ctx = NULL;
}

/* Release everything the context owns: paths and the per-instance module
   cache (each loaded module env is freed, then the path strings and table). */
void bx_vm_ctx_free(BxVmCtx *c) {
    if (!c) return;
    bx_free(c->stdlib_path);
    bx_free(c->script_dir);
    ModuleCacheEntry *mods = (ModuleCacheEntry *)c->modules;
    for (int i = 0; i < c->module_count; i++) {
        if (mods[i].state == MODULE_LOADED && mods[i].env)
            env_force_free(mods[i].env);
        bx_free(mods[i].path);
    }
    bx_free(mods);
    if (c->net_socks) {
        bx_net_table_free(c->net_socks);
        c->net_socks = NULL;
    }
    /* Per-instance FFI callback registry: releases retained callback
       functions and wrapper chunks under the account active right now.
       bloomx_destroy normally releases it BEFORE env_force_free(in->env)
       (the retained values reference the root env); this is the fallback for
       a context freed without that path. */
    if (c->ffi_cb) {
        bx_ffi_cb_registry_free(c->ffi_cb);
        c->ffi_cb = NULL;
    }
    /* Per-instance FFI handle table (plain host memory, like the thread's
       own table freed by bx_ffi_thread_cleanup). */
    if (c->ffi_handles) {
        BxFfiHandleSlot *hs = (BxFfiHandleSlot *)c->ffi_handles;
        for (uint32_t i = 1; i < c->ffi_handle_cap; i++)
            free(hs[i].destroyed_by);
        free(hs);
        c->ffi_handles = NULL;
        c->ffi_handle_cap = 0;
    }
    /* D6: the instance's interned names and string literals.  Everything that
       references them (root env, module envs, chunks, FFI blocks) has been
       released above, so the strings can be freed here.  An unowned table
       (should one ever be installed in a context) keeps its strings. */
    bx_lit_table_free(&c->lits);
    bx_name_table_free(&c->names);
    memset(c, 0, sizeof(*c));
}


/* D1: defined below; an imported file is compiled through it so its
   allow_foreign mode follows the entered instance's BX_CAP_FFI bit. */
static int compile_ast_impl(ASTNode *ast, Chunk *out, Env *seed_env,
                            int allow_foreign);

/* Merge all bindings from src into dst (deep-clone each value).  A plain
   `resonate` must not silently replace a name the importer already binds to a
   different value or a different function: that raises a catchable runtime
   error naming the conflicting binding (re-importing the same module keeps
   identical function code objects, so it stays a no-op). */
/* Out of line so LTO does not add its frame to vm_run: every byte here is
   paid once per nested eval() level. */
__attribute__((noinline))
static void env_merge(Env *src, Env *dst, VM *vm, int line, int col) {
    /* Check every conflicting binding before writing anything, so a caught
       conflict leaves the importer's environment exactly as it was. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < src->capacity; i++) {
            if (src->states[i] != 1 /* LIVE */ || !src->keys[i] ||
                src->keys[i][0] == '\x01')  /* skip compiler temporaries */
                continue;
            if (pass == 0) {
                BloomValue *prev = env_get_ptr_local_only(dst, src->keys[i]);
                if (prev && !same_imported_value(*prev, src->values[i])) {
                    error_runtime(vm, line, col,
                        "resonate conflict: '%s' is already defined with a different value; "
                        "import the module as a namespace (resonate \"<module>\" as <alias>) "
                        "or import only the names you need (resonate <name> from \"<module>.bx\")",
                        src->keys[i]);
                }
            } else {
                env_set_local(dst, src->keys[i], src->values[i]);
            }
        }
    }
    /* Recurse into parent (module-level only — stop at NULL to avoid leaking
       globals from the module's runtime scopes). */
}

static BloomValue *env_get_ptr_local_only(Env *env, const char *key) {
    /* Hashed lookup: the old linear scan over env->capacity made importing
       many modules (each merging its names into the growing root env)
       quadratic. */
    if (!env || !key) return NULL;
    return env_get_ptr_local(env, key);
}

/* Load a module through the shared cache. Canonicalizes the resolved path so
   the same file imported via different spellings executes once. A placeholder
   entry is installed before the module runs; re-entering it is a cycle error.
   On failure the placeholder is rolled back and the error rethrown. */
static Env *module_get_or_load(const char *path, int line, VM *vm) {
    char error_buf[1024];
    char *volatile resolved = NULL;
    FILE *mf = resolve_import_path(path, (char **)&resolved, error_buf, sizeof(error_buf));
    if (!mf) {
        char msg[2048];
        snprintf(msg, sizeof(msg), "import error: cannot find '%s'\n  tried: %s", path, error_buf);
        bx_free((void *)resolved);
        error_runtime(vm, line, 0, "%s", msg);
    }
    fclose(mf);

    /* Canonical path for cache identity and cycle detection. */
    char *volatile canon = NULL;
#ifndef _WIN32
    {
        char canon_buf[4096];
        const char *src = resolved ? (const char *)resolved : path;
        if (realpath(src, canon_buf)) canon = bx_strdup(canon_buf);
        else canon = bx_strdup(src);
    }
#else
    canon = bx_strdup(resolved ? (const char *)resolved : path);
#endif
    bx_free((void *)resolved); resolved = NULL;

    int reuse_slot = -1;
    for (int mi = 0; mi < g_module_count; mi++) {
        if (g_modules[mi].state == MODULE_FREE) {
            if (reuse_slot < 0) reuse_slot = mi;
            continue;
        }
        if (strcmp(g_modules[mi].path, canon) == 0) {
            if (g_modules[mi].state == MODULE_LOADING) {
                char msg[1024];
                snprintf(msg, sizeof(msg), "cyclic import detected: '%s'", path);
                bx_free((void *)canon);
                error_runtime(vm, line, 0, "%s", msg);
            }
            bx_free((void *)canon);
            return g_modules[mi].env;
        }
    }

    int slot;
    if (reuse_slot >= 0) {
        slot = reuse_slot;
    } else {
        if (g_module_count >= g_module_cap) {
            int new_cap = g_module_cap == 0 ? 8 : g_module_cap * 2;
            g_modules = (ModuleCacheEntry *)bx_realloc(
                g_modules, (size_t)new_cap * sizeof(ModuleCacheEntry));
            g_module_cap = new_cap;
        }
        slot = g_module_count++;
    }
    g_modules[slot].path  = canon;
    g_modules[slot].env   = NULL;
    g_modules[slot].state = MODULE_LOADING;

    FILE *volatile  mf2 = NULL;
    char *volatile  msrc = NULL;
    Lexer *volatile ml = NULL;
    Parser *volatile mp = NULL;
    ASTNode *volatile mast = NULL;
    int volatile parsed = 0;
    Chunk mchunk;
    chunk_init(&mchunk);
    Env *volatile menv = NULL;

    ErrorGuard mg;
    error_guard_push(&mg);
    if (setjmp(mg.jmp) != 0) {
        if (parsed) {
            if (mast) ast_free((ASTNode *)mast);
            if (mp) parser_free((Parser *)mp);
        } else if (mp) parser_free((Parser *)mp);
        if (ml) lexer_free((Lexer *)ml);
        if (mf2) fclose((FILE *)mf2);
        bx_free((void *)msrc);
        chunk_free(&mchunk);
        if (menv) env_release((Env *)menv);
        bx_free(g_modules[slot].path);
        g_modules[slot].path  = NULL;
        g_modules[slot].env   = NULL;
        g_modules[slot].state = MODULE_FREE;
        g_preload_in_progress = 0;
        jit_decline_set_suppress(0);
        error_guard_pop(&mg);
        error_rethrow();
    }

    mf2 = fopen((const char *)g_modules[slot].path, "r");
    if (!mf2) {
        char msg[1024];
        snprintf(msg, sizeof(msg), "import: cannot open '%s'", path);
        error_runtime(vm, line, 0, "%s", msg);
    }
    fseek((FILE *)mf2, 0, SEEK_END);
    long msz = ftell((FILE *)mf2);
    rewind((FILE *)mf2);
    msrc = (char *)bx_malloc((size_t)msz + 1);
    size_t mn = fread((void *)msrc, 1, (size_t)msz, (FILE *)mf2);
    msrc[mn] = '\0';
    fclose((FILE *)mf2); mf2 = NULL;

    ml = lexer_new((const char *)msrc);
    {
        size_t mlen = strlen((const char *)msrc);
        mast = bxcache_load(g_modules[slot].path, (const char *)msrc, mlen);
        if (mast) {
            parsed = 1;
        } else {
            mp = parser_new((Lexer *)ml);
            mast = parser_parse((Parser *)mp);
            parsed = 1;
            if (mp->had_error)
                error_runtime(vm, line, 0, "import: module '%s' has syntax errors", path);
            bxcache_save(g_modules[slot].path, (const char *)msrc, mlen,
                         (ASTNode *)mast);
        }
    }
    /* D1: an imported file may declare `foreign` only when the entered
       instance was granted BX_CAP_FFI (CLI: always, as before). */
    compile_ast_impl((ASTNode *)mast, &mchunk, NULL, caps_foreign_module());
    ast_free((ASTNode *)mast); mast = NULL;
    parser_free((Parser *)mp); mp = NULL;
    lexer_free((Lexer *)ml);   ml = NULL;
    bx_free((void *)msrc);        msrc = NULL;

    menv = env_new(NULL);
    BloomValue mresult = vm_run(&mchunk, (Env *)menv, NULL, 0);
    value_drop(&mresult);
    chunk_free(&mchunk);

    env_mark_root((Env *)menv);
    g_modules[slot].env   = (Env *)menv;
    g_modules[slot].state = MODULE_LOADED;
    error_guard_pop(&mg);
    return (Env *)menv;
}

/* Lazily load stdlib/list.bx's public helpers into `env` (the root env of the
   running script or module) the first time code actually reads one of the
   helper names.  Nothing is loaded at startup, so programs that never touch
   `sum`/`map`/`filter`/... pay no extra startup cost.  Bindings already
   present in `env` win (skip, never conflict); silent no-op when the stdlib
   file is not installed (a bare call then fails with the ordinary
   undefined-variable error).  The module cache loads and executes list.bx
   once for the whole process; every env that needs the helpers merges them
   from that cached module. */
static void preload_list_into(Env *env, VM *vm) {
    if (!env || g_preload_in_progress || g_list_helpers_missing) return;
    char ebuf[256];
    char *volatile resolved = NULL;
    FILE *f = resolve_import_path("list", (char **)&resolved, ebuf, sizeof(ebuf));
    if (!f) { bx_free((void *)resolved); g_list_helpers_missing = 1; return; }
    fclose(f);
    bx_free((void *)resolved);
    g_preload_in_progress = 1;
    jit_decline_set_suppress(1);
    {
        Env *lenv = module_get_or_load("list", 0, vm);
        if (lenv) {
            for (int i = 0; i < lenv->capacity; i++) {
                if (lenv->states[i] != 1 /* LIVE */ || !lenv->keys[i] ||
                    lenv->keys[i][0] == '\x01')
                    continue;
                /* Skip names the script/module already defines itself. */
                if (!env_get_ptr_local_only(env, lenv->keys[i]))
                    env_set_local(env, lenv->keys[i], lenv->values[i]);
            }
        }
    }
    jit_decline_set_suppress(0);
    g_preload_in_progress = 0;
}

static Env *env_root_of(Env *e) {
    if (!e) return NULL;
    while (e->parent) e = e->parent;
    return e;
}

/* Shared body of OP_GET_INDEX_VAR / OP_GET_INDEX_SLOT: index a list, string
   or map held in *obj (never dropped here), drop idx and push the result.
   Mirrors the original inline handler, including its error messages. */
static void vm_index_get(VM *vm, BloomValue *obj, BloomValue idx, int ln, int col,
                         const char *site) {
    if (obj->type == VAL_LIST) {
        if (idx.type != VAL_INT) {
            value_drop(&idx);
            error_runtime(vm, ln, col, "list index must be an integer");
        }
        long long i = idx.i;
        if (i < 0) i += obj->list.len;
        if (i < 0 || i >= obj->list.len) {
            value_drop(&idx);
            error_runtime(vm, ln, col, "list index out of range");
        }
        BloomValue item = value_clone_fast(obj->list.items[i]);
        value_drop(&idx);
        if (vm->stack_top >= vm->stack + STACK_MAX)
            error_runtime(vm, ln, col, "stack overflow: call or expression nesting too deep");
        *vm->stack_top++ = item;
    } else if (obj->type == VAL_STR) {
        if (idx.type != VAL_INT) {
            value_drop(&idx);
            error_runtime(vm, ln, col, "string index must be an integer");
        }
        /* Round 4, item E: bx_utf8_char_at / val_str can raise a memory-limit
           abort while idx and the character buffer are still held here. */
        char *volatile ch = NULL;
        ErrorGuard sg;
        error_guard_push(&sg);
        if (setjmp(sg.jmp) != 0) {
            error_guard_pop(&sg);
            if (ch) bx_free((void *)ch);
            value_drop(&idx);
            g_bx_abort_site = site;
            error_rethrow();
        }
        ch = bx_utf8_char_at(obj->s, idx.i, NULL);
        if (!ch) {
            error_guard_pop(&sg);
            value_drop(&idx);
            error_runtime(vm, ln, col, "string index out of range");
        }
        BloomValue cv = val_str((char *)ch);
        bx_free((void *)ch);
        ch = NULL;
        value_drop(&idx);
        error_guard_pop(&sg);
        if (vm->stack_top >= vm->stack + STACK_MAX)
            error_runtime(vm, ln, col, "stack overflow: call or expression nesting too deep");
        *vm->stack_top++ = cv;
    } else if (obj->type == VAL_MAP) {
        if (idx.type == VAL_STR) {
            BloomValue item = map_get(obj, idx.s);
            value_drop(&idx);
            if (vm->stack_top >= vm->stack + STACK_MAX)
                error_runtime(vm, ln, col, "stack overflow: call or expression nesting too deep");
            *vm->stack_top++ = item;
        } else if (idx.type == VAL_INT) {
            long long i = idx.i;
            if (i < 0) i += obj->map.len;
            if (i < 0 || i >= obj->map.len) {
                value_drop(&idx);
                error_runtime(vm, ln, col, "map index out of range (map keys are strings; an integer reads the key at that position)");
            }
            int slot = obj->map.order[i];
            BloomValue key;
            ErrorGuard kg;
            error_guard_push(&kg);
            if (setjmp(kg.jmp) != 0) {
                error_guard_pop(&kg);
                value_drop(&idx);
                g_bx_abort_site = site;
                error_rethrow();
            }
            key = val_str(obj->map.keys[slot]);
            error_guard_pop(&kg);
            value_drop(&idx);
            if (vm->stack_top >= vm->stack + STACK_MAX)
                error_runtime(vm, ln, col, "stack overflow: call or expression nesting too deep");
            *vm->stack_top++ = key;
        } else {
            value_drop(&idx);
            error_runtime(vm, ln, col, "map index must be string or integer");
        }
    } else {
        value_drop(&idx);
        error_runtime(vm, ln, col, "type is not subscriptable");
    }
}

/* Name lookup used by OP_GET and the OP_GET_SLOT fallback.  If `name` is one
   of the list helpers and is not bound anywhere in the current scope chain,
   trigger the one-time lazy load into the root env and look up again. */
static BloomValue vm_get_var(Env *env, const char *name, int line, VM *vm) {
    if (env && name && !g_preload_in_progress && is_preloaded_list_name(name)) {
        Env *cur = env;
        int found = 0;
        while (cur) {
            if (env_has_local(cur, name)) { found = 1; break; }
            cur = cur->parent;
        }
        if (!found) preload_list_into(env_root_of(env), vm);
    }
    return env_get(env, name, line, vm);
}

/* OP_GET fast path: one chain walk with the chunk's precomputed name hash.
   Only an unresolved name runs the stdlib preload check (the common case is
   a plain lookup that stops at the first env holding the binding). */
static BloomValue vm_get_var_h(Env *env, const char *name, uint32_t hash,
                               int line, VM *vm) {
    BloomValue *p = env_get_ptr_h(env, name, hash);
    if (p) return value_clone_fast(*p);
    return vm_get_var(env, name, line, vm);
}

/* ════════════════════════════════════════════════════════════════════════════
 * COMPILER — AST → bytecode
 * ═══════════════════════════════════════════════════════════════════════════*/

#define MAX_BREAK_JUMPS 256
/* compile_node_inner's stack frame is ~22 KB (23 KB under ASan), so a limit
   above ~350 overflows the default 8 MB stack before the guard fires (e.g. a
   flat 2000-term "1+1+..." chain segfaulted in release and ASan builds).
   256 matches BX_MAX_PARSE_DEPTH and keeps peak compiler recursion at
   ~5.6 MB. */
#define MAX_COMPILE_DEPTH 256

/* ── Declare-before-use symbol table ─────────────────────────────────────────
   A compile-time mirror of the runtime scope chain, kept in lockstep with
   PUSH_SCOPE/POP_SCOPE and with function boundaries.  Every name the compiler
   adds to a scope (letx, function name, parameter, loop induction variable,
   catch variable, resonate binding, internal loop counters) is recorded here
   at the point where its runtime OP_DEFINE is emitted, so the binding's
   creation ordinal in its scope matches what the runtime Env will assign.

   A reference resolves to the innermost scope that declares the name.  It is
   "provably resolvable" (fast-slot eligible) when:
     - the binding was declared by code compiled earlier in this unit
       (top to bottom), or is a parameter/induction variable already in scope;
     - no enclosing scope between the reference and the binding is "open"
       (a plain resonate in an open scope can add a dynamically shadowing
       binding at runtime);
     - the depth and ordinal both fit in the one-byte operands;
     - the compilation unit was not seeded from a pre-existing runtime env
       (eval, REPL) - seeded units always use the name path because what the
       runtime env holds beyond the seed cannot be known at compile time.
   Anything not meeting all of these uses OP_GET / OP_SET (name lookup), and
   at runtime the slot opcodes re-validate (depth, ordinal, key string) on
   every access and fall back to the name path if the live env does not
   match (e.g. after a plain `resonate` merged names into the scope, or when
   a catch variable was bound after a partially executed try block).

   A reference to a name that is not in the table anywhere is an undeclared
   variable: recorded as a compile error (every occurrence), and compilation
   aborts with E200 after the whole unit has been checked.  If any enclosing
   scope was marked "open" by a plain `resonate "path"` compiled earlier in
   the unit, unresolved names are allowed there because resonate merges
   arbitrary names into the scope at runtime (dynamic, checked at runtime by
   the name path as before). */
typedef struct {
    char *name;
    int   ordinal;     /* creation ordinal within its scope (0-based) */
} SymBinding;

typedef struct SymScope {
    struct SymScope *parent;
    SymBinding *items;
    int count;
    int cap;
    int is_open;       /* 1 = a plain resonate may add names at runtime */
    /* Name -> item index hash set (open addressing, stores idx + 1, 0 = empty)
       so declaration/lookup stay O(1) in a scope with many bindings. */
    int *hash;
    int hash_cap;      /* power-of-two */
} SymScope;

typedef struct {
    SymScope *scope;
    char     *msg;
    int       line;
} SymError;

typedef struct {
    SymScope *scope;
    SymError *errors;
    int error_count;
    int error_cap;
} SymState;

typedef struct {
    Chunk *chunk;
    int    loop_depth;   /* for generating unique internal variable names  */
    int    in_function;  /* 1 when compiling inside a bloom body           */
    int    scope_depth;  /* compile-time currently-open runtime scopes     */
    int    loop_scope_depth; /* scope depth at innermost loop body's outside */
    int    compile_depth; /* AST recursion guard                           */
    int    discard_stmt;  /* 1 while a block statement's value is discarded */
    int    stmt_depth;    /* compile_depth of that statement node          */
    int    stmt_omitted;  /* set when the statement's trailing NONE was skipped */

    /* break/continue backpatching for innermost loop */
    int    break_jumps[MAX_BREAK_JUMPS];
    int    break_count;
    int    continue_jumps[MAX_BREAK_JUMPS];
    int    continue_count;
    int    current_loop_start; /* bytecode offset of innermost loop header  */
    int    jit_suppress;       /* 1 while emitting fallback code for a JIT op */
    int    cur_col;            /* source column of the node being compiled     */

    /* Declare-before-use symbol table (see SymScope above). */
    SymScope *sym;             /* innermost compile-time scope              */
    SymScope *sym_fn_base;     /* bottom scope of the current function body */
    SymState *sym_state;       /* owns every SymScope and collected errors  */
    int       sym_slots;       /* 1 = slot opcodes may be emitted           */
    int       allow_foreign;   /* 1 = allowed, 0 = eval/REPL in the CLI,
                                  2 = denied by the instance's capability mask */
} Compiler;

/* ── Symbol table helpers ────────────────────────────────────────────────── */

static SymScope *sym_scope_new(Compiler *c, SymScope *parent) {
    SymScope *s = (SymScope *)bx_calloc(1, sizeof(SymScope));
    s->parent = parent;
    if (c->sym_state) s->parent = parent;
    return s;
}

static void sym_scope_free(SymScope *s) {
    if (!s) return;
    for (int i = 0; i < s->count; i++) bx_free(s->items[i].name);
    bx_free(s->items);
    bx_free(s->hash);
    bx_free(s);
}

static void sym_hash_rebuild(SymScope *s, int new_cap) {
    int *nt = (int *)bx_malloc((size_t)new_cap * sizeof(int));
    for (int i = 0; i < new_cap; i++) nt[i] = 0;
    int mask = new_cap - 1;
    for (int i = 0; i < s->count; i++) {
        int idx = (int)(fnv1a_hash_u32(s->items[i].name) & (uint32_t)mask);
        while (nt[idx]) idx = (idx + 1) & mask;
        nt[idx] = i + 1;
    }
    bx_free(s->hash);
    s->hash = nt;
    s->hash_cap = new_cap;
}

static SymBinding *sym_find_local(SymScope *s, const char *name) {
    if (!s || !name || s->hash_cap == 0) return NULL;
    int mask = s->hash_cap - 1;
    int idx = (int)(fnv1a_hash_u32(name) & (uint32_t)mask);
    while (s->hash[idx]) {
        int i = s->hash[idx] - 1;
        if (strcmp(s->items[i].name, name) == 0) return &s->items[i];
        idx = (idx + 1) & mask;
    }
    return NULL;
}

/* Declare into the current compile-time scope.  A repeated declaration in
   the same scope keeps its original ordinal (runtime OP_DEFINE updates the
   existing binding rather than creating a new one). */
static void sym_declare_in(SymScope *s, const char *name) {
    if (!s || !name) return;
    if (s->hash_cap == 0 || (s->count + 1) * 10 >= s->hash_cap * 7)
        sym_hash_rebuild(s, s->hash_cap ? s->hash_cap * 2 : 16);
    if (sym_find_local(s, name)) return;
    if (s->count >= s->cap) {
        int nc = s->cap == 0 ? 8 : s->cap * 2;
        s->items = (SymBinding *)bx_realloc(s->items, (size_t)nc * sizeof(SymBinding));
        s->cap = nc;
    }
    int idx = s->count;
    s->items[idx].name    = bx_strdup(name);
    s->items[idx].ordinal = idx;
    s->count = idx + 1;
    int mask = s->hash_cap - 1;
    int slot = (int)(fnv1a_hash_u32(name) & (uint32_t)mask);
    while (s->hash[slot]) slot = (slot + 1) & mask;
    s->hash[slot] = idx + 1;
}

static void sym_declare(Compiler *c, const char *name) {
    sym_declare_in(c->sym, name);
}

static void sym_sync(Compiler *c) {
    if (c->sym_state) c->sym_state->scope = c->sym;
}

/* Open a nested compile-time scope (pair with PUSH_SCOPE / POP_SCOPE rows). */
static void sym_push(Compiler *c) {
    c->sym = sym_scope_new(c, c->sym);
    sym_sync(c);
}

static void sym_pop(Compiler *c) {
    if (!c->sym) return;
    SymScope *old = c->sym;
    c->sym = old->parent;
    sym_scope_free(old);
    sym_sync(c);
}

/* Enter a function body: a fresh bottom scope for the call env, with the
   enclosing compile-time scope as its lexical parent. */
static void sym_enter_function(Compiler *c) {
    c->sym_fn_base = sym_scope_new(c, c->sym);
    c->sym = c->sym_fn_base;
    sym_sync(c);
}

/* Leave a function body: drop every scope down to and including its base.
   The caller restores sym_fn_base to the function it was compiling before. */
static void sym_leave_function(Compiler *c) {
    SymScope *base = c->sym_fn_base;
    while (c->sym && c->sym != base) sym_pop(c);
    if (c->sym == base) sym_pop(c);
}

/* Record one undeclared-name occurrence (reported after the full pass). */
static void sym_error(Compiler *c, const char *name, int line) {
    SymState *st = c->sym_state;
    if (!st) return;
    if (st->error_count >= st->error_cap) {
        int nc = st->error_cap == 0 ? 8 : st->error_cap * 2;
        st->errors = (SymError *)bx_realloc(st->errors, (size_t)nc * sizeof(SymError));
        st->error_cap = nc;
    }
    char buf[320];
    snprintf(buf, sizeof(buf),
             "undeclared variable '%s' (declare it first with 'letx %s: ...')",
             name, name);
    SymError *e = &st->errors[st->error_count++];
    e->scope = NULL;
    e->msg = bx_strdup(buf);
    e->line = line;
}

enum { SYM_SLOT = 0, SYM_NAME = 1, SYM_UNDECLARED = 2 };

/* Resolve `name` against the compile-time scope chain.
   The slot path may cross a function boundary: a function literal's call env
   is chained to the env it was created in, and that chain mirrors the
   compile-time scope chain one-for-one (every sym_push pairs with a runtime
   PUSH_SCOPE / call env).  So a top-level or captured binding has a stable
   (depth, ordinal) from inside a function too.  An `open` scope (a plain
   resonate may merge arbitrary names into it at runtime) between the
   reference and the binding forbids the slot path, because a dynamically
   added nearer binding would shadow the outer one. */
static int sym_resolve(Compiler *c, const char *name, int *depth, int *ordinal) {
    int d = 0;
    int open_between = 0;
    for (SymScope *s = c->sym; s; s = s->parent, d++) {
        SymBinding *b = sym_find_local(s, name);
        if (b) {
            if (!open_between && c->sym_slots && d <= 255 && b->ordinal <= 255) {
                *depth = d;
                *ordinal = b->ordinal;
                return SYM_SLOT;
            }
            return SYM_NAME;
        }
        if (s->is_open) open_between = 1;
    }
    return SYM_UNDECLARED;
}

static int sym_chain_open(Compiler *c) {
    for (SymScope *s = c->sym; s; s = s->parent)
        if (s->is_open) return 1;
    return 0;
}

/* Resolve a reference, recording an undeclared-name error when needed.
   Returns SYM_SLOT / SYM_NAME / SYM_UNDECLARED. */
static int sym_check_use(Compiler *c, const char *name, int line,
                         int *depth, int *ordinal) {
    int r = sym_resolve(c, name, depth, ordinal);
    if (r == SYM_UNDECLARED) {
        if (sym_chain_open(c)) return SYM_NAME;
        sym_error(c, name, line);
    }
    return r;
}

/* Public helpers of stdlib/list.bx, loaded lazily into the root environment
   the first time one of them is read (see vm_get_var).  A read of one of
   these names compiles as a runtime name lookup even when the script never
   wrote `resonate list`; declarations still shadow them through the normal
   scope resolution, and writes (assignment, emit_set/emit_append, var_use)
   stay strict: assigning to an undeclared name is still the E200 compile
   error. */
static int is_preloaded_list_name(const char *name) {
    /* Called on every unresolved global read; dispatch on the first byte
       instead of running 14 strcmp()s for names like foreign functions. */
    if (!name) return 0;
    switch (name[0]) {
        case 'a': return strcmp(name, "any") == 0 || strcmp(name, "all") == 0;
        case 'f': return strcmp(name, "filter") == 0 || strcmp(name, "flatten") == 0;
        case 'h': return strcmp(name, "has_deep") == 0;
        case 'm': return strcmp(name, "map") == 0 || strcmp(name, "min_val") == 0 ||
                         strcmp(name, "max_val") == 0;
        case 'r': return strcmp(name, "reverse") == 0 || strcmp(name, "range") == 0 ||
                         strcmp(name, "reduce") == 0;
        case 's': return strcmp(name, "sum") == 0;
        case 'w': return strcmp(name, "walk") == 0;
        case 'z': return strcmp(name, "zip") == 0;
        default:  return 0;
    }
}
static int sym_check_read(Compiler *c, const char *name, int line,
                          int *depth, int *ordinal) {
    int r = sym_resolve(c, name, depth, ordinal);
    if (r == SYM_UNDECLARED) {
        if (sym_chain_open(c) || is_preloaded_list_name(name)) return SYM_NAME;
        sym_error(c, name, line);
    }
    return r;
}

/* Check a raw name argument (identifier consumed by a special form such as
   list.push(list, v), swap(a, b), probe, index-assign target). */
static void var_use(Compiler *c, const char *name, int line) {
    int d = 0, o = 0;
    (void)sym_check_use(c, name, line, &d, &o);
}

/* ── Emit helpers ────────────────────────────────────────────────────────── */

static void emit1(Compiler *c, uint8_t op, int line) {
    chunk_emit_col(c->chunk, op, line, c->cur_col);
}

static void emit2(Compiler *c, uint8_t op, uint8_t arg, int line) {
    chunk_emit_col(c->chunk, op, line, c->cur_col);
    chunk_emit_col(c->chunk, arg, line, c->cur_col);
}

static void emit3(Compiler *c, uint8_t op, uint8_t a1, uint8_t a2, int line) {
    chunk_emit_col(c->chunk, op, line, c->cur_col);
    chunk_emit_col(c->chunk, a1, line, c->cur_col);
    chunk_emit_col(c->chunk, a2, line, c->cur_col);
}

/* Statement-level trailing OP_NONE: a statement whose value is discarded by
   its enclosing block skips the NONE and the block's POP (they cancel out).
   Sites inside nested expressions (compile_depth > stmt_depth) always push
   their value.  Only emitted for the statement node itself. */
static void emit_stmt_none(Compiler *c, int line) {
    if (c->discard_stmt && c->compile_depth == c->stmt_depth) {
        c->stmt_omitted = 1;
        return;
    }
    emit1(c, OP_NONE, line);
}

static void emit4(Compiler *c, uint8_t op, uint8_t a1, uint8_t a2, uint8_t a3, int line) {
    chunk_emit_col(c->chunk, op, line, c->cur_col);
    chunk_emit_col(c->chunk, a1, line, c->cur_col);
    chunk_emit_col(c->chunk, a2, line, c->cur_col);
    chunk_emit_col(c->chunk, a3, line, c->cur_col);
}

/* Emit a forward jump placeholder; return patch position */
static int emit_jmp(Compiler *c, uint8_t op, int line) {
    chunk_emit_col(c->chunk, op,    line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF,  line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF,  line, c->cur_col);
    return c->chunk->count - 2;
}

static void patch_jmp(Compiler *c, int pos) {
    int offset = c->chunk->count - pos - 2;
    c->chunk->code[pos]     = (uint8_t)((offset >> 8) & 0xFF);
    c->chunk->code[pos + 1] = (uint8_t)(offset & 0xFF);
}

static void patch_jmp_to(Compiler *c, int pos, int target) {
    int offset = target - pos - 2;
    int16_t off16 = (int16_t)offset;
    c->chunk->code[pos]     = (uint8_t)((off16 >> 8) & 0xFF);
    c->chunk->code[pos + 1] = (uint8_t)(off16 & 0xFF);
}

/* Emit a backward loop jump to loop_start */
static void emit_loop_jmp(Compiler *c, int loop_start, int line) {
    chunk_emit_col(c->chunk, OP_LOOP, line, c->cur_col);
    int offset = c->chunk->count - loop_start + 2;
    chunk_emit_col(c->chunk, (uint8_t)((offset >> 8) & 0xFF), line, c->cur_col);
    chunk_emit_col(c->chunk, (uint8_t)(offset & 0xFF), line, c->cur_col);
}

/* Read u16 from u8 pair (big-endian) */
static uint16_t read_u16(uint8_t hi, uint8_t lo) {
    return (uint16_t)((hi << 8) | lo);
}

static int16_t read_i16(uint8_t hi, uint8_t lo) {
    return (int16_t)read_u16(hi, lo);
}

/* ── 8-bit operand limit checks ──────────────────────────────────────────── */
/* Bytecode operands are one byte: fail compilation clearly instead of wrapping. */

/* Add a constant and return its pool index.  OP_CONST / OP_CLOSURE carry a
   1-byte index (the fast path for the first 256 entries); anything beyond
   that is referenced through the 2-byte OP_CONST16 / OP_CLOSURE16 overflow
   form by emit_const_ref / emit_closure_ref, so the practical ceiling is the
   16-bit index range (65536 entries per function chunk). */
static int add_const_checked(Compiler *c, BloomValue v, int line) {
    int idx = chunk_add_const(c->chunk, v);
    if (idx > 65535)
        error_compile(line, 0,
                      "too many constants: bytecode limit is 65536 entries (16-bit index)");
    return idx;
}

/* Opcodes whose const operand is still 1 byte (import path / selective import
   names) require a small index; fail clearly rather than truncating. */
static int const_u8_checked(Compiler *c, BloomValue v, const char *what, int line) {
    int idx = add_const_checked(c, v, line);
    if (idx > 255)
        error_compile(line, 0,
                      "too many constants: %s uses an 8-bit index (256 entries)", what);
    return idx;
}

static int add_name_checked(Compiler *c, const char *name, int line) {
    int idx = chunk_add_name(c->chunk, name);
    if (idx > 255)
        error_compile(line, 0,
                      "too many names: bytecode limit is 256 entries (8-bit index)");
    return idx;
}

static void check_count_u8(int count, const char *what, int line) {
    if (count > 255)
        error_compile(line, 0, "too many %s: max 255, got %d", what, count);
}

/* ── Emit a constant ─────────────────────────────────────────────────────── */
/* 1-byte OP_CONST for the first 256 pool entries (unchanged cost/size);
   OP_CONST16 with a 2-byte index only for references beyond that. */
static void emit_const_ref(Compiler *c, int idx, int line) {
    if (idx <= 255)
        emit2(c, OP_CONST, (uint8_t)idx, line);
    else
        emit3(c, OP_CONST16, (uint8_t)((unsigned)idx >> 8), (uint8_t)((unsigned)idx & 0xFF), line);
}

static void emit_closure_ref(Compiler *c, int idx, int line) {
    if (idx <= 255)
        emit2(c, OP_CLOSURE, (uint8_t)idx, line);
    else
        emit3(c, OP_CLOSURE16, (uint8_t)((unsigned)idx >> 8), (uint8_t)((unsigned)idx & 0xFF), line);
}

static void emit_const(Compiler *c, BloomValue v, int line) {
    int idx = add_const_checked(c, v, line);
    emit_const_ref(c, idx, line);
}

/* ── Emit a variable op ──────────────────────────────────────────────────── */

/* OP_DEFINE without touching the symbol table (the binding was declared
   earlier, e.g. a function name or a parameter). */
static void emit_define_raw(Compiler *c, const char *name, int line) {
    int idx = add_name_checked(c, name, line);
#if BLOOMX_SLOT_FASTPATH
    if (c->sym_slots) {
        SymBinding *b = sym_find_local(c->sym, name);
        if (b && b->ordinal <= 255) {
            emit3(c, OP_DEFINE_SLOT, (uint8_t)b->ordinal, (uint8_t)idx, line);
            return;
        }
    }
#endif
    emit2(c, OP_DEFINE, (uint8_t)idx, line);
}

/* Declaration: record the name in the current compile-time scope, then emit
   the runtime definition. */
static void emit_define(Compiler *c, const char *name, int line) {
    sym_declare(c, name);
    emit_define_raw(c, name, line);
}

static void emit_set(Compiler *c, const char *name, int line) {
    int depth = 0, ordinal = 0;
#if BLOOMX_SLOT_FASTPATH
    int r = sym_check_use(c, name, line, &depth, &ordinal);
#else
    sym_check_use(c, name, line, &depth, &ordinal);
#endif
    int idx = add_name_checked(c, name, line);
#if BLOOMX_SLOT_FASTPATH
    if (r == SYM_SLOT) {
        emit4(c, OP_SET_SLOT, (uint8_t)depth, (uint8_t)ordinal, (uint8_t)idx, line);
        return;
    }
#endif
    emit2(c, OP_SET, (uint8_t)idx, line);
}

/* `s = s + R` (OP_APPEND[_SLOT]): same name/slot operands as emit_set.  The
   VM appends into the variable's string buffer in place when it is unshared
   and otherwise behaves exactly like OP_ADD + emit_set. */
static void emit_append(Compiler *c, const char *name, int line) {
    int depth = 0, ordinal = 0;
#if BLOOMX_SLOT_FASTPATH
    int r = sym_check_use(c, name, line, &depth, &ordinal);
#else
    sym_check_use(c, name, line, &depth, &ordinal);
#endif
    int idx = add_name_checked(c, name, line);
#if BLOOMX_SLOT_FASTPATH
    if (r == SYM_SLOT) {
        emit4(c, OP_APPEND_SLOT, (uint8_t)depth, (uint8_t)ordinal, (uint8_t)idx, line);
        return;
    }
#endif
    emit2(c, OP_APPEND, (uint8_t)idx, line);
}
/* ── Builtin dispatch tables (Group C #17) ─────────────────────────────────
   Namespaced builtins are resolved from a single table at compile time; each
   entry compiles its arguments left-to-right and emits one opcode. Special
   forms that inspect argument variables are handled separately. */
static void compile_node(Compiler *c, ASTNode *node);

typedef struct {
    const char *name;
    int         arity;
    int         opcode;
} BuiltinSpec;

static const BuiltinSpec k_literal_builtins[] = {
    { "str",        1, OP_STR_CONV },
    { "int",        1, OP_INT_CONV },
    { "float",      1, OP_FLOAT_CONV },
    { "bool",       1, OP_TO_BOOL },
    { "sqrt",       1, OP_SQRT },
    { "pow",        2, OP_POW },
    { "abs",        1, OP_ABS },
    { "floor",      1, OP_FLOOR },
    { "ceil",       1, OP_CEIL },
    { "time",       0, OP_TIME },
    { "read_file",  1, OP_READ_FILE },
    { "write_file", 2, OP_WRITE_FILE },
};
static const int k_literal_builtin_count =
    (int)(sizeof(k_literal_builtins) / sizeof(k_literal_builtins[0]));

static const BuiltinSpec k_ns_builtins[] = {
    { "num.int",        1, OP_INT_CONV },
    { "num.float",      1, OP_FLOAT_CONV },
    { "num.abs",        1, OP_ABS },
    { "num.sqrt",       1, OP_SQRT },
    { "num.pow",        2, OP_POW },
    { "num.floor",      1, OP_FLOOR },
    { "num.ceil",       1, OP_CEIL },
    { "num.round",      1, OP_NUM_ROUND },
    { "num.rand",       0, OP_NUM_RAND },
    { "num.log",        1, OP_NUM_LOG },
    { "num.exp",        1, OP_NUM_EXP },
    { "num.sigmoid",    1, OP_NUM_SIGMOID },
    { "num.tanh",       1, OP_NUM_TANH },
    { "num.relu",       1, OP_NUM_RELU },

    { "str.len",        1, OP_LEN },
    { "str.bytes",      1, OP_STR_BYTES },
    { "str.upper",      1, OP_STR_UPPER },
    { "str.lower",      1, OP_STR_LOWER },
    { "str.from",       1, OP_STR_CONV },
    { "str.char",       2, OP_STR_CHAR },
    { "str.split",      2, OP_STR_SPLIT },
    { "str.has",        2, OP_STR_HAS },
    { "str.trim",       1, OP_STR_TRIM },
    { "str.replace",    3, OP_STR_REPLACE },
    { "str.starts_with",2, OP_STR_STARTS_WITH },
    { "str.ends_with",  2, OP_STR_ENDS_WITH },
    { "str.index",      2, OP_STR_INDEX },
    { "str.join",       2, OP_STR_JOIN },
    { "str.repeat",     2, OP_STR_REPEAT },
    { "str.fmt",        2, OP_STR_FMT },
    { "str.sprintf",    2, OP_STR_FMT },

    { "list.len",       1, OP_LEN },
    { "list.first",     1, OP_LIST_FIRST },
    { "list.last",      1, OP_LIST_LAST },
    { "list.slice",     3, OP_LIST_SLICE },
    { "list.merge",     2, OP_LIST_MERGE },
    { "list.at",        2, OP_LIST_AT },
    { "list.type",      1, OP_LIST_TYPE },
    { "list.typed",     2, OP_LIST_TYPED },

    { "map.get",        2, OP_MAP_GET },
    { "map.has",        2, OP_MAP_HAS },
    { "map.keys",       1, OP_MAP_KEYS },
    { "map.vals",       1, OP_MAP_VALS },
    { "map.len",        1, OP_MAP_LEN },
    { "map.merge",      2, OP_MAP_MERGE },

    { "ffi.errno",      0, OP_FFI_ERRNO },

    { "io.time",        0, OP_TIME },
    { "io.read_file",   1, OP_READ_FILE },
    { "io.write_file",  2, OP_WRITE_FILE },
    { "io.exists",      1, OP_IO_EXISTS },
    { "io.delete_file", 1, OP_IO_DELETE },
    { "io.append_file", 2, OP_APPEND_FILE },

    { "sys.mem_free",   0, OP_SYS_MEM_FREE },
    { "sys.sleep",      1, OP_SYS_SLEEP },
    { "sys.cpu_count",  0, OP_SYS_CPU_COUNT },
    { "sys.time_ms",    0, OP_SYS_TIME_MS },
    { "sys.args",       0, OP_SYS_ARGS },

    /* net.* — see net.h; variable-arity forms (bind, connect, recv) are
       handled as special forms in compile_node before this table is checked. */
    { "net.tcp",          0, OP_NET_TCP },
    { "net.listen",       2, OP_NET_LISTEN },
    { "net.accept",       1, OP_NET_ACCEPT },
    { "net.send",         2, OP_NET_SEND },
    { "net.close",        1, OP_NET_CLOSE },
    { "net.settimeout",   2, OP_NET_SETTIMEOUT },
    { "net.setheartbeat", 2, OP_NET_SETHEARTBEAT },
    { "net.flush",        1, OP_NET_FLUSH },
    { "net.send_file",    2, OP_NET_SEND_FILE },
    { "net.recv_file",    2, OP_NET_RECV_FILE },
    { "net.local_port",   1, OP_NET_LOCAL_PORT },
    { "net.chunk",        1, OP_NET_CHUNK },
    { "net.negotiate",    2, OP_NET_NEGOTIATE },
    { "net.test_drop",    2, OP_NET_TEST_DROP },
    { "net.test_dup",     2, OP_NET_TEST_DUP },
    { "net.test_fd",      1, OP_NET_TEST_FD },
    { "net.test_raw",     6, OP_NET_TEST_RAW },
    { "net.test_legacy",  2, OP_NET_TEST_LEGACY },

    /* proc.* — see proc.h; run-and-wait only, direct exec, never a shell. */
    { "proc.run",         2, OP_PROC_RUN },
};
static const int k_ns_builtin_count =
    (int)(sizeof(k_ns_builtins) / sizeof(k_ns_builtins[0]));

static const BuiltinSpec *builtin_find(const BuiltinSpec *table, int count,
                                       const char *name) {
    for (int i = 0; i < count; i++)
        if (strcmp(table[i].name, name) == 0) return &table[i];
    return NULL;
}

static void compile_builtin_call(Compiler *c, const BuiltinSpec *spec,
                                 ASTNode *node, int line) {
    int argc = node->child_count;
    if (argc != spec->arity) {
        error_compile(line, 0, "%s() expects %d argument%s, got %d",
                      spec->name, spec->arity, spec->arity == 1 ? "" : "s", argc);
    }
    if (spec->opcode == OP_LEN && argc == 1 &&
        node->children[0]->type == NODE_IDENTIFIER) {
        var_use(c, node->children[0]->str_val, line);
        int len_name_idx = add_name_checked(c, node->children[0]->str_val, line);
        emit2(c, OP_LEN_VAR, (uint8_t)len_name_idx, line);
        return;
    }
    for (int i = 0; i < argc; i++)
        compile_node(c, node->children[i]);
    emit1(c, spec->opcode, line);
}

static void emit_get(Compiler *c, const char *name, int line) {
    int depth = 0, ordinal = 0;
#if BLOOMX_SLOT_FASTPATH
    int r = sym_check_read(c, name, line, &depth, &ordinal);
#else
    sym_check_read(c, name, line, &depth, &ordinal);
#endif
    int idx = add_name_checked(c, name, line);
#if BLOOMX_SLOT_FASTPATH
    if (r == SYM_SLOT) {
        emit4(c, OP_GET_SLOT, (uint8_t)depth, (uint8_t)ordinal, (uint8_t)idx, line);
        return;
    }
#endif
    emit2(c, OP_GET, (uint8_t)idx, line);
}

/* Dotted identifier value access: a.b.c -> get a, then index "b", "c". */
static void compile_dotted_identifier(Compiler *c, const char *name, int line) {
    const char *dot = strchr(name, '.');
    if (!dot) { emit_get(c, name, line); return; }
    size_t n = strlen(name);
    char *seg = (char *)bx_malloc(n + 1);
    size_t sl = (size_t)(dot - name);
    memcpy(seg, name, sl);
    seg[sl] = '\0';
    emit_get(c, seg, line);
    const char *p = dot + 1;
    while (1) {
        const char *next = strchr(p, '.');
        size_t len = next ? (size_t)(next - p) : strlen(p);
        memcpy(seg, p, len);
        seg[len] = '\0';
        emit_const(c, val_str(seg), line);
        emit1(c, OP_GET_INDEX, line);
        if (!next) break;
        p = next + 1;
    }
    bx_free(seg);
}

/* Forward declarations */
static void compile_node(Compiler *c, ASTNode *node);
static void compile_node_inner(Compiler *c, ASTNode *node);
static void compile_block_node(Compiler *c, ASTNode *block);
static int ast_has_scope_effect(const ASTNode *n);
static void compile_scoped_block(Compiler *c, ASTNode *block, int line);

/* ── JIT fast path for binary math expressions ───────────────────────────────
   A maximal arithmetic subtree (+ - * / % over int/float literals, identifiers
   and unary '-') gets an OP_JIT_TRY before its ordinary bytecode.  The runner
   is attached to the chunk; if it handles the evaluation the VM skips the
   ordinary bytecode (the fallback), otherwise the fallback runs unchanged so
   behaviour, errors and line numbers stay exactly what the VM does. */

/* Emit OP_JIT_TRY for `node` when it qualifies.  Returns the bytecode position
   of the fallback jump offset to patch, or -1 when no JIT op was emitted. */
/* Compiler slot resolver for JIT site variable descriptors.  Fills the
   (depth, ordinal) hint when the symbol table resolved the name to a slot;
   returns 0 when the name has no slot hint (dynamic/captured name), in which
   case the runner resolves it by name exactly as before. */
static int jit_resolve_slot(void *ctx, const char *name,
                            uint8_t *depth, uint8_t *ordinal) {
    Compiler *c = (Compiler *)ctx;
    if (!c || !name || !c->sym_slots) return 0;
    int d = 0, o = 0;
    if (sym_resolve(c, name, &d, &o) != SYM_SLOT) return 0;
    if (d < 0 || d >= JIT_VAR_NO_HINT || o < 0 || o >= JIT_VAR_NO_HINT) return 0;
    *depth = (uint8_t)d;
    *ordinal = (uint8_t)o;
    return 1;
}

static int compile_jit_try(Compiler *c, ASTNode *node, int line) {
#if !BLOOMX_JIT_FASTPATH
    (void)c; (void)node; (void)line;
    return -1;
#endif
    if (!g_bx_jit_fastpath) {
        jit_decline_record(JIT_SITE_EXPR, node->line, node->col,
                           JIT_DECLINE_FASTPATH_OFF);
        return -1;
    }
    if (c->jit_suppress) return -1;
    /* Shape check + descriptor build live in jit_site.c (one shared table
       for expressions and loops); anything outside the subset returns NULL
       and simply gets no OP_JIT_TRY. */
    JitRunner *jr = jit_runner_new_ex(node, jit_resolve_slot, c);
    if (!jr) {
        jit_decline_record(JIT_SITE_EXPR, node->line, node->col,
                           JIT_DECLINE_SHAPE);
        return -1;
    }
    if (jit_runner_var_count(jr) == 0) {
        /* Pure literals: constant folding already handles these (and keeps
           compile-time behaviour for overflow / div-by-zero). */
        jit_decline_record(JIT_SITE_EXPR, node->line, node->col,
                           JIT_DECLINE_CONSTANT);
        jit_runner_free(jr);
        return -1;
    }

    int ridx = chunk_add_runner(c->chunk, jr);
    if (ridx < 0) {
        jit_decline_record(JIT_SITE_EXPR, node->line, node->col,
                           JIT_DECLINE_TABLE_FULL);
        jit_runner_free(jr);
        return -1;
    }

    chunk_emit_col(c->chunk, OP_JIT_TRY, line, c->cur_col);
    chunk_emit_col(c->chunk, (uint8_t)ridx, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    return c->chunk->count - 2;
}

/* ── JIT fast path for whole `cycle while` loops (B2) ────────────────────────
   A loop whose condition/body are in the native subset gets an OP_JIT_LOOP
   before its ordinary bytecode.  The loop runner resolves the loop variables,
   picks/compiles a specialization for the observed int/float signature, runs
   the whole loop natively, and the handler skips the ordinary bytecode.  Any
   unsupported loop shape emits no OP_JIT_LOOP at all; unsupported runtime
   types, signatures or a deopt simply run the ordinary bytecode that follows
   (which is compiled exactly as before). */

/* SJIT Stage 0: emit an OP_SJIT marker with a u16 fallback offset field
   (patched with patch_jmp like the JIT ops).  Returns the offset field
   position for patch_jmp, or -1 when markers are off. */
static int emit_sjit_marker(Compiler *c, OpCode op, int line) {
    /* Stage 0 legacy markers only: Stage 1 owns functions, not loops. */
    if (!sjit_mark_enabled() || sjit_enabled() || c->jit_suppress) return -1;
    chunk_emit_col(c->chunk, op, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);   /* legacy site idx */
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    return c->chunk->count - 2;
}

static int compile_jit_loop(Compiler *c, ASTNode *node, int line, int *extra_fb) {
#if !BLOOMX_JIT_FASTPATH
    (void)c; (void)node; (void)line; (void)extra_fb;
    return -1;
#endif
    if (extra_fb) *extra_fb = -1;
    if (!g_bx_jit_fastpath) {
        jit_decline_record(JIT_SITE_LOOP, node->line, node->col,
                           JIT_DECLINE_FASTPATH_OFF);
        return -1;
    }
    if (c->jit_suppress) return -1;
    JitLoopRunner *lr = jit_loop_runner_new_ex(node, jit_resolve_slot, c);
    if (!lr) {
        jit_decline_record(JIT_SITE_LOOP, node->line, node->col,
                           JIT_DECLINE_SHAPE);
        /* Stage 6b: loops JIT declines get a whole-loop SJIT site when the
           loop shape is accepted (entry guards + native body, or the VM
           runs the ordinary loop bytecode below from the start). */
        if (sjit_enabled() && !c->jit_suppress && !g_bx_limit_flag) {
            void *site = sjit_site_new_loop(node);
            if (site) {
                int sidx = chunk_add_sjit_site(c->chunk, site);
                if (sidx >= 0) {
                    sjit_site_set_owned(site);
                    chunk_emit_col(c->chunk, OP_SJIT_LOOP, line, c->cur_col);
                    chunk_emit_col(c->chunk, (uint8_t)sidx, line, c->cur_col);
                    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
                    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
                    return c->chunk->count - 2;
                }
                sjit_site_free(site);
            }
        }
        /* Stage 0: loops JIT declines get an SJIT marker (fallback = the
           ordinary loop bytecode, never skipped in Stage 0). */
        return emit_sjit_marker(c, OP_SJIT, line);
    }

    int ridx = chunk_add_loop_runner(c->chunk, lr);
    if (ridx < 0) {
        jit_decline_record(JIT_SITE_LOOP, node->line, node->col,
                           JIT_DECLINE_TABLE_FULL);
        jit_loop_runner_free(lr);
        return -1;
    }

    /* Polish 1: even when JIT builds a loop site, its runtime call/type
       preparation can fail at the first entry and permanently fall back to
       the VM (`list.push(xs, i)`, `list.pop`, builtins, ...).  When SJIT
       accepts the same loop shape, emit its site directly after the JIT op:
       a JIT_RUN_OK skips it, while a fallback/deopt falls through to it
       before the ordinary loop bytecode.  Native mutations never happen on
       fallback, so the loop starts exactly once. */
    int sidx = -1;
    if (sjit_enabled() && !g_bx_limit_flag) {
        void *site = sjit_site_new_loop(node);
        if (site) {
            sidx = chunk_add_sjit_site(c->chunk, site);
            if (sidx >= 0) sjit_site_set_owned(site);
            else sjit_site_free(site);
        }
    }

    chunk_emit_col(c->chunk, OP_JIT_LOOP, line, c->cur_col);
    chunk_emit_col(c->chunk, (uint8_t)ridx, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    int jit_fb = c->chunk->count - 2;
    if (sidx >= 0) {
        chunk_emit_col(c->chunk, OP_SJIT_LOOP, line, c->cur_col);
        chunk_emit_col(c->chunk, (uint8_t)sidx, line, c->cur_col);
        chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
        chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
        if (extra_fb) *extra_fb = c->chunk->count - 2;
    }
    return jit_fb;
}

/* ── JIT fast path for a top-level `if`/`elif`/`else` block (A2 / B3) ─────────
   A top-level if whose condition and branch bodies are in the native subset
   gets an OP_JIT_LOOP before its ordinary bytecode (the handler and frame ABI
   are shared with loop sites; the runner's site kind is JIT_SITE_BLOCK).
   Unsupported shapes emit no op and record a "block" decline; runtime type
   mismatches or deopts simply run the ordinary bytecode that follows. */

static int compile_jit_block(Compiler *c, ASTNode *node, int line, int *extra_fb) {
#if !BLOOMX_JIT_FASTPATH
    (void)c; (void)node; (void)line; (void)extra_fb;
    return -1;
#endif
    if (extra_fb) *extra_fb = -1;
    if (!g_bx_jit_fastpath) {
        jit_decline_record(JIT_SITE_BLOCK, node->line, node->col,
                           JIT_DECLINE_FASTPATH_OFF);
        return -1;
    }
    if (c->jit_suppress) return -1;
    JitLoopRunner *lr = jit_block_runner_new_ex(node, jit_resolve_slot, c);
    if (!lr) {
        jit_decline_record(JIT_SITE_BLOCK, node->line, node->col,
                           JIT_DECLINE_SHAPE);
        /* Stage 6c: a top-level if the JIT declines gets a whole-block SJIT
           site when its shape is accepted (entry guards + native body, or
           the VM runs the ordinary if bytecode below from the start). */
        if (sjit_enabled() && !c->jit_suppress && !g_bx_limit_flag) {
            void *site = sjit_site_new_block(node);
            if (site) {
                int sidx = chunk_add_sjit_site(c->chunk, site);
                if (sidx >= 0) {
                    sjit_site_set_owned(site);
                    chunk_emit_col(c->chunk, OP_SJIT_BLOCK, line, c->cur_col);
                    chunk_emit_col(c->chunk, (uint8_t)sidx, line, c->cur_col);
                    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
                    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
                    return c->chunk->count - 2;
                }
                sjit_site_free(site);
            }
        }
        return emit_sjit_marker(c, OP_SJIT, line);
    }

    int ridx = chunk_add_loop_runner(c->chunk, lr);
    if (ridx < 0) {
        jit_decline_record(JIT_SITE_BLOCK, node->line, node->col,
                           JIT_DECLINE_TABLE_FULL);
        jit_loop_runner_free(lr);
        return -1;
    }

    /* Polish 1: same JIT -> SJIT chain as loops for block sites whose JIT
       runtime prep fails (e.g. a list/map call the type pass could not
       reject statically). */
    int sidx = -1;
    if (sjit_enabled() && !g_bx_limit_flag) {
        void *site = sjit_site_new_block(node);
        if (site) {
            sidx = chunk_add_sjit_site(c->chunk, site);
            if (sidx >= 0) sjit_site_set_owned(site);
            else sjit_site_free(site);
        }
    }

    chunk_emit_col(c->chunk, OP_JIT_LOOP, line, c->cur_col);
    chunk_emit_col(c->chunk, (uint8_t)ridx, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
    int jit_fb = c->chunk->count - 2;
    if (sidx >= 0) {
        chunk_emit_col(c->chunk, OP_SJIT_BLOCK, line, c->cur_col);
        chunk_emit_col(c->chunk, (uint8_t)sidx, line, c->cur_col);
        chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
        chunk_emit_col(c->chunk, 0xFF, line, c->cur_col);
        if (extra_fb) *extra_fb = c->chunk->count - 2;
    }
    return jit_fb;
}

/* The ordinary bytecode for a binary expression (the original compile logic). */
static void compile_binary_normal(Compiler *c, ASTNode *node, int line) {
            const char *op = node->str_val;

            /* Comparisons do not chain: `a <| b <| c` parses as
               `(a <| b) <| c`, comparing a bool with c.  Reject a comparison
               directly inside a comparison at compile time and point at
               `and` instead of letting it fail as a runtime type mismatch. */
            {
                static const char *const cmps[] = {
                    "==", "!=", "<|", "|>", "<=", ">="
                };
                int op_is_cmp = 0;
                for (size_t ci = 0; ci < sizeof(cmps) / sizeof(cmps[0]); ci++)
                    if (strcmp(op, cmps[ci]) == 0) { op_is_cmp = 1; break; }
                if (op_is_cmp) {
                    for (int side = 0; side < 2; side++) {
                        ASTNode *ch = node->children[side];
                        if (!ch || ch->type != NODE_BINARY_OP || !ch->str_val ||
                            ch->grouped)
                            continue;
                        for (size_t ci = 0; ci < sizeof(cmps) / sizeof(cmps[0]); ci++) {
                            if (strcmp(ch->str_val, cmps[ci]) == 0)
                                error_compile(line, 0,
                                    "comparison operators cannot be chained; "
                                    "combine them with 'and' (e.g. a <| b and b <| c)");
                        }
                    }
                }
            }

            /* Short-circuit AND: a and b — the result is the deciding
               operand (a when a is falsy, otherwise b), not a coerced bool. */
            if (strcmp(op, "and") == 0) {
                compile_node(c, node->children[0]);          /* [a] */
                emit1(c, OP_DUP, line);                      /* [a, a] */
                int jmp = emit_jmp(c, OP_JMP_FALSE, line);   /* pop dup; if falsy → [a] */
                emit1(c, OP_POP, line);                      /* pop a */
                compile_node(c, node->children[1]);          /* [b] */
                patch_jmp(c, jmp);
                return;
            }
            /* Short-circuit OR: a or b — the result is the deciding operand
               (a when a is truthy, otherwise b). */
            if (strcmp(op, "or") == 0) {
                compile_node(c, node->children[0]);          /* [a] */
                emit1(c, OP_DUP, line);                      /* [a, a] */
                int jmp = emit_jmp(c, OP_JMP_TRUE, line);    /* pop dup; if truthy → [a] */
                emit1(c, OP_POP, line);                      /* pop a */
                compile_node(c, node->children[1]);          /* [b] */
                patch_jmp(c, jmp);
                return;
            }

            /* Constant folding (Opt 4): numeric literals + template-free str concat. */
            {
                ASTNode *L = node->children[0];
                ASTNode *R = node->children[1];

                /* Fold "str + str" when both sides are string literals. */
                if (strcmp(op, "+") == 0 &&
                    L->type == NODE_STRING_LIT &&
                    R->type == NODE_STRING_LIT) {
                    const char *ls = L->str_val ? L->str_val : "";
                    const char *rs = R->str_val ? R->str_val : "";
                    size_t llen = strlen(ls), rlen = strlen(rs);
                    char *tmp = (char *)bx_malloc(llen + rlen + 1);
                    memcpy(tmp, ls, llen);
                    memcpy(tmp + llen, rs, rlen);
                    tmp[llen + rlen] = '\0';
                    emit_const(c, val_str(tmp), line);
                    bx_free(tmp);
                    return;
                }

                /* Fold numeric ops when both children are int/float literals. */
                if ((L->type == NODE_INT_LIT || L->type == NODE_FLOAT_LIT) &&
                    (R->type == NODE_INT_LIT || R->type == NODE_FLOAT_LIT)) {
                    int both_int = (L->type == NODE_INT_LIT && R->type == NODE_INT_LIT);
                    long long Li = L->type == NODE_INT_LIT ? L->int_val : 0;
                    long long Ri = R->type == NODE_INT_LIT ? R->int_val : 0;
                    double Lf = L->type == NODE_FLOAT_LIT ? L->float_val : (double)L->int_val;
                    double Rf = R->type == NODE_FLOAT_LIT ? R->float_val : (double)R->int_val;

                    /* Skip folding division/modulo-by-zero to keep runtime behavior.
                       Also skip anything the runtime would reject or compare
                       inexactly, so compile-time results always match runtime:
                       - integer overflow in + - * / %  (INT64_MIN / -1, ...)
                       - mixed int/float comparisons (must compare exactly) */
                    int is_cmp = (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                                  strcmp(op, "<|") == 0 || strcmp(op, "|>") == 0 ||
                                  strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0);
                    int skip_fold = 0;
                    long long ires = 0;
                    if (strcmp(op, "/") == 0 && ((both_int && Ri == 0) || (!both_int && Rf == 0.0))) skip_fold = 1;
                    if (strcmp(op, "%") == 0 && (!both_int || Ri == 0)) skip_fold = 1;
                    if (both_int) {
                        if (strcmp(op, "+") == 0 && __builtin_add_overflow(Li, Ri, &ires)) skip_fold = 1;
                        else if (strcmp(op, "-") == 0 && __builtin_sub_overflow(Li, Ri, &ires)) skip_fold = 1;
                        else if (strcmp(op, "*") == 0 && __builtin_mul_overflow(Li, Ri, &ires)) skip_fold = 1;
                        else if (strcmp(op, "/") == 0 && Li == LLONG_MIN && Ri == -1) skip_fold = 1;
                        else if (strcmp(op, "%") == 0 && Li == LLONG_MIN && Ri == -1) skip_fold = 1;
                        else if (strcmp(op, "/") == 0 && Ri != 0) ires = Li / Ri;
                        else if (strcmp(op, "%") == 0 && Ri != 0) ires = Li % Ri;
                    }
                    if (is_cmp && !both_int &&
                        !(L->type == NODE_FLOAT_LIT && R->type == NODE_FLOAT_LIT))
                        skip_fold = 1;   /* mixed int/float: compare at runtime */
                    if (skip_fold) {
                        /* fallthrough to normal compilation */
                    } else if (is_cmp) {
                        BloomValue folded = val_none();
                        int oi;
                        if (both_int) oi = (Li > Ri) - (Li < Ri);
                        else if (Lf != Lf || Rf != Rf) oi = 2;
                        else oi = (Lf > Rf) - (Lf < Rf);
                        if (strcmp(op, "==") == 0) folded = val_bool(oi == 0);
                        else if (strcmp(op, "!=") == 0) folded = val_bool(oi != 0);
                        else if (strcmp(op, "<|") == 0) folded = val_bool(oi == -1);
                        else if (strcmp(op, "|>") == 0) folded = val_bool(oi == 1);
                        else if (strcmp(op, "<=") == 0) folded = val_bool(oi == -1 || oi == 0);
                        else folded = val_bool(oi == 1 || oi == 0);
                        emit_const(c, folded, line);
                        return;
                    } else {
                        BloomValue folded = val_none();
                        if (strcmp(op, "+") == 0) {
                            folded = both_int ? val_int(ires) : val_float(Lf + Rf);
                        } else if (strcmp(op, "-") == 0) {
                            folded = both_int ? val_int(ires) : val_float(Lf - Rf);
                        } else if (strcmp(op, "*") == 0) {
                            folded = both_int ? val_int(ires) : val_float(Lf * Rf);
                        } else if (strcmp(op, "/") == 0) {
                            folded = both_int ? val_int(ires) : val_float(Lf / Rf);
                        } else if (strcmp(op, "%") == 0) {
                            folded = val_int(ires);
                        } else {
                            /* Not foldable under this optimization list. */
                            folded.type = VAL_NONE;
                            /* fallthrough to normal compilation */
                            goto no_fold_numeric;
                        }
                        emit_const(c, folded, line);
                        return;
                    }
                }
            }

            no_fold_numeric: ;
            compile_node(c, node->children[0]);
            compile_node(c, node->children[1]);

            if      (strcmp(op, "+")  == 0) emit1(c, OP_ADD, line);
            else if (strcmp(op, "-")  == 0) emit1(c, OP_SUB, line);
            else if (strcmp(op, "*")  == 0) emit1(c, OP_MUL, line);
            else if (strcmp(op, "/")  == 0) emit1(c, OP_DIV, line);
            else if (strcmp(op, "%")  == 0) emit1(c, OP_MOD, line);
            else if (strcmp(op, "==") == 0) emit1(c, OP_EQ,  line);
            else if (strcmp(op, "!=") == 0) emit1(c, OP_NEQ, line);
            else if (strcmp(op, "in") == 0) emit1(c, OP_IN,  line);
            else if (strcmp(op, "??") == 0) emit1(c, OP_NULLISH, line);
            else if (strcmp(op, "<|") == 0) emit1(c, OP_LT,  line);
            else if (strcmp(op, "|>") == 0) emit1(c, OP_GT,  line);
            else if (strcmp(op, "<=") == 0) emit1(c, OP_LTE, line);
            else if (strcmp(op, ">=") == 0) emit1(c, OP_GTE, line);
            else error_runtime(NULL, line, 0, "unknown binary operator");
}

/* ── Helper: compile block as anonymous function for pulse ──────────────── */
static int compile_anon_function(Compiler *c, ASTNode *block, int line) {
    Chunk *volatile fn_chunk = NULL;
    int volatile fn_owns = 1;
    ErrorGuard fn_guard;
    error_guard_push(&fn_guard);
    if (setjmp(fn_guard.jmp) != 0) {
        if (fn_owns && fn_chunk) chunk_release((Chunk *)fn_chunk);
        error_guard_pop(&fn_guard);
        error_rethrow();
    }

    fn_chunk = (Chunk *)bx_calloc(1, sizeof(Chunk));
    chunk_init(fn_chunk);
    fn_chunk->refcount = 1;

    /* Save current compiler state */
    Chunk *saved_chunk = c->chunk;
    int saved_break_count = c->break_count;
    int saved_continue_count = c->continue_count;
    int saved_in_function = c->in_function;
    int saved_break_jumps[MAX_BREAK_JUMPS];
    int saved_continue_jumps[MAX_BREAK_JUMPS];
    if (saved_break_count > 0)
        memcpy(saved_break_jumps, c->break_jumps, sizeof(int) * (size_t)saved_break_count);
    if (saved_continue_count > 0)
        memcpy(saved_continue_jumps, c->continue_jumps, sizeof(int) * (size_t)saved_continue_count);

    /* Switch to function chunk */
    c->chunk = fn_chunk;
    c->break_count = 0;
    c->continue_count = 0;
    c->in_function = 1;

    /* pulse bodies run as an anonymous function in a fresh call env */
    SymScope *saved_fn_base = c->sym_fn_base;
    sym_enter_function(c);

    /* Compile the block body */
    compile_block_node(c, block);

    sym_leave_function(c);
    c->sym_fn_base = saved_fn_base;

    /* Ensure function returns a value */
    if (fn_chunk->count == 0 || fn_chunk->code[fn_chunk->count - 1] != OP_RETURN) {
        emit1(c, OP_NONE, line);  /* Default return none if no explicit return */
        emit1(c, OP_RETURN, line);
    }

    /* Restore compiler state */
    c->chunk = saved_chunk;
    c->break_count = saved_break_count;
    c->continue_count = saved_continue_count;
    if (saved_break_count > 0)
        memcpy(c->break_jumps, saved_break_jumps, sizeof(int) * (size_t)saved_break_count);
    if (saved_continue_count > 0)
        memcpy(c->continue_jumps, saved_continue_jumps, sizeof(int) * (size_t)saved_continue_count);
    c->in_function = saved_in_function;

    /* Create function value */
    BloomValue fn_val;
    fn_val.type = VAL_FUNC;
    fn_val.func.name = NULL;  /* Anonymous */
    fn_val.func.meta.doc = NULL;
    fn_val.func.pcount = 0;  /* No parameters */
    fn_val.func.min_args = 0;
    fn_val.func.param_names = NULL;
    fn_val.func.body = NULL;
    fn_val.func.chunk = fn_chunk;

    /* Add to constant pool and return index. Ownership transfers to the
       constant pool (or is dropped by add_const_checked on failure). */
    fn_owns = 0;
    int idx = add_const_checked(c, fn_val, line);
    error_guard_pop(&fn_guard);
    return idx;
}

/* ── Gate 3b/3c: foreign declaration table helpers ─────────────────────── */

static int vm_ffi_scalar_type(const char *t) {
    return t && (strcmp(t, "int32") == 0 || strcmp(t, "int64") == 0 ||
                 strcmp(t, "float32") == 0 || strcmp(t, "float64") == 0 ||
                 strcmp(t, "bool") == 0);
}

static ASTNode *vm_ffi_find_decl(ASTNode **nodes, int n, const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < n; i++)
        if (nodes[i] && nodes[i]->str_val && strcmp(nodes[i]->str_val, name) == 0)
            return nodes[i];
    return NULL;
}

/* Split an optionally mode-prefixed parameter type into mode + base.
   Returns 1 if a struct name was matched (valid mode), 2 for a callback name
   (no mode allowed), 0 otherwise. */
static int vm_ffi_decl_param_kind(const char *pt, ASTNode **structs, int nstructs,
                                  ASTNode **callbacks, int ncallbacks, int *line_out) {
    char words[3][64];
    int nw = 0;
    const char *p = pt ? pt : "";
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *st = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - st);
        if (nw >= 3 || len == 0 || len >= sizeof(words[0])) return 0;
        memcpy(words[nw], st, len);
        words[nw][len] = '\0';
        nw++;
    }
    if (nw == 0) return 0;
    const char *base = NULL;
    int mode_in = 0, mode_out = 0, mode_cons = 0;
    if (nw == 1) base = words[0];
    else if (nw == 2) {
        if (strcmp(words[0], "in") == 0) { mode_in = 1; base = words[1]; }
        else if (strcmp(words[0], "out") == 0) { mode_out = 1; base = words[1]; }
        else if (strcmp(words[1], "consumes") == 0) { mode_cons = 1; base = words[0]; }
        else return 0;
    } else if (nw == 3 && strcmp(words[0], "out") == 0 &&
               strcmp(words[2], "consumes") == 0) {
        mode_out = mode_cons = 1; base = words[1];
    } else return 0;
    (void)line_out;
    if (vm_ffi_find_decl(structs, nstructs, base)) {
        if (mode_cons) return -1;   /* consumes is only for handles */
        return 1;
    }
    if (vm_ffi_find_decl(callbacks, ncallbacks, base)) {
        if (mode_in || mode_out || mode_cons) return -2;
        return 2;
    }
    return 0;
}

/* ── Compile a single expression or statement ────────────────────────────── */

static void compile_node(Compiler *c, ASTNode *node) {
    if (!node) { emit1(c, OP_NONE, 0); return; }
    if (c->compile_depth >= MAX_COMPILE_DEPTH)
        error_compile(node->line, 0,
                      "expression or block nesting too deep: max %d",
                      MAX_COMPILE_DEPTH);
    int saved_col = c->cur_col;
    if (node->col > 0) c->cur_col = node->col;
    c->compile_depth++;
    compile_node_inner(c, node);
    c->compile_depth--;
    c->cur_col = saved_col;
}

/* Compile one statement of a block whose value is discarded.  Returns 1
   when the statement omitted its trailing NONE (so the caller emits no POP),
   0 when a value was left on the stack for the caller to POP. */
static int compile_block_stmt(Compiler *c, ASTNode *st) {
    int saved_discard = c->discard_stmt;
    int saved_depth   = c->stmt_depth;
    int saved_omitted = c->stmt_omitted;
    c->discard_stmt = 1;
    c->stmt_depth   = c->compile_depth + 1;
    c->stmt_omitted = 0;
    compile_node(c, st);
    int omitted = c->stmt_omitted;
    c->discard_stmt = saved_discard;
    c->stmt_depth   = saved_depth;
    c->stmt_omitted = saved_omitted;
    return omitted;
}

static void compile_node_inner(Compiler *c, ASTNode *node) {
    int line = node->line;
    Chunk *ck = c->chunk;

    switch (node->type) {

        /* ── Literals ── */
        case NODE_INT_LIT:
            emit_const(c, val_int(node->int_val), line);
            break;
        case NODE_FLOAT_LIT:
            emit_const(c, val_float(node->float_val), line);
            break;
        case NODE_STRING_LIT: {
            BloomValue sv;
            sv.type = VAL_STR;
            sv.s = (char *)str_intern(node->str_val);
            int idx = add_const_checked(c, sv, line);
            emit_const_ref(c, idx, line);
            break;
        }

        case NODE_FSTRING: {
            const char *volatile tmpl = node->str_val;
            /* Start with empty string "" as base */
            BloomValue empty;
            empty.type = VAL_STR;
            empty.s = bx_str_alloc(0);
            int idx = add_const_checked(c, empty, line);
            emit_const_ref(c, idx, line);

            const char *p = tmpl;
            while (*p) {
                if (*p == '{') {
                    const char *end = strchr(p, '}');
                    if (!end)
                        error_compile(line, 0,
                                      "unterminated f-string interpolation: missing '}'");
                    size_t elen = end - p - 1;
                    char *volatile expr_src = NULL;
                    Lexer *volatile el = NULL;
                    Parser *volatile ep = NULL;
                    ASTNode *volatile enode = NULL;
                    ErrorGuard expr_guard;
                    error_guard_push(&expr_guard);
                    if (setjmp(expr_guard.jmp) != 0) {
                        if (enode) ast_free((ASTNode *)enode);
                        if (ep) parser_free((Parser *)ep);
                        if (el) lexer_free((Lexer *)el);
                        bx_free((void *)expr_src);
                        error_guard_pop(&expr_guard);
                        error_rethrow();
                    }
                    expr_src = (char *)bx_malloc(elen + 1);
                    memcpy((char *)expr_src, p + 1, elen);
                    expr_src[elen] = '\0';

                    el = lexer_new((const char *)expr_src);
                    ep = parser_new((Lexer *)el);
                    enode = parse_expr_public((Parser *)ep);
                    compile_node(c, (ASTNode *)enode);
                    emit1(c, OP_STR_CONV, line);
                    emit1(c, OP_ADD, line);

                    ast_free((ASTNode *)enode);
                    enode = NULL;
                    parser_free((Parser *)ep);
                    ep = NULL;
                    lexer_free((Lexer *)el);
                    el = NULL;
                    bx_free((void *)expr_src);
                    expr_src = NULL;
                    error_guard_pop(&expr_guard);
                    p = end + 1;
                } else {
                    /* Literal segment */
                    size_t seg_len = 0;
                    const char *seg_start = p;
                    while (*p && *p != '{') {
                        seg_len++;
                        p++;
                    }
                    BloomValue lit;
                    lit.type = VAL_STR;
                    lit.s = bx_str_alloc(seg_len);
                    memcpy(lit.s, seg_start, seg_len);
                    int lit_idx = add_const_checked(c, lit, line);
                    emit_const_ref(c, lit_idx, line);
                    emit1(c, OP_ADD, line);
                }
            }
            break;
        }

        case NODE_BOOL_LIT:
            emit1(c, node->bool_val ? OP_TRUE : OP_FALSE, line);
            break;
        case NODE_NONE_LIT:
            emit1(c, OP_NONE, line);
            break;

        /* ── Identifier ── */
        case NODE_IDENTIFIER:
            compile_dotted_identifier(c, node->str_val, line);
            break;

        /* ── List literal ── */
        case NODE_LIST:
            check_count_u8(node->child_count, "list elements", line);
            for (int i = 0; i < node->child_count; i++)
                compile_node(c, node->children[i]);
            emit2(c, OP_MAKE_LIST, (uint8_t)node->child_count, line);
            break;
        case NODE_MAP_LIT: {
            int pair_count = node->child_count / 2;
            check_count_u8(pair_count, "map pairs", line);
            for (int i = 0; i < node->child_count; i++)
                compile_node(c, node->children[i]); /* key, val, key, val */
            emit2(c, OP_MAKE_MAP, (uint8_t)pair_count, line);
            break;
        }

        /* ── Index read ── */
        case NODE_INDEX:
            if (node->children[0]->type == NODE_IDENTIFIER) {
                const char *objname = node->children[0]->str_val;
                int sdepth = 0, sordinal = 0;
#if BLOOMX_SLOT_FASTPATH
                int sres = sym_check_use(c, objname, line, &sdepth, &sordinal);
#else
                sym_check_use(c, objname, line, &sdepth, &sordinal);
#endif
                compile_node(c, node->children[1]);  /* idx */
                int obj_name_idx = add_name_checked(c, objname, line);
#if BLOOMX_SLOT_FASTPATH
                if (sres == SYM_SLOT) {
                    emit4(c, OP_GET_INDEX_SLOT, (uint8_t)sdepth,
                          (uint8_t)sordinal, (uint8_t)obj_name_idx, line);
                } else
#endif
                emit2(c, OP_GET_INDEX_VAR, (uint8_t)obj_name_idx, line);
            } else {
                compile_node(c, node->children[0]);  /* obj */
                compile_node(c, node->children[1]);  /* idx */
                emit1(c, OP_GET_INDEX, line);
            }
            break;

        /* ── Index write  obj[idx] = val ── */
        case NODE_INDEX_ASSIGN: {
            if (node->children[0]->type == NODE_IDENTIFIER) {
                /* Simple target: var[idx] = val */
                const char *varname = node->children[0]->str_val;
                var_use(c, varname, line);
                compile_node(c, node->children[2]);  /* value */
                compile_node(c, node->children[1]);  /* index */
                int varname_idx = add_name_checked(c, varname, line);
                emit2(c, OP_INDEX_ASSIGN, (uint8_t)varname_idx, line);
                emit_stmt_none(c, line);  /* index-assign produces none */
                break;
            }
            /* Nested target (a[i][j] = v, m["k"][i] = v) or a computed root
               (f()[i] = v).  Flatten the chain of NODE_INDEX nodes down to the
               root; the innermost index is evaluated first so the outermost
               index ends up on top of the stack, right under the value. */
            enum { BX_MAX_ASSIGN_DEPTH = 16 };
            ASTNode *levels[BX_MAX_ASSIGN_DEPTH];   /* outer → inner */
            int depth = 0;
            levels[depth++] = node;                 /* this node's children[1] is the outer index */
            ASTNode *base = node->children[0];
            while (base && base->type == NODE_INDEX) {
                if (depth >= BX_MAX_ASSIGN_DEPTH)
                    error_compile(line, 0, "index assignment target is nested too deeply");
                levels[depth++] = base;
                base = base->children[0];
            }
            if (!base)
                error_compile(line, 0, "invalid index assignment target");
            int base_is_var = (base->type == NODE_IDENTIFIER);
            if (!base_is_var) compile_node(c, base);   /* computed root (temporary) */
            else var_use(c, base->str_val, line);
            for (int k = depth - 1; k >= 0; k--)       /* inner index first */
                compile_node(c, levels[k]->children[1]);
            compile_node(c, node->children[2]);        /* value on top */
            if (base_is_var) {
                int varname_idx = add_name_checked(c, base->str_val, line);
                emit3(c, OP_INDEX_ASSIGN_PATH, (uint8_t)varname_idx, (uint8_t)depth, line);
            } else {
                emit2(c, OP_INDEX_ASSIGN_PATH_STACK, (uint8_t)depth, line);
            }
            emit_stmt_none(c, line);  /* index-assign produces none */
            break;
        }

        /* ── Binary ops ── */
        case NODE_BINARY_OP: {
            int jit_fb = compile_jit_try(c, node, line);
            int saved_suppress = c->jit_suppress;
            c->jit_suppress = 1;   /* nested subexpressions stay in the fallback */
            compile_binary_normal(c, node, line);
            c->jit_suppress = saved_suppress;
            if (jit_fb >= 0) patch_jmp(c, jit_fb);
            break;
        }

        /* ── Unary ops ── */
        case NODE_UNARY_OP:
            {
                ASTNode *A = node->children[0];
                if (strcmp(node->str_val, "&") == 0)
                    error_compile(line, 0, "'&' is only allowed as a call argument");
                if (strcmp(node->str_val, "-") == 0 &&
                    (A->type == NODE_INT_LIT || A->type == NODE_FLOAT_LIT)) {
                    BloomValue folded = (A->type == NODE_INT_LIT)
                        ? val_int(-A->int_val)
                        : val_float(-A->float_val);
                    emit_const(c, folded, line);
                    break;
                }
                int jit_fb = (strcmp(node->str_val, "not") == 0)
                           ? compile_jit_try(c, node, line) : -1;
                int saved_unary_suppress = c->jit_suppress;
                c->jit_suppress = 1;
                compile_node(c, node->children[0]);
                c->jit_suppress = saved_unary_suppress;
                if (strcmp(node->str_val, "-") == 0)   emit1(c, OP_NEG, line);
                else if (strcmp(node->str_val, "not") == 0) emit1(c, OP_NOT, line);
                else error_runtime(NULL, line, 0, "unknown unary operator");
                if (jit_fb >= 0) patch_jmp(c, jit_fb);
                break;
            }

        /* ── let ── */
        case NODE_LET:
            compile_node(c, node->children[0]);
            emit_define(c, node->str_val, line);
            emit_stmt_none(c, line);  /* let produces none */
            break;

        /* ── assign ── */
        case NODE_ASSIGN: {
            ASTNode *rhs = node->children[0];
            /* `s = s + R`: OP_APPEND lets the VM append into s's string
               buffer in place when nothing else shares it (amortized O(1)
               per append instead of copying the whole prefix).  Everything
               else is unchanged: the old value of s is read first, R is
               evaluated next, and when in-place append does not apply the
               opcode behaves exactly like OP_ADD + assignment. */
            if (rhs && rhs->type == NODE_BINARY_OP && rhs->str_val &&
                strcmp(rhs->str_val, "+") == 0 && rhs->child_count >= 2 &&
                rhs->children[0] && rhs->children[0]->type == NODE_IDENTIFIER &&
                strcmp(rhs->children[0]->str_val, node->str_val) == 0) {
                int jit_fb = compile_jit_try(c, rhs, line);
                int saved_suppress = c->jit_suppress;
                c->jit_suppress = 1;
                compile_node(c, rhs->children[0]);   /* old value of s */
                compile_node(c, rhs->children[1]);   /* R */
                /* The append stands in for the `+`, so runtime errors raised
                   by OP_APPEND (overflow, type mismatch) carry the `+`
                   operator's column, exactly like a plain OP_ADD and like
                   the native JIT's error for the same node. */
                int saved_col = c->cur_col;
                if (rhs->col > 0) c->cur_col = rhs->col;
                emit_append(c, node->str_val, line); /* pushes the new value */
                c->cur_col = saved_col;
                c->jit_suppress = saved_suppress;
                if (jit_fb >= 0) patch_jmp(c, jit_fb);
                emit_set(c, node->str_val, line);
                emit_stmt_none(c, line);
                break;
            }
            compile_node(c, node->children[0]);
            emit_set(c, node->str_val, line);
            emit_stmt_none(c, line);
            break;
        }

        case NODE_LETX:
            compile_node(c, node->children[0]);
            emit_define(c, node->str_val, line);
            emit_stmt_none(c, line);
            break;

        /* ── return (<~) ── */
        case NODE_RETURN:
            if (!c->in_function) {
                error_compile(line, 0, "return outside function");
            }
            compile_node(c, node->children[0]);
            emit1(c, OP_RETURN, line);
            break;

        /* ── exit (</>) ── */
        case NODE_EXIT:
            emit_const(c, val_int(0), line);
            emit1(c, OP_EXIT, line);
            break;

        /* ── Foreign declaration (bridge modules only) ── */
        case NODE_FOREIGN: {
            if (c->in_function || c->scope_depth != 0)
                error_compile(line, 0, "foreign declarations must be at top level");
            if (c->allow_foreign == 0)
                error_compile(line, 0,
                    "foreign declarations are not allowed in eval() or the REPL "
                    "(use a script or bridge module)");
            if (c->allow_foreign == 2)
                error_compile(line, 0,
                    "foreign declarations are not allowed: the embedded instance "
                    "was not granted BX_CAP_FFI");
            const char *lib = node->str_val ? node->str_val : "";

            /* Gate 3b/3c: collect struct/callback declarations first; they
               form the signature's declaration table and are visible to
               every function in the same foreign block. */
            ASTNode *structs[FFI_MAX_STRUCTS];
            ASTNode *callbacks[FFI_MAX_CALLBACKS];
            int nstructs = 0, ncallbacks = 0;
            char decl[2048];
            size_t dlen = 0;
            decl[0] = '\0';
            for (int fi = 0; fi < node->child_count; fi++) {
                ASTNode *dn = node->children[fi];
                if (dn->type != NODE_STRUCT && dn->type != NODE_CALLBACK) continue;
                const char *dname = dn->str_val ? dn->str_val : "?";
                if (dn->type == NODE_STRUCT) {
                    if (nstructs >= FFI_MAX_STRUCTS)
                        error_compile(dn->line, 0,
                            "too many struct declarations in foreign block (max %d)",
                            FFI_MAX_STRUCTS);
                    if (vm_ffi_find_decl(structs, nstructs, dname) ||
                        vm_ffi_find_decl(callbacks, ncallbacks, dname))
                        error_compile(dn->line, 0, "duplicate type declaration '%s'", dname);
                    if (dn->param_count < 1 || dn->param_count > FFI_MAX_FIELDS)
                        error_compile(dn->line, 0,
                            "struct '%s': must have 1..%d fields", dname, FFI_MAX_FIELDS);
                    int w = snprintf(decl + dlen, sizeof(decl) - dlen, "%sS,%s",
                                     dlen ? ";" : "", dname);
                    if (w < 0 || (size_t)w >= sizeof(decl) - dlen)
                        error_compile(dn->line, 0, "foreign declaration table too long");
                    dlen += (size_t)w;
                    for (int k = 0; k < dn->param_count; k++) {
                        const char *ft = dn->param_types ? dn->param_types[k] : NULL;
                        if (!vm_ffi_scalar_type(ft))
                            error_compile(dn->line, 0,
                                "struct '%s': field '%s' has invalid type '%s' "
                                "(valid: int32, int64, float32, float64, bool)",
                                dname, dn->param_names[k], ft ? ft : "?");
                        w = snprintf(decl + dlen, sizeof(decl) - dlen, ",%s:%s",
                                     dn->param_names[k], ft);
                        if (w < 0 || (size_t)w >= sizeof(decl) - dlen)
                            error_compile(dn->line, 0, "foreign declaration table too long");
                        dlen += (size_t)w;
                    }
                    structs[nstructs++] = dn;
                } else {
                    if (ncallbacks >= FFI_MAX_CALLBACKS)
                        error_compile(dn->line, 0,
                            "too many callback declarations in foreign block (max %d)",
                            FFI_MAX_CALLBACKS);
                    if (vm_ffi_find_decl(structs, nstructs, dname) ||
                        vm_ffi_find_decl(callbacks, ncallbacks, dname))
                        error_compile(dn->line, 0, "duplicate type declaration '%s'", dname);
                    if (dn->param_count > FFI_MAX_ARGS)
                        error_compile(dn->line, 0,
                            "callback '%s': at most %d parameters are supported",
                            dname, FFI_MAX_ARGS);
                    int w = snprintf(decl + dlen, sizeof(decl) - dlen, "%sC,%s",
                                     dlen ? ";" : "", dname);
                    if (w < 0 || (size_t)w >= sizeof(decl) - dlen)
                        error_compile(dn->line, 0, "foreign declaration table too long");
                    dlen += (size_t)w;
                    for (int k = 0; k < dn->param_count; k++) {
                        const char *at = dn->param_types ? dn->param_types[k] : NULL;
                        if (!vm_ffi_scalar_type(at))
                            error_compile(dn->line, 0,
                                "callback '%s': parameter %d has invalid type '%s' "
                                "(valid: int32, int64, float32, float64, bool)",
                                dname, k + 1, at ? at : "?");
                        w = snprintf(decl + dlen, sizeof(decl) - dlen, ",%s", at);
                        if (w < 0 || (size_t)w >= sizeof(decl) - dlen)
                            error_compile(dn->line, 0, "foreign declaration table too long");
                        dlen += (size_t)w;
                    }
                    const char *crt = dn->return_type;
                    if (!crt || (strcmp(crt, "none") != 0 && !vm_ffi_scalar_type(crt)))
                        error_compile(dn->line, 0,
                            "callback '%s': invalid return type '%s' "
                            "(valid: int32, int64, float32, float64, bool, none)",
                            dname, crt ? crt : "?");
                    w = snprintf(decl + dlen, sizeof(decl) - dlen, "->%s", crt);
                    if (w < 0 || (size_t)w >= sizeof(decl) - dlen)
                        error_compile(dn->line, 0, "foreign declaration table too long");
                    dlen += (size_t)w;
                    callbacks[ncallbacks++] = dn;
                }
            }

            for (int fi = 0; fi < node->child_count; fi++) {
                ASTNode *fn = node->children[fi];
                if (fn->type == NODE_STRUCT || fn->type == NODE_CALLBACK) continue;
                const char *fname = fn->str_val ? fn->str_val : "?";
                if (fn->type != NODE_FUNC)
                    error_compile(line, 0, "malformed foreign declaration");
                if (fn->param_count > FFI_MAX_ARGS)
                    error_compile(fn->line, 0,
                        "foreign function '%s': at most %d parameters are supported",
                        fname, FFI_MAX_ARGS);
                for (int pi = 0; pi < fn->param_count; pi++) {
                    if (fn->param_defaults && fn->param_defaults[pi])
                        error_compile(fn->line, 0,
                            "foreign function '%s': default values are not allowed", fname);
                }
                for (int pi = 0; pi < fi; pi++) {
                    ASTNode *o = node->children[pi];
                    if (o->type != NODE_FUNC) continue;
                    const char *other = o->str_val;
                    if (other && strcmp(other, fname) == 0)
                        error_compile(fn->line, 0,
                            "duplicate foreign function '%s'", fname);
                }
                if (vm_ffi_find_decl(structs, nstructs, fname) ||
                    vm_ffi_find_decl(callbacks, ncallbacks, fname))
                    error_compile(fn->line, 0,
                        "foreign function '%s' conflicts with a type declaration", fname);
                char sig[4096];
                size_t slen = 0;
                sig[0] = '\0';
                if (dlen) {
                    if (dlen + 1 >= sizeof(sig))
                        error_compile(fn->line, 0, "foreign signature too long");
                    memcpy(sig, decl, dlen);
                    slen = dlen;
                    sig[slen++] = '|';
                    sig[slen] = '\0';
                }
                for (int pi = 0; pi < fn->param_count; pi++) {
                    const char *pt = fn->param_types ? fn->param_types[pi] : NULL;
                    int bt = -1, bf = 0;
                    int prc = ffi_param_parse(pt, &bt, &bf);
                    if (prc == 1)
                        error_compile(fn->line, 0,
                            "foreign function '%s': 'out' is only valid on int32, int64, float32, float64, bool or handle parameters",
                            fname);
                    if (prc == 2)
                        error_compile(fn->line, 0,
                            "foreign function '%s': 'consumes' is only valid on a 'handle' parameter",
                            fname);
                    if (prc == 4)
                        error_compile(fn->line, 0,
                            "foreign function '%s': 'in' is only valid on int32, int64, float32, float64 parameters",
                            fname);
                    if (prc != 0) {
                        int kind = vm_ffi_decl_param_kind(pt, structs, nstructs,
                                                          callbacks, ncallbacks, NULL);
                        if (kind == 0)
                            error_compile(fn->line, 0,
                                "foreign function '%s': invalid parameter type '%s' (valid: int32, int64, float32, float64, bool, str, handle; out <type>; in <type>; handle consumes)",
                                fname, pt ? pt : "?");
                        if (kind == -1)
                            error_compile(fn->line, 0,
                                "foreign function '%s': 'consumes' is only valid on a 'handle' parameter",
                                fname);
                        if (kind == -2)
                            error_compile(fn->line, 0,
                                "foreign function '%s': a callback parameter cannot have a mode qualifier",
                                fname);
                    }
                    int w = snprintf(sig + slen, sizeof(sig) - slen, "%s%s",
                                     pi ? "," : "", pt ? pt : "");
                    if (w < 0 || (size_t)w >= sizeof(sig) - slen)
                        error_compile(fn->line, 0, "foreign signature too long");
                    slen += (size_t)w;
                }
                const char *rt = fn->return_type;
                if (rt && strcmp(rt, "void") == 0)
                    error_compile(fn->line, 0,
                        "foreign function '%s': 'void' is not a valid return type; use 'none' for a C function that returns nothing",
                        fname);
                int rt_ok = (rt && ffi_type_allowed(rt, 1));
                if (!rt_ok && rt) {
                    if (vm_ffi_find_decl(structs, nstructs, rt)) rt_ok = 1;
                    else if (vm_ffi_find_decl(callbacks, ncallbacks, rt))
                        error_compile(fn->line, 0,
                            "foreign function '%s': returning a callback is not supported",
                            fname);
                }
                if (!rt_ok)
                    error_compile(fn->line, 0,
                        "foreign function '%s': invalid return type '%s' (valid: int32, int64, float32, float64, bool, str, handle, none)",
                        fname, rt ? rt : "?");
                {
                    int w = snprintf(sig + slen, sizeof(sig) - slen, "->%s", rt);
                    if (w < 0 || (size_t)w >= sizeof(sig) - slen)
                        error_compile(fn->line, 0, "foreign signature too long");
                }

                int lib_idx = const_u8_checked(c, val_str(lib), "foreign declaration", fn->line);
                int fn_idx  = const_u8_checked(c, val_str(fname), "foreign declaration", fn->line);
                int sig_idx = const_u8_checked(c, val_str(sig), "foreign declaration", fn->line);
                emit4(c, OP_FOREIGN_FUNC, (uint8_t)lib_idx, (uint8_t)fn_idx,
                      (uint8_t)sig_idx, fn->line);
                sym_declare(c, fname);
                emit_define_raw(c, fname, fn->line);
                emit_stmt_none(c, fn->line);
            }
            break;
        }

        /* ── Function definition ── */
        case NODE_FUNC: {
            Chunk *volatile fn_chunk = NULL;
            char *volatile fn_name = NULL;
            ASTNode *volatile fn_ast = NULL;
            char **volatile fn_pnames = NULL;
            int volatile fn_owns = 1;
            ErrorGuard fn_guard;
            error_guard_push(&fn_guard);
            if (setjmp(fn_guard.jmp) != 0) {
                if (fn_owns) {
                    if (fn_name) bx_free((void *)fn_name);
                    if (fn_pnames) {
                        for (int pi = 0; pi < node->param_count; pi++)
                            bx_free(fn_pnames[pi]);
                        bx_free((void *)fn_pnames);
                    }
                    if (fn_chunk) chunk_release((Chunk *)fn_chunk);
                }
                error_guard_pop(&fn_guard);
                error_rethrow();
            }

            /* Compile body into a separate Chunk */
            fn_chunk = (Chunk *)bx_calloc(1, sizeof(Chunk));
            chunk_init(fn_chunk);
            fn_chunk->refcount = 1;
            /* Item 9b: keep a deep copy of the definition with the function's
               chunk (fn.func.body) so the loop JIT can inline a pure callee
               from its AST at run time; the clone is owned by the chunk and
               freed in chunk_destroy. */
            fn_ast = ast_clone(node);
            if (!fn_ast) error_compile(line, 0, "out of memory");
            fn_chunk->func_ast = (void *)fn_ast;

            Compiler fn_c;
            memset(&fn_c, 0, sizeof(fn_c));
            fn_c.chunk       = fn_chunk;
            fn_c.loop_depth  = 0;
            fn_c.in_function = 1;
            fn_c.sym_state   = c->sym_state;
            fn_c.sym_slots   = c->sym_slots;
            fn_c.sym         = c->sym;          /* enclosing scope: captures */

            /* The function's own name is declared in the enclosing scope
               before its body is compiled, so the body may call itself; the
               body sees it as an outer (capture) binding and uses the name
               path, exactly like any other captured variable. */
            if (node->str_val) sym_declare(c, node->str_val);
            sym_enter_function(&fn_c);

            /* Register parameter names; caller binds provided args (OP_CALL).
               A default expression is compiled before its own parameter is
               declared, so it can use earlier parameters but not itself. */
            int min_args = node->param_count;
            for (int i = 0; i < node->param_count; i++) {
                int nidx = add_name_checked(&fn_c, node->param_names[i], line);
                if (node->param_defaults && node->param_defaults[i]) {
                    if (min_args == node->param_count) min_args = i;
                    /* Evaluate default only when the argument was omitted. */
                    emit2(&fn_c, OP_IS_SET_LOCAL, (uint8_t)nidx, line);
                    int skip = emit_jmp(&fn_c, OP_JMP_TRUE, line);
                    sym_declare(&fn_c, node->param_names[i]);
                    compile_node(&fn_c, node->param_defaults[i]);
                    emit_define_raw(&fn_c, node->param_names[i], line);
                    patch_jmp(&fn_c, skip);
                } else {
                    sym_declare(&fn_c, node->param_names[i]);
                }
            }

            /* SJIT function site.  With BLOOMX_SJIT=1 the chunk owns a site
               descriptor and the body starts with OP_SJIT_FUNC carrying its
               index; with only BLOOMX_SJIT_MARK=1 the legacy idx 0xFF marker
               is emitted (Stage 0 behaviour, always declines). */
            int sjit_func_mark = -1;
            if (sjit_enabled() && !c->jit_suppress && !g_bx_limit_flag) {
                /* SJIT Stage 6a: compile-time ownership.  If JIT's function
                   runner cannot take this body's shape (or the native fast
                   path is compiled out), the compiler already knows JIT
                   would only decline every call, so the chunk is stamped
                   `func_jit_declined` (OP_CALL skips the JIT probe; the call
                   goes to SJIT if a site exists, else straight to the VM)
                   and an existing SJIT site is stamped SJIT-owned for
                   --debug.  Bodies JIT can take keep today's order (JIT
                   first, SJIT as fallback).  With SJIT disabled nothing is
                   stamped, so the pre-SJIT path is untouched. */
#if BLOOMX_JIT_FASTPATH
                int jit_can = g_bx_jit_fastpath &&
                              jit_func_shape_supported((const ASTNode *)fn_ast);
#else
                int jit_can = 0;
#endif
                fn_chunk->func_jit_declined = !jit_can;
                void *site = sjit_site_new_func((ASTNode *)fn_ast);
                if (site) {
                    if (!jit_can) sjit_site_set_owned(site);
                    int sidx = chunk_add_sjit_site(fn_chunk, site);
                    if (sidx >= 0) {
                        fn_chunk->sjit_func_site = sidx;
                        chunk_emit_col(fn_chunk, OP_SJIT_FUNC, line, c->cur_col);
                        chunk_emit_col(fn_chunk, (uint8_t)sidx, line, c->cur_col);
                        chunk_emit_col(fn_chunk, 0xFF, line, c->cur_col);
                        chunk_emit_col(fn_chunk, 0xFF, line, c->cur_col);
                        sjit_func_mark = fn_chunk->count - 2;
                    } else {
                        sjit_site_free(site);
                    }
                }
            } else if (sjit_mark_enabled()) {
                chunk_emit_col(fn_chunk, OP_SJIT_FUNC, line, c->cur_col);
                chunk_emit_col(fn_chunk, 0xFF, line, c->cur_col);
                chunk_emit_col(fn_chunk, 0xFF, line, c->cur_col);
                chunk_emit_col(fn_chunk, 0xFF, line, c->cur_col);
                sjit_func_mark = fn_chunk->count - 2;
            }
            compile_block_node(&fn_c, node->children[0]);
            emit1(&fn_c, OP_RETURN_NONE, line);  /* implicit return none */
            if (sjit_func_mark >= 0) {
                int offset = fn_chunk->count - sjit_func_mark - 2;
                fn_chunk->code[sjit_func_mark]     = (uint8_t)((offset >> 8) & 0xFF);
                fn_chunk->code[sjit_func_mark + 1] = (uint8_t)(offset & 0xFF);
            }
            sym_leave_function(&fn_c);
            sym_sync(c);

            /* Create the VAL_FUNC constant */
            BloomValue fn;
            fn.type            = VAL_FUNC;
            fn.func.pcount     = node->param_count;
            fn.func.min_args   = min_args;
            fn.func.body       = (ASTNode *)fn_ast;   /* item 9b: owned by fn_chunk */
            fn.func.chunk      = fn_chunk;
            fn_name = node->str_val ? bx_strdup(node->str_val) : NULL;
            fn.func.name       = fn_name;
            fn.func.meta.doc    = NULL;
            fn.func.closure_env = NULL;
            fn.func.closure_weak = 0;
            if (node->param_count > 0) {
                fn_pnames = (char **)bx_malloc((size_t)node->param_count * sizeof(char *));
                for (int i = 0; i < node->param_count; i++) {
                    size_t plen = strlen(node->param_names[i]);
                    fn_pnames[i] = (char *)bx_malloc(plen + 1);
                    memcpy(fn_pnames[i], node->param_names[i], plen + 1);
                }
            }
            fn.func.param_names = fn_pnames;

            /* The chunk owns the immutable display metadata; clones of this
               function value share the strings and just retain the chunk. */
            fn_chunk->func_name        = fn_name;
            fn_chunk->func_doc         = NULL;
            fn_chunk->func_param_names = fn_pnames;
            fn_chunk->func_pcount      = node->param_count;
            fn_name = NULL;
            fn_pnames = NULL;

            /* Ownership transfers to the constant pool (or is dropped by
               add_const_checked on failure). */
            fn_owns = 0;
            int cidx = add_const_checked(c, fn, line);
            error_guard_pop(&fn_guard);
            emit_closure_ref(c, cidx, line);
            if (node->str_val) {
                /* the name was declared before the body was compiled */
                emit_define_raw(c, node->str_val, line);
                emit_stmt_none(c, line);
            }
            break;
        }

        /* ── Function call ── */
        case NODE_CALL: {
            const char *name = node->str_val;
            int argc = node->child_count;

            /* exit([code]) — built-in alias for </>, optional integer status */
            if (strcmp(name, "exit") == 0) {
                if (argc > 1)
                    error_compile(line, 0, "exit() takes at most 1 argument");
                if (argc == 1)
                    compile_node(c, node->children[0]);
                else
                    emit_const(c, val_int(0), line);
                emit1(c, OP_EXIT, line);
                emit_stmt_none(c, line);
                break;
            }

            /* write(a, b, c...) — print args separated by spaces */
            if (strcmp(name, "write") == 0 && argc >= 0) {
                if (argc == 0) {
                    /* write() with no args prints just a newline */
                    emit_const(c, val_str(""), line);
                    emit1(c, OP_PRINT, line);
                    emit_stmt_none(c, line);
                    break;
                }
                for (int i = 0; i < argc; i++) {
                    compile_node(c, node->children[i]);
                    if (i < argc - 1) {
                        emit1(c, OP_PRINT_INLINE, line);
                        emit_const(c, val_str(" "), line);
                        emit1(c, OP_PRINT_INLINE, line);
                    } else {
                        /* final arg is printed with the single trailing newline */
                        emit1(c, OP_PRINT, line);
                    }
                }
                emit_stmt_none(c, line);
                break;
            }

            /* assert(condition, [message]) — raise runtime error if condition is falsy */
            if (strcmp(name, "assert") == 0) {
                /* A comparison condition gets the left/right values in the
                   failure message.  Each operand is evaluated exactly ONCE:
                   compile left, right, duplicate them (OP_DUP2), compare, so
                   the stack is [left, right, cond] and OP_ASSERT_CMP reports
                   left/right.  (Evaluating the operands twice would repeat
                   any side effects, e.g. assert(f() == 3) calling f twice.) */
                ASTNode *cnode = node->children[0];
                const char *cop = (cnode->type == NODE_BINARY_OP &&
                                   cnode->child_count >= 2 && cnode->str_val)
                                      ? cnode->str_val : NULL;
                uint8_t cmp_op = 0;
                if (cop) {
                    if      (strcmp(cop, "==") == 0) cmp_op = OP_EQ;
                    else if (strcmp(cop, "!=") == 0) cmp_op = OP_NEQ;
                    else if (strcmp(cop, "<|") == 0) cmp_op = OP_LT;
                    else if (strcmp(cop, "|>") == 0) cmp_op = OP_GT;
                    else if (strcmp(cop, "<=") == 0) cmp_op = OP_LTE;
                    else if (strcmp(cop, ">=") == 0) cmp_op = OP_GTE;
                }
                if (cmp_op) {
                    compile_node(c, cnode->children[0]);  /* left */
                    compile_node(c, cnode->children[1]);  /* right */
                    emit1(c, OP_DUP2, line);              /* left right left right */
                    emit1(c, cmp_op, line);               /* left right cond */
                } else {
                    compile_node(c, cnode);               /* condition */
                }

                if (argc == 2) {
                    compile_node(c, node->children[1]);
                } else {
                    BloomValue msg = val_str("assertion failed");
                    int idx = add_const_checked(c, msg, line);
                    emit_const_ref(c, idx, line);
                }

                if (cmp_op) {
                    emit1(c, OP_ASSERT_CMP, line);
                } else {
                    emit1(c, OP_ASSERT, line);
                }
                break;
            }

            /* swap(a, b) — swap values of two variables in place */
            if (strcmp(name, "swap") == 0 && argc == 2) {
                /* Get variable names from the argument nodes */
                ASTNode *arg1 = node->children[0];
                ASTNode *arg2 = node->children[1];
                if (arg1->type == NODE_IDENTIFIER && arg2->type == NODE_IDENTIFIER) {
                    var_use(c, arg1->str_val, line);
                    var_use(c, arg2->str_val, line);
                    /* Push variable names as constants */
                    BloomValue v1 = val_str(arg1->str_val);
                    int idx1 = add_const_checked(c, v1, line);
                    BloomValue v2 = val_str(arg2->str_val);
                    int idx2 = add_const_checked(c, v2, line);
                    emit_const_ref(c, idx2, line);  /* var2 name */
                    emit_const_ref(c, idx1, line);  /* var1 name */
                    emit1(c, OP_SWAP, line);
                } else {
                    error_runtime(NULL, line, 0, "swap() requires two variable names");
                }
                break;
            }

            /* read([prompt]) — read line from stdin, returns str */
            if (strcmp(name, "read") == 0) {
                if (argc == 1) {
                    compile_node(c, node->children[0]);
                } else {
                    BloomValue empty = val_str("");
                    int idx = add_const_checked(c, empty, line);
                    emit_const_ref(c, idx, line);
                }
                emit1(c, OP_READ, line);
                break;
            }

            /* type(x) — return type name as string */
            if (strcmp(name, "type") == 0 && argc == 1) {
                if (node->children[0]->type == NODE_IDENTIFIER) {
                    var_use(c, node->children[0]->str_val, line);
                    int type_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                    emit2(c, OP_TYPE_OF_VAR, (uint8_t)type_name_idx, line);
                } else {
                    compile_node(c, node->children[0]);
                    emit1(c, OP_TYPE_OF, line);
                }
                break;
            }

            /* help([topic_or_fn]) — print help */
            if (strcmp(name, "help") == 0) {
                if (argc == 1) {
                    compile_node(c, node->children[0]);
                } else {
                    BloomValue none = val_none();
                    int idx = add_const_checked(c, none, line);
                    emit_const_ref(c, idx, line);
                }
                emit1(c, OP_HELP, line);
                break;
            }
            /* Namespaced stdlib: ns.fn(...) */
            const char *dot = strchr(name, '.');
            if (dot) {
                /* Special forms that inspect a variable argument. */
                if (strcmp(name, "list.push") == 0) {
                    if (argc != 2)
                        error_compile(line, 0, "list.push() expects 2 arguments, got %d", argc);
                    if (node->children[0]->type != NODE_IDENTIFIER)
                        error_runtime(NULL, line, 0, "list.push() first argument must be a variable");
                    var_use(c, node->children[0]->str_val, line);
                    compile_node(c, node->children[1]);
                    int list_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                    emit2(c, OP_PUSH_LIST, (uint8_t)list_name_idx, line);
                    emit_stmt_none(c, line);
                    break;
                }
                if (strcmp(name, "list.pop") == 0) {
                    if (argc != 1)
                        error_compile(line, 0, "list.pop() expects 1 argument, got %d", argc);
                    if (node->children[0]->type == NODE_IDENTIFIER) {
                        var_use(c, node->children[0]->str_val, line);
                        int list_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                        emit2(c, OP_LIST_POP, (uint8_t)list_name_idx, line);
                    } else {
                        compile_node(c, node->children[0]);
                        emit1(c, OP_LIST_POP_STACK, line);
                    }
                    break;
                }
                if (strcmp(name, "list.sort") == 0) {
                    if (argc != 1)
                        error_compile(line, 0, "list.sort() expects 1 argument, got %d", argc);
                    if (node->children[0]->type == NODE_IDENTIFIER) {
                        var_use(c, node->children[0]->str_val, line);
                        int list_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                        emit2(c, OP_LIST_SORT, (uint8_t)list_name_idx, line);
                    } else {
                        compile_node(c, node->children[0]);
                        emit1(c, OP_LIST_SORT_STACK, line);
                    }
                    emit_stmt_none(c, line); /* in-place; returns none */
                    break;
                }
                if (strcmp(name, "map.del") == 0) {
                    if (argc != 2)
                        error_compile(line, 0, "map.del() expects 2 arguments, got %d", argc);
                    if (node->children[0]->type != NODE_IDENTIFIER)
                        error_runtime(NULL, line, 0, "map.del() first argument must be a variable");
                    var_use(c, node->children[0]->str_val, line);
                    compile_node(c, node->children[1]);
                    int map_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                    emit2(c, OP_MAP_DEL_VAR, (uint8_t)map_name_idx, line);
                    emit_stmt_none(c, line);
                    break;
                }

                /* json.parse(text [, strict]) — strict is an optional second
                   positional argument (BloomX calls have no named args). */
                if (strcmp(name, "json.parse") == 0) {
                    if (argc != 1 && argc != 2)
                        error_compile(line, 0,
                                      "json.parse() expects 1 or 2 arguments, got %d",
                                      argc);
                    compile_node(c, node->children[0]);
                    if (argc == 2) {
                        compile_node(c, node->children[1]);
                    } else {
                        BloomValue f = val_bool(0);
                        int idx = add_const_checked(c, f, line);
                        emit_const_ref(c, idx, line);
                    }
                    emit1(c, OP_JSON_PARSE, line);
                    break;
                }
                if (strcmp(name, "json.stringify") == 0) {
                    if (argc != 1)
                        error_compile(line, 0,
                                      "json.stringify() expects 1 argument, got %d",
                                      argc);
                    if (node->children[0]->type == NODE_IDENTIFIER) {
                        /* Read the variable in place: a plain OP_GET would
                           deep-clone the whole document just to serialize it. */
                        var_use(c, node->children[0]->str_val, line);
                        int vname_idx = add_name_checked(c, node->children[0]->str_val, line);
                        emit2(c, OP_JSON_STRINGIFY_VAR, (uint8_t)vname_idx, line);
                    } else {
                        compile_node(c, node->children[0]);
                        emit1(c, OP_JSON_STRINGIFY, line);
                    }
                    break;
                }

                /* net.bind(host, port) | net.bind(sock, host, port) */
                if (strcmp(name, "net.bind") == 0) {
                    if (argc != 2 && argc != 3)
                        error_compile(line, 0,
                                      "net.bind() expects 2 or 3 arguments, got %d", argc);
                    for (int i = 0; i < argc; i++) compile_node(c, node->children[i]);
                    emit2(c, OP_NET_BIND, (uint8_t)argc, line);
                    break;
                }
                /* net.connect(host, port [, force_size]) */
                if (strcmp(name, "net.connect") == 0) {
                    if (argc != 2 && argc != 3)
                        error_compile(line, 0,
                                      "net.connect() expects 2 or 3 arguments, got %d", argc);
                    compile_node(c, node->children[0]);
                    compile_node(c, node->children[1]);
                    if (argc == 3) {
                        compile_node(c, node->children[2]);
                    } else {
                        int idx = add_const_checked(c, val_int(0), line);
                        emit_const_ref(c, idx, line);
                    }
                    emit1(c, OP_NET_CONNECT, line);
                    break;
                }
                /* net.recv(sock [, max_bytes]) */
                if (strcmp(name, "net.recv") == 0) {
                    if (argc != 1 && argc != 2)
                        error_compile(line, 0,
                                      "net.recv() expects 1 or 2 arguments, got %d", argc);
                    compile_node(c, node->children[0]);
                    if (argc == 2) {
                        compile_node(c, node->children[1]);
                    } else {
                        int idx = add_const_checked(c, val_int(65536), line);
                        emit_const_ref(c, idx, line);
                    }
                    emit1(c, OP_NET_RECV, line);
                    break;
                }

                const BuiltinSpec *nsb = builtin_find(k_ns_builtins, k_ns_builtin_count, name);
                if (nsb) {
                    compile_builtin_call(c, nsb, node, line);
                    break;
                }

                int is_builtin_ns = (strncmp(name, "num.", 4) == 0 || strncmp(name, "str.", 4) == 0 ||
                                     strncmp(name, "list.", 5) == 0 || strncmp(name, "map.", 4) == 0 ||
                                     strncmp(name, "io.", 3) == 0 || strncmp(name, "sys.", 4) == 0 ||
                                     strncmp(name, "json.", 5) == 0 ||
                                     strncmp(name, "net.", 4) == 0 ||
                                     strncmp(name, "proc.", 5) == 0 ||
                                     strncmp(name, "ffi.", 4) == 0);
                if (is_builtin_ns)
                    error_compile(line, 0, "unknown builtin '%s'", name);

                /* Member call on a namespace/map value: ns.fn(...) -> ns["fn"](...) */
                const char *last = strrchr(name, '.');
                size_t base_len = (size_t)(last - name);
                if (base_len > 0 && argc <= 255) {
                    char *base_name = (char *)bx_malloc(base_len + 1);
                    memcpy(base_name, name, base_len);
                    base_name[base_len] = '\0';
                    compile_dotted_identifier(c, base_name, line);
                    bx_free(base_name);
                    emit_const(c, val_str(last + 1), line);
                    emit1(c, OP_GET_INDEX, line);
                    for (int i = 0; i < argc; i++)
                        compile_node(c, node->children[i]);
                    emit2(c, OP_CALL, (uint8_t)argc, line);
                    break;
                }
            }

            /* len(var) borrows directly from the env slot. */
            if (strcmp(name, "len") == 0 && argc == 1) {
                if (node->children[0]->type == NODE_IDENTIFIER) {
                    var_use(c, node->children[0]->str_val, line);
                    int len_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                    emit2(c, OP_LEN_VAR, (uint8_t)len_name_idx, line);
                } else {
                    compile_node(c, node->children[0]);
                    emit1(c, OP_LEN, line);
                }
                break;
            }

            const BuiltinSpec *lb = builtin_find(k_literal_builtins, k_literal_builtin_count, name);
            if (lb) {
                /* int(x) / float(x) / str(x) get a native fast path wrapping
                   the ordinary OP_*_CONV fallback (which runs whenever the
                   native code declines: string argument, unsupported type). */
                int jit_fb = -1;
                if (argc == 1 && (strcmp(name, "int") == 0 ||
                                  strcmp(name, "float") == 0 ||
                                  strcmp(name, "str") == 0))
                    jit_fb = compile_jit_try(c, node, line);
                int saved_call_suppress = c->jit_suppress;
                if (jit_fb >= 0) c->jit_suppress = 1;
                compile_builtin_call(c, lb, node, line);
                c->jit_suppress = saved_call_suppress;
                if (jit_fb >= 0) patch_jmp(c, jit_fb);
                break;
            }

            /* push(list_var, value) */
            if (strcmp(name, "push") == 0 && argc == 2) {
                if (node->children[0]->type != NODE_IDENTIFIER)
                    error_runtime(NULL, line, 0, "push() first argument must be a variable");
                var_use(c, node->children[0]->str_val, line);
                compile_node(c, node->children[1]);  /* value */
                int list_name_idx = add_name_checked(c, node->children[0]->str_val, line);
                emit2(c, OP_PUSH_LIST, (uint8_t)list_name_idx, line);
                emit_stmt_none(c, line);
                break;
            }

            /* eval(source) — parse and run source in the caller's current scope */
            if (strcmp(name, "eval") == 0 && argc == 1) {
                compile_node(c, node->children[0]);
                emit1(c, OP_EVAL, line);
                break;
            }

            /* User-defined function call */
            if (argc > 255)
                error_compile(line, 0, "too many arguments: max 255, got %d", argc);
            emit_get(c, name, line);       /* push function */
            for (int i = 0; i < argc; i++) {
                ASTNode *arg = node->children[i];
                if (arg->type == NODE_UNARY_OP && arg->str_val &&
                    strcmp(arg->str_val, "&") == 0 &&
                    arg->child_count == 1 && arg->children[0] &&
                    arg->children[0]->type == NODE_IDENTIFIER) {
                    /* Gate 3a: &variable argument marker.  Only a reference to
                       the variable name is pushed; no pointer is formed here.
                       A foreign target resolves/writes it; any other target
                       raises the catchable runtime error (OP_CALL). */
                    int ni = add_name_checked(c, arg->children[0]->str_val, line);
                    emit_const(c, val_ref(c->chunk->names[ni]), line);
                } else {
                    compile_node(c, arg);
                }
            }
            emit2(c, OP_CALL, (uint8_t)argc, line);
            break;
        }

        /* ── switch / case ── */
        case NODE_SWITCH: {
            int n = node->child_count;
            int *volatile end_jumps = NULL;
            ErrorGuard switch_guard;
            error_guard_push(&switch_guard);
            if (setjmp(switch_guard.jmp) != 0) {
                bx_free((void *)end_jumps);
                error_guard_pop(&switch_guard);
                error_rethrow();
            }
            end_jumps = (int *)bx_malloc((size_t)(n > 0 ? n : 1) * sizeof(int));
            int end_jump_count = 0;

            /* Evaluate subject once and keep it on the stack. */
            compile_node(c, node->children[0]);

            int i = 1;
            while (i + 1 < n) {
                /* duplicate subject, compare against case expression */
                emit1(c, OP_DUP, line);
                compile_node(c, node->children[i]);
                emit1(c, OP_CASE_EQ, line);
                int skip = emit_jmp(c, OP_JMP_FALSE, line);

                /* matched: pop subject before entering case block */
                emit1(c, OP_POP, line);
                compile_scoped_block(c, node->children[i + 1], line);

                end_jumps[end_jump_count++] = emit_jmp(c, OP_JMP, line);
                patch_jmp(c, skip);  /* not matched: subject still on stack */
                i += 2;
            }

            /* Pop subject before else or when no case matched. */
            emit1(c, OP_POP, line);
            if (i < n) {
                compile_scoped_block(c, node->children[i], line);
            }

            for (int j = 0; j < end_jump_count; j++)
                patch_jmp(c, end_jumps[j]);
            bx_free(end_jumps);
            end_jumps = NULL;
            error_guard_pop(&switch_guard);
            emit_stmt_none(c, line);
            break;
        }

        /* ── if / elif / else ── */
        case NODE_IF: {
            /* A2 (B3): a top-level if/elif/else block gets an OP_JIT_LOOP
               ahead of its ordinary bytecode.  Ifs inside loops are part of
               the loop site, ifs inside functions part of the function site,
               and ifs while compiling JIT fallback code stay bytecode. */
            int jit_fb = -1, sjit_fb = -1;
            if (c->loop_depth == 0 && !c->in_function)
                jit_fb = compile_jit_block(c, node, line, &sjit_fb);
            int n = node->child_count;
            /* Collect jump positions to end (after all branches) */
            int end_jumps[64];
            int end_jump_count = 0;

            int i = 0;
            while (i + 1 < n) {
                compile_node(c, node->children[i]);   /* condition */
                int skip = emit_jmp(c, OP_JMP_FALSE, line);

                compile_scoped_block(c, node->children[i + 1], line);

                /* Jump to end after this branch */
                if (end_jump_count >= 64)
                    error_compile(line, 0, "too many if/elif branches: max 64");
                end_jumps[end_jump_count++] = emit_jmp(c, OP_JMP, line);
                patch_jmp(c, skip);  /* false-condition skips this branch */
                i += 2;
            }
            /* else block */
            if (i < n) {
                compile_scoped_block(c, node->children[i], line);
            }
            /* Patch all end jumps */
            for (int j = 0; j < end_jump_count; j++)
                patch_jmp(c, end_jumps[j]);
            if (jit_fb >= 0) patch_jmp(c, jit_fb);
            if (sjit_fb >= 0) patch_jmp(c, sjit_fb);
            emit_stmt_none(c, line);
            break;
        }

        /* ── loop N times ── */
        case NODE_LOOP_TIMES: {
            int sjit_fb = -1;
            int jit_fb = compile_jit_loop(c, node, line, &sjit_fb);
            /* Save outer loop break/continue state */
            int saved_break_count    = c->break_count;
            int saved_continue_count = c->continue_count;
            int saved_loop_start     = c->current_loop_start;
            int saved_loop_scope     = c->loop_scope_depth;
            int saved_break_jumps[MAX_BREAK_JUMPS];
            int saved_continue_jumps[MAX_BREAK_JUMPS];
            if (saved_break_count > 0)
                memcpy(saved_break_jumps, c->break_jumps, sizeof(int) * (size_t)saved_break_count);
            if (saved_continue_count > 0)
                memcpy(saved_continue_jumps, c->continue_jumps, sizeof(int) * (size_t)saved_continue_count);
            c->break_count    = 0;
            c->continue_count = 0;
            c->loop_scope_depth = c->scope_depth;

            /* Internal counter variable name */
            char cnt[32];
            /* "\x01" "c%d": without the split, C reads the hex escape as
               \x01c (byte 0x1c), so the temp is not recognized as a
               \x01-prefixed compiler temporary by value.c / env_dump. */
            snprintf(cnt, sizeof(cnt), "\x01" "c%d", c->loop_depth++);

            compile_node(c, node->children[0]);  /* count expr */
            emit_define(c, cnt, line);

            int loop_start = ck->count;
            c->current_loop_start = loop_start;
            emit_get(c, cnt, line);
            emit_const(c, val_int(0), line);
            emit1(c, OP_GT, line);
            int exit_jmp = emit_jmp(c, OP_JMP_FALSE, line);

            compile_scoped_block(c, node->children[1], line);

            /* Patch continue jumps to here (before counter decrement) */
            int continue_target = ck->count;
            for (int j = 0; j < c->continue_count; j++) {
                patch_jmp_to(c, c->continue_jumps[j], continue_target);
            }

            /* counter -= 1 */
            emit_get(c, cnt, line);
            emit_const(c, val_int(1), line);
            emit1(c, OP_SUB, line);
            emit_set(c, cnt, line);

            emit_loop_jmp(c, loop_start, line);
            patch_jmp(c, exit_jmp);

            /* Patch break jumps to after the loop */
            for (int j = 0; j < c->break_count; j++)
                patch_jmp(c, c->break_jumps[j]);

            c->loop_depth--;
            c->break_count    = saved_break_count;
            c->continue_count = saved_continue_count;
            if (saved_break_count > 0)
                memcpy(c->break_jumps, saved_break_jumps, sizeof(int) * (size_t)saved_break_count);
            if (saved_continue_count > 0)
                memcpy(c->continue_jumps, saved_continue_jumps, sizeof(int) * (size_t)saved_continue_count);
            c->current_loop_start = saved_loop_start;
            c->loop_scope_depth = saved_loop_scope;
            if (jit_fb >= 0) patch_jmp(c, jit_fb);
            if (sjit_fb >= 0) patch_jmp(c, sjit_fb);
            emit_stmt_none(c, line);
            break;
        }

        /* ── loop while cond ── */
        case NODE_LOOP_WHILE: {
            int sjit_fb = -1;
            int jit_fb = compile_jit_loop(c, node, line, &sjit_fb);
            int saved_break_count    = c->break_count;
            int saved_continue_count = c->continue_count;
            int saved_loop_start     = c->current_loop_start;
            int saved_loop_scope     = c->loop_scope_depth;
            int saved_break_jumps[MAX_BREAK_JUMPS];
            int saved_continue_jumps[MAX_BREAK_JUMPS];
            if (saved_break_count > 0)
                memcpy(saved_break_jumps, c->break_jumps, sizeof(int) * (size_t)saved_break_count);
            if (saved_continue_count > 0)
                memcpy(saved_continue_jumps, c->continue_jumps, sizeof(int) * (size_t)saved_continue_count);
            c->break_count    = 0;
            c->continue_count = 0;
            c->loop_scope_depth = c->scope_depth;
            c->loop_depth++;

            int loop_start = ck->count;
            c->current_loop_start = loop_start;
            compile_node(c, node->children[0]);  /* condition */
            int exit_jmp = emit_jmp(c, OP_JMP_FALSE, line);

            compile_scoped_block(c, node->children[1], line);

            /* Patch continue jumps to loop top (condition) */
            for (int j = 0; j < c->continue_count; j++)
                patch_jmp_to(c, c->continue_jumps[j], loop_start);

            emit_loop_jmp(c, loop_start, line);
            patch_jmp(c, exit_jmp);

            /* Patch break jumps to after the loop */
            for (int j = 0; j < c->break_count; j++)
                patch_jmp(c, c->break_jumps[j]);

            c->loop_depth--;
            c->break_count    = saved_break_count;
            c->continue_count = saved_continue_count;
            if (saved_break_count > 0)
                memcpy(c->break_jumps, saved_break_jumps, sizeof(int) * (size_t)saved_break_count);
            if (saved_continue_count > 0)
                memcpy(c->continue_jumps, saved_continue_jumps, sizeof(int) * (size_t)saved_continue_count);
            c->current_loop_start = saved_loop_start;
            c->loop_scope_depth = saved_loop_scope;
            if (jit_fb >= 0) patch_jmp(c, jit_fb);
            if (sjit_fb >= 0) patch_jmp(c, sjit_fb);
            emit_stmt_none(c, line);
            break;
        }

        /* ── loop each item in list ── */
        case NODE_LOOP_EACH: {
            int sjit_fb = -1;
            int jit_fb = compile_jit_loop(c, node, line, &sjit_fb);
            int saved_break_count    = c->break_count;
            int saved_continue_count = c->continue_count;
            int saved_loop_start     = c->current_loop_start;
            int saved_loop_scope     = c->loop_scope_depth;
            int saved_break_jumps[MAX_BREAK_JUMPS];
            int saved_continue_jumps[MAX_BREAK_JUMPS];
            if (saved_break_count > 0)
                memcpy(saved_break_jumps, c->break_jumps, sizeof(int) * (size_t)saved_break_count);
            if (saved_continue_count > 0)
                memcpy(saved_continue_jumps, c->continue_jumps, sizeof(int) * (size_t)saved_continue_count);
            c->break_count    = 0;
            c->continue_count = 0;
            c->loop_scope_depth = c->scope_depth;

            char iter_name[32], idx_name[32], gen_name[32];
            int ld = c->loop_depth;
            snprintf(iter_name, sizeof(iter_name), "\x01iter%d", ld);
            snprintf(idx_name,  sizeof(idx_name),  "\x01i%d",    ld);
            snprintf(gen_name,  sizeof(gen_name),  "\x01g%d",    ld);
            c->loop_depth++;

            int iter_is_var = (node->children[0]->type == NODE_IDENTIFIER);
            int iter_idx = add_name_checked(c, iter_name, line);
            compile_node(c, node->children[0]);  /* iterator expr */
            emit_define(c, iter_name, line);
            if (iter_is_var) {
                int src_idx = add_name_checked(c, node->children[0]->str_val, line);
                emit2(c, OP_MAP_GEN_SNAP_VAR, (uint8_t)src_idx, line);
                emit_define(c, gen_name, line);
            }
            emit_const(c, val_int(0), line);
            emit_define(c, idx_name, line);

            int loop_start = ck->count;
            c->current_loop_start = loop_start;
            if (iter_is_var) {
                int src_idx = add_name_checked(c, node->children[0]->str_val, line);
                int snap_idx = add_name_checked(c, gen_name, line);
                chunk_emit_col(ck, OP_MAP_GEN_CHECK_VAR, line, c->cur_col);
                chunk_emit_col(ck, (uint8_t)src_idx, line, c->cur_col);
                chunk_emit_col(ck, (uint8_t)snap_idx, line, c->cur_col);
            }
            emit_get(c, idx_name,  line);
            emit2(c, OP_LEN_VAR, (uint8_t)iter_idx, line);
            emit1(c, OP_LT, line);
            int exit_jmp = emit_jmp(c, OP_JMP_FALSE, line);

            emit1(c, OP_PUSH_SCOPE, line);
            c->scope_depth++;
            sym_push(c);
            /* Optional second variable: for list -> (idx,val), map -> (key,val) */
            if (node->index_var) {
                emit2(c, OP_TYPE_OF_VAR, (uint8_t)iter_idx, line);
                emit_const(c, val_str("map"), line);
                emit1(c, OP_EQ, line);
                int list_branch = emit_jmp(c, OP_JMP_FALSE, line);

                /* map branch */
                emit_get(c, idx_name,  line);
                emit2(c, OP_GET_INDEX_VAR, (uint8_t)iter_idx, line);
                emit_define(c, node->str_val, line); /* key */

                emit_get(c, node->str_val, line);    /* value via key */
                emit2(c, OP_GET_INDEX_VAR, (uint8_t)iter_idx, line);
                emit_define(c, node->index_var, line);
                int end_branch = emit_jmp(c, OP_JMP, line);

                /* list branch */
                patch_jmp(c, list_branch);
                emit_get(c, idx_name, line);
                emit_define(c, node->str_val, line); /* idx */
                emit_get(c, idx_name,  line);
                emit2(c, OP_GET_INDEX_VAR, (uint8_t)iter_idx, line);
                emit_define(c, node->index_var, line); /* value */
                patch_jmp(c, end_branch);
            } else {
                /* Single variable loop keeps legacy behavior: item/key */
                emit_get(c, idx_name,  line);
                emit2(c, OP_GET_INDEX_VAR, (uint8_t)iter_idx, line);
                emit_define(c, node->str_val, line);
            }

            compile_block_node(c, node->children[1]);
            sym_pop(c);
            emit1(c, OP_POP_SCOPE, line);
            c->scope_depth--;

            /* Patch continue jumps to here (before idx increment) */
            int continue_target = ck->count;
            for (int j = 0; j < c->continue_count; j++) {
                patch_jmp_to(c, c->continue_jumps[j], continue_target);
            }

            /* @throttle hint - add brief sleep every iteration */
            if (node->throttle) {
                emit1(c, OP_THROTTLE, line);
            }

            /* idx += 1 */
            emit_get(c, idx_name, line);
            emit_const(c, val_int(1), line);
            emit1(c, OP_ADD, line);
            emit_set(c, idx_name, line);

            emit_loop_jmp(c, loop_start, line);
            patch_jmp(c, exit_jmp);

            /* Patch break jumps to after the loop */
            for (int j = 0; j < c->break_count; j++)
                patch_jmp(c, c->break_jumps[j]);

            c->loop_depth--;
            c->break_count    = saved_break_count;
            c->continue_count = saved_continue_count;
            if (saved_break_count > 0)
                memcpy(c->break_jumps, saved_break_jumps, sizeof(int) * (size_t)saved_break_count);
            if (saved_continue_count > 0)
                memcpy(c->continue_jumps, saved_continue_jumps, sizeof(int) * (size_t)saved_continue_count);
            c->current_loop_start = saved_loop_start;
            c->loop_scope_depth = saved_loop_scope;
            if (jit_fb >= 0) patch_jmp(c, jit_fb);
            if (sjit_fb >= 0) patch_jmp(c, sjit_fb);
            emit_stmt_none(c, line);
            break;
        }

        /* ── Import (Stage 6) ── */
        case NODE_PUSH_INTO: {
            check_count_u8(node->child_count, "push targets", line);
            var_use(c, node->str_val, line);
            for (int i = 0; i < node->child_count; i++)
                compile_node(c, node->children[i]);
            int push_name_idx = add_name_checked(c, node->str_val, line);
            chunk_emit_col(ck, OP_PUSH_INTO, line, c->cur_col);
            chunk_emit_col(ck, (uint8_t)node->child_count, line, c->cur_col);
            chunk_emit_col(ck, (uint8_t)push_name_idx, line, c->cur_col);
            emit_stmt_none(c, line);
            break;
        }

        case NODE_IMPORT: {
            /* Emit the path as a constant + OP_IMPORT */
            BloomValue path_val;
            path_val.type = VAL_STR;
            {
                size_t plen = strlen(node->str_val);
                path_val.s = bx_str_alloc(plen);
                memcpy(path_val.s, node->str_val, plen + 1);
            }
            int cidx = const_u8_checked(c, path_val, "import", line);
            /* Emit namespace first: the VM pops it while executing OP_IMPORT. */
            /* Emit namespace if present (for namespaced imports) */
            if (node->namespace) {
                BloomValue ns_val;
                ns_val.type = VAL_STR;
                size_t nslen = strlen(node->namespace);
                ns_val.s = bx_str_alloc(nslen);
                memcpy(ns_val.s, node->namespace, nslen + 1);
                int nsidx = add_const_checked(c, ns_val, line);
                emit_const_ref(c, nsidx, line);  /* Push namespace as const */
            } else {
                BloomValue none = val_none();
                int nidx = add_const_checked(c, none, line);
                emit_const_ref(c, nidx, line);  /* Push none as namespace */
            }
            emit2(c, OP_IMPORT, (uint8_t)cidx, line);
            if (node->namespace) {
                sym_declare(c, node->namespace);
            } else if (c->sym) {
                /* Plain resonate merges the module's globals into this scope
                   at runtime; names it adds cannot be known at compile time,
                   so later unresolved references in this scope chain are
                   allowed and resolved by the runtime name path. */
                c->sym->is_open = 1;
            }
            emit_stmt_none(c, line);
            break;
        }
        case NODE_SELECTIVE_IMPORT: {
            check_count_u8(node->child_count, "selective import names", line);
            BloomValue path_val = val_str(node->str_val ? node->str_val : "");
            int path_idx = const_u8_checked(c, path_val, "selective import", line);
            emit2(c, OP_SELECTIVE_IMPORT, (uint8_t)path_idx, line);
            emit1(c, (uint8_t)node->child_count, line);
            for (int i = 0; i < node->child_count; i++) {
                BloomValue n = val_str(node->children[i]->str_val ? node->children[i]->str_val : "");
                int nidx = const_u8_checked(c, n, "selective import", line);
                emit1(c, (uint8_t)nidx, line);
                if (node->children[i]->str_val)
                    sym_declare(c, node->children[i]->str_val);
            }
            emit_stmt_none(c, line);
            break;
        }

        /* ── break / continue ── */
        case NODE_BREAK: {
            if (!c->loop_depth) {
                error_compile(line, 0, "break outside loop");
            }
            /* Pop any active inner scopes (loop body, switch cases, ifs). */
            int pops = c->scope_depth - c->loop_scope_depth;
            for (int i = 0; i < pops; i++)
                emit1(c, OP_POP_SCOPE, line);
            if (c->break_count >= MAX_BREAK_JUMPS)
                error_compile(line, 0, "too many break statements in loop: max %d", MAX_BREAK_JUMPS);
            c->break_jumps[c->break_count++] = emit_jmp(c, OP_BREAK, line);
            emit_stmt_none(c, line);
            break;
        }

        case NODE_CONTINUE: {
            if (!c->loop_depth) {
                error_compile(line, 0, "continue outside loop");
            }
            /* Pop any active inner scopes (loop body, switch cases, ifs). */
            int pops = c->scope_depth - c->loop_scope_depth;
            for (int i = 0; i < pops; i++)
                emit1(c, OP_POP_SCOPE, line);
            if (c->continue_count >= MAX_BREAK_JUMPS)
                error_compile(line, 0, "too many continue statements in loop: max %d", MAX_BREAK_JUMPS);
            c->continue_jumps[c->continue_count++] = emit_jmp(c, OP_CONTINUE, line);
            emit_stmt_none(c, line);  /* continue produces none */
            break;
        }

        /* ── pulse ── */
        case NODE_PULSE: {
            /* Treat pulse: [ ... ] as an immediately-invoked anonymous function */
            /* Create a function value with the block as body */
            int fn_idx = compile_anon_function(c, node->children[0], line);
            /* Emit code to push the closure and call it */
            emit_closure_ref(c, fn_idx, line);  /* Push closure */
            emit2(c, OP_CALL, 0, line);  /* Call with 0 args */
            break;
        }

        /* ── probe ── */
        case NODE_PROBE: {
            int probe_idx = add_name_checked(c, node->str_val, line);
            emit_get(c, node->str_val, line);  /* push variable value */
            emit2(c, OP_PROBE, (uint8_t)probe_idx, line);
            for (int i = 0; i < node->child_count; i++) {
                int child_idx = add_name_checked(c, node->children[i]->str_val, line);
                emit_get(c, node->children[i]->str_val, line);
                emit2(c, OP_PROBE, (uint8_t)child_idx, line);
            }
            emit_stmt_none(c, line);  /* probe produces none */
            break;
        }
        case NODE_PROBE_SCOPE:
            emit1(c, OP_PROBE_SCOPE, line);
            emit_stmt_none(c, line);
            break;

        /* ── try/catch (Stage 13) ── */
        case NODE_TRY_CATCH: {
            /* Emit OP_TRY with catch block offset (patched later) */
            emit1(c, OP_TRY, line);
            emit1(c, 0xFF, line);  /* placeholder high byte */
            emit1(c, 0xFF, line);  /* placeholder low byte */
            int try_jmp = ck->count - 2;
            /* Compile try block */
            compile_node(c, node->children[0]);
            /* Pop try frame when try completes normally */
            emit1(c, OP_POP_TRY, line);
            /* Jump over catch block */
            int end_jmp = emit_jmp(c, OP_JMP, line);
            /* Patch catch offset */
            patch_jmp(c, try_jmp);
            /* Catch payload starts with catch-variable name index byte. */
            sym_declare(c, node->str_val ? node->str_val : "_");
            int catch_name_idx = add_name_checked(c, node->str_val ? node->str_val : "_", line);
            emit1(c, (uint8_t)catch_name_idx, line);
            compile_node(c, node->children[1]);
            /* Patch end jump */
            patch_jmp(c, end_jmp);
            break;
        }

        /* ── Program / Block nodes — only reached when nested (not top-level) ── */
        case NODE_PROGRAM:
        case NODE_BLOCK:
            for (int i = 0; i < node->child_count; i++) {
                compile_node(c, node->children[i]);
                emit1(c, OP_POP, node->children[i]->line);
            }
            emit1(c, OP_NONE, line);
            break;

        default:
            error_runtime(NULL, line, 0, "compile_node: unhandled node type");
            break;
    }
}

/* Does this subtree declare anything in the scope it is executed in, or
   mutate that scope dynamically?  A block that does none of these needs no
   runtime scope env: skipping PUSH_SCOPE/POP_SCOPE avoids an env push per
   block execution (e.g. a loop body that only assigns).  Conservative:
   declarations anywhere in nested control flow count too, and function
   literal bodies are skipped because they run in their own call env. */
static int ast_has_scope_effect(const ASTNode *n) {
    if (!n) return 0;
    switch (n->type) {
        case NODE_LET:
        case NODE_LETX:
        case NODE_LOOP_TIMES:
        case NODE_LOOP_EACH:
        case NODE_IMPORT:
        case NODE_SELECTIVE_IMPORT:
        case NODE_TRY_CATCH:
        case NODE_FOREIGN:
            return 1;
        case NODE_FUNC:
            if (n->str_val) return 1;
            return 0;              /* anonymous literal: own call env */
        case NODE_PULSE:
            return 0;              /* anonymous function: own call env */
        case NODE_CALL:
            if (n->str_val &&
                (strcmp(n->str_val, "eval") == 0 ||
                 strcmp(n->str_val, "resonate") == 0))
                return 1;
            break;
        default:
            break;
    }
    for (int i = 0; i < n->child_count; i++)
        if (ast_has_scope_effect(n->children[i])) return 1;
    return 0;
}

/* Compile a block, opening a runtime+compile-time scope only when the block
   actually declares or dynamically mutates names. */
static void compile_scoped_block(Compiler *c, ASTNode *block, int line) {
    int need = ast_has_scope_effect(block);
    if (need) {
        emit1(c, OP_PUSH_SCOPE, line);
        c->scope_depth++;
        sym_push(c);
    }
    compile_block_node(c, block);
    if (need) {
        sym_pop(c);
        emit1(c, OP_POP_SCOPE, line);
        c->scope_depth--;
    }
}

/* Compile a block's statements, each discarding its value except returning
   the last. (Used for function bodies, branch bodies.) */
static void compile_block_node(Compiler *c, ASTNode *block) {
    if (!block) return;
    for (int i = 0; i < block->child_count; i++) {
        ASTNode *st = block->children[i];
        if (compile_block_stmt(c, st)) continue;
        emit1(c, OP_POP, block->line);
    }
}

/* ── Public compile API ──────────────────────────────────────────────────── */

static void sym_free_state(SymState *st) {
    SymScope *s = st->scope;
    while (s) {
        SymScope *p = s->parent;
        sym_scope_free(s);
        s = p;
    }
    for (int i = 0; i < st->error_count; i++) bx_free(st->errors[i].msg);
    bx_free(st->errors);
    memset(st, 0, sizeof(*st));
}

/* Print every collected undeclared-variable error, then abort compilation
   with the last one through the standard E200 path (all occurrences are
   reported, not only the first).  Frees the symbol state either way. */
static void sym_finish(Compiler *c) {
    SymState *st = c->sym_state;
    if (!st) return;
    int n = st->error_count;
    char *last_msg = NULL;
    int last_line = 0;
    if (n > 0) {
        for (int i = 0; i < n - 1; i++)
            error_compile_note(st->errors[i].line, 0, "%s", st->errors[i].msg);
        last_msg  = st->errors[n - 1].msg;
        last_line = st->errors[n - 1].line;
        st->errors[n - 1].msg = NULL;
    }
    sym_free_state(st);
    if (n > 0) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s", last_msg ? last_msg : "");
        bx_free(last_msg);
        error_compile(last_line, 0, "%s", msg);
    }
}

static int compile_ast_impl(ASTNode *ast, Chunk *out, Env *seed_env,
                            int allow_foreign) {
    Compiler c;
    memset(&c, 0, sizeof(Compiler));
    c.chunk         = out;
    c.loop_depth    = 0;
    c.in_function   = 0;
    c.allow_foreign = allow_foreign;

    SymState st;
    memset(&st, 0, sizeof(st));
    c.sym_state = &st;
    c.sym_slots = (seed_env == NULL);

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        sym_free_state(&st);
        error_guard_pop(&guard);
        error_rethrow();
    }

    c.sym = sym_scope_new(&c, NULL);
    st.scope = c.sym;
    c.sym_fn_base = c.sym;
    if (seed_env) {
        /* eval / REPL: the unit runs directly in the caller's live env.
           Seed the compile-time chain with the bindings that env chain
           already holds (they satisfy the declaration check; slot emission
           stays off for the whole seeded unit). */
        Env *e = seed_env;
        SymScope *sc = c.sym;
        while (e) {
            for (int i = 0; i < e->capacity; i++) {
                if (e->states[i] == 1 && e->keys[i])
                    sym_declare_in(sc, e->keys[i]);
            }
            e = e->parent;
            if (e) {
                SymScope *par = sym_scope_new(&c, NULL);
                sc->parent = par;
                sc = par;
            }
        }
        st.scope = c.sym;
    }

    int n = ast->child_count;
    for (int i = 0; i < n; i++) {
        if (i < n - 1) {
            /* Discard all but the last statement value */
            if (compile_block_stmt(&c, ast->children[i])) continue;
            chunk_emit(out, OP_POP, ast->children[i]->line);
        } else {
            compile_node(&c, ast->children[i]);
        }
        /* Last statement: leave its value on the stack for vm_run() to return */
    }
    if (n == 0) chunk_emit(out, OP_NONE, 0);  /* empty program → none */
    chunk_emit(out, OP_HALT, 0);
    error_guard_pop(&guard);
    sym_finish(&c);
    return 0;
}

/* Top-level `foreign` is accepted in scripts, bridge modules and LSP checks
   (and inside an embedded instance only when BX_CAP_FFI was granted).
   eval() and the REPL use compile_ast_seeded: in the CLI they reject it; in
   an embedded instance they follow the instance's BX_CAP_FFI bit (D1), so the
   host that granted FFI may use it in eval() too and a script cannot gain it
   by eval(). */
int compile_ast(ASTNode *ast, Chunk *out) {
    return compile_ast_impl(ast, out, NULL, caps_foreign_script());
}

int compile_ast_seeded(ASTNode *ast, Chunk *out, Env *seed_env) {
    return compile_ast_impl(ast, out, seed_env, caps_foreign_seeded());
}

/* Current source column of the executing instruction (for error messages
   raised by helpers outside vm_run); updated by DISPATCH(). */
static BX_TLS int g_vm_col = 0;

/* ════════════════════════════════════════════════════════════════════════════
 * VM — bytecode executor
 * ═══════════════════════════════════════════════════════════════════════════*/

/* Every push is bounds-checked: runaway recursion or pathological expression
   nesting must raise a catchable BloomX error, never scribble past the stack. */
#define PUSH(v)     do { \
        if (vm->stack_top >= vm->stack + STACK_MAX) \
            error_runtime(vm, CURR_LINE(), g_vm_col, "stack overflow: call or expression nesting too deep"); \
        *vm->stack_top++ = (v); \
    } while (0)
#define POP()       (*--vm->stack_top)
#define PEEK(n)     (vm->stack_top[-1-(n)])
/* Round 4, item F: record in the TLS abort-site tag which opcode cleanup
   guard caught a memory-limit abort (read by embed.c / the abort tests). */
#define ABORT_SITE(name) do { g_bx_abort_site = (name); } while (0)

static double to_float_vm(BloomValue v) {
    return v.type == VAL_INT ? (double)v.i : v.f;
}

/* Generic `+` on two owned values: the OP_ADD rules (string concat, numeric
   add with overflow check, bool rejection, type mismatch).  Used by
   OP_APPEND[_SLOT] when the in-place string append does not apply, so the
   results, errors and line numbers are the same as a plain OP_ADD. */
static BloomValue vm_add_generic(VM *vm, BloomValue L, BloomValue R, int ln) {
    if (L.type == VAL_STR && R.type == VAL_STR) {
        BloomValue result;
        result.type = VAL_STR;
        result.s = bx_str_concat(L.s, R.s);
        value_drop(&L); value_drop(&R);
        return result;
    }
    if (L.type == VAL_BOOL && R.type == VAL_BOOL) {
        value_drop(&L); value_drop(&R);
        error_runtime(vm, ln, g_vm_col, "operator not supported on bools");
        return val_none();
    }
    if ((L.type == VAL_INT || L.type == VAL_FLOAT) &&
        (R.type == VAL_INT || R.type == VAL_FLOAT)) {
        BloomValue result;
        if (L.type == VAL_INT && R.type == VAL_INT) {
            long long r;
            if (__builtin_add_overflow(L.i, R.i, &r)) {
                value_drop(&L); value_drop(&R);
                error_runtime(vm, ln, g_vm_col, "integer overflow in addition");
                return val_none();
            }
            result = val_int(r);
        } else {
            result = val_float(to_float_vm(L) + to_float_vm(R));
        }
        value_drop(&L); value_drop(&R);
        return result;
    }
    value_drop(&L); value_drop(&R);
    error_runtime(vm, ln, g_vm_col, "type mismatch in binary operation");
    return val_none();
}

/* Release environments belonging to call frames above `to_frame`, walking
   from the innermost frame outward. Each frame's binding env has lexical
   parent env_parent, while return_env is the caller's active env at the call
   site; restoring it keeps scopes opened in the caller reachable for cleanup. */
static void vm_release_frame_envs(VM *vm, int from_frame, int to_frame) {
    for (int k = from_frame; k > to_frame; k--) {
        Env *boundary = vm->frames[k].env_parent;
        while (vm->env && vm->env != boundary) {
            Env *p = vm->env->parent;
            env_release(vm->env);
            vm->env = p;
        }
        vm->env = vm->frames[k].return_env;
    }
}

/* ── Exact int/float comparison ──────────────────────────────────────────── */

/* Three-way compare of an int64 against a double without rounding the int.
   Returns -1, 0, 1, or 2 when d is NaN. */
static int cmp_int_double(long long i, double d) {
    if (d != d) return 2;
    if (d >= 9223372036854775808.0) return -1;   /* d > every int64 */
    if (d < -9223372036854775808.0) return 1;    /* d < every int64 */
    long long ti = (long long)d;                 /* truncates toward zero */
    if (i < ti) return -1;
    if (i > ti) return 1;
    double t = (double)ti;
    if (d > t) return -1;   /* same integer part, d has a positive fraction */
    if (d < t) return 1;
    return 0;
}

/* Compare two numeric BloomValues: -1, 0, 1, or 2 when unordered (NaN). */
static int num_cmp(BloomValue a, BloomValue b) {
    int ai = (a.type == VAL_INT), bi = (b.type == VAL_INT);
    if (ai && bi) return (a.i > b.i) - (a.i < b.i);
    if (ai) return cmp_int_double(a.i, b.f);
    if (bi) { int r = cmp_int_double(b.i, a.f); return r == 2 ? 2 : -r; }
    if (a.f != a.f || b.f != b.f) return 2;
    return (a.f > b.f) - (a.f < b.f);
}

/* ── Nested index assignment ─────────────────────────────────────────────── */

static void index_assign_fail(VM *vm, int ln, BloomValue *val, BloomValue *idxs,
                              int depth, const char *msg) {
    value_drop(val);
    for (int k = 0; k < depth; k++) value_drop(&idxs[k]);
    error_runtime(vm, ln, g_vm_col, "%s", msg);
}

/* Assign *val into the slot reached by following `depth` indices from *root.
   Copies the container on write when it is shared (value semantics) and
   writes the copy back into its parent slot.  Takes ownership of *val and
   drops the indices on both success and failure. */
static void assign_index_path(VM *vm, BloomValue *root, BloomValue *idxs,
                              int depth, BloomValue *val, int ln,
                              BloomValue *owned_base, const char *site) {
    /* Round 4, item E: bx_list_cow(), map_set() and map_get_slot_cow() can
       raise a memory-limit abort after the operands (val, idxs, and for the
       stack form base) were popped from the operand stack.  value_drop()
       NULLs the payload fields, so dropping a value that an error path
       (index_assign_fail) already dropped is safe. */
    BloomValue *volatile cur = root;
    ErrorGuard ig;
    error_guard_push(&ig);
    if (setjmp(ig.jmp) != 0) {
        error_guard_pop(&ig);
        value_drop(val);
        for (int k = 0; k < depth; k++) value_drop(&idxs[k]);
        if (owned_base) value_drop(owned_base);
        g_bx_abort_site = site;
        error_rethrow();
    }
    for (int k = 0; k < depth; k++) {
        BloomValue *c = cur;
        int last = (k == depth - 1);
        BloomValue *idx = &idxs[k];
        if (!c)
            index_assign_fail(vm, ln, val, idxs, depth, "index assignment target is not a container");
        if (c->type == VAL_LIST) {
            if (idx->type != VAL_INT)
                index_assign_fail(vm, ln, val, idxs, depth, "list index must be an integer");
            long long i = idx->i;
            if (i < 0) i += c->list.len;
            if (i < 0 || i >= c->list.len)
                index_assign_fail(vm, ln, val, idxs, depth, "list index out of range");
            bx_list_cow(c);
            if (last) {
                value_drop(&c->list.items[i]);
                c->list.items[i] = *val;   /* take ownership */
                break;
            }
            cur = &c->list.items[i];
        } else if (c->type == VAL_MAP) {
            if (idx->type != VAL_STR)
                index_assign_fail(vm, ln, val, idxs, depth, "map key must be a string");
            if (last) {
                map_set(c, idx->s, *val);  /* map_set clones val */
                value_drop(val);
                break;
            }
            BloomValue *slot = map_get_slot_cow(c, idx->s);
            if (!slot)
                index_assign_fail(vm, ln, val, idxs, depth, "key not found in map");
            cur = slot;
        } else {
            index_assign_fail(vm, ln, val, idxs, depth, "index assign: not a list");
        }
    }
    error_guard_pop(&ig);
    for (int k = 0; k < depth; k++) value_drop(&idxs[k]);
}

/* Pop [indices inner→outer, value] for OP_INDEX_ASSIGN_PATH and perform the
   assignment.  Kept out of vm_run so the 16-index scratch array does not
   bloat the interpreter frame (eval nesting multiplies that frame size). */
#if defined(__GNUC__) || defined(__clang__)
#define BX_NOINLINE __attribute__((noinline))
#else
#define BX_NOINLINE
#endif

BX_NOINLINE static void index_assign_path_op(VM *vm, BloomValue *root, const char *varname,
                                 int depth, int ln) {
    BloomValue val = *--vm->stack_top;
    BloomValue idxs[16];
    for (int k = depth - 1; k >= 0; k--) idxs[k] = *--vm->stack_top;
    if (!root) {
        value_drop(&val);
        for (int k = 0; k < depth; k++) value_drop(&idxs[k]);
        error_runtime(vm, ln, g_vm_col, "undefined variable in index assign");
    }
    (void)varname;
    assign_index_path(vm, root, idxs, depth, &val, ln, NULL, "OP_INDEX_ASSIGN_PATH");
}

/* Pop [indices inner→outer, value, base] for OP_INDEX_ASSIGN_PATH_STACK. */
BX_NOINLINE static void index_assign_path_stack_op(VM *vm, int depth, int ln) {
    BloomValue val = *--vm->stack_top;
    BloomValue idxs[16];
    for (int k = depth - 1; k >= 0; k--) idxs[k] = *--vm->stack_top;
    BloomValue base = *--vm->stack_top;
    assign_index_path(vm, &base, idxs, depth, &val, ln, &base, "OP_INDEX_ASSIGN_PATH_STACK");
    value_drop(&base);
}

/* ── Execution profiler (--profile) ─────────────────────────────────────── */

static BX_TLS int      g_prof_enabled = 0;
static BX_TLS uint64_t g_prof_ops[OP__COUNT];
static BX_TLS uint64_t g_prof_total_ns = 0;

typedef struct {
    const Chunk *chunk;
    char        *name;
    uint64_t     calls;
    uint64_t     total_ns;   /* inclusive */
    uint64_t     self_ns;    /* exclusive */
} ProfFunc;

static BX_TLS ProfFunc *g_prof_funcs = NULL;
static BX_TLS int       g_prof_func_count = 0;
static BX_TLS int       g_prof_func_cap = 0;

void vm_set_profile(int on) { g_prof_enabled = on ? 1 : 0; }

static uint64_t prof_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return (uint64_t)clock() * (1000000000ull / (uint64_t)CLOCKS_PER_SEC);
}

static int prof_slot_for(const Chunk *chunk, const char *name) {
    for (int i = 0; i < g_prof_func_count; i++)
        if (g_prof_funcs[i].chunk == chunk) return i;
    if (g_prof_func_count >= g_prof_func_cap) {
        int nc = g_prof_func_cap ? g_prof_func_cap * 2 : 32;
        ProfFunc *nf = (ProfFunc *)realloc(g_prof_funcs, (size_t)nc * sizeof(ProfFunc));
        if (!nf) return -1;
        g_prof_funcs = nf;
        g_prof_func_cap = nc;
    }
    ProfFunc *e = &g_prof_funcs[g_prof_func_count];
    e->chunk    = chunk;
    e->name     = bx_strdup(name ? name : "(anonymous)");
    e->calls    = 0;
    e->total_ns = 0;
    e->self_ns  = 0;
    return g_prof_func_count++;
}

/* Account for a returning function frame (call it before frame_count drops). */
static void prof_frame_done(VM *vm, int fi) {
    if (fi <= 0 || fi >= vm->frame_count) return;
    int slot = vm->prof_frame_slot[fi];
    uint64_t elapsed = prof_now_ns() - vm->prof_frame_start[fi];
    uint64_t child   = vm->prof_frame_child[fi];
    if (child > elapsed) child = elapsed;
    if (slot >= 0 && slot < g_prof_func_count) {
        ProfFunc *e = &g_prof_funcs[slot];
        e->calls++;
        /* Inclusive total counts a function once per outermost entry: a
           recursive frame's elapsed time is already inside its caller's.
           Self time is summed over every frame, so recursion is not double
           counted there either. */
        int parent_slot = vm->prof_frame_slot[fi - 1];
        if (parent_slot != slot) e->total_ns += elapsed;
        e->self_ns  += elapsed - child;
    }
    vm->prof_frame_child[fi - 1] += elapsed;
}

/* BloomX strings carry an explicit length and may contain NUL bytes.  C
   strings handed to execvp cannot: they would be silently truncated
   ("ls\0-junk" would run "ls").  proc.run rejects such strings instead. */
static int bx_vm_str_has_nul(const char *s) {
    if (!s) return 0;
    size_t n = (size_t)bx_str_byte_len(s);
    return memchr(s, '\0', n) != NULL;
}

/* Reusable VM objects.  A VM is >1 MB (BloomValue stack), so allocating one
   with calloc for every nested run (callbacks, eval) cost tens of
   microseconds of mmap/page-fault work per callback.  VMs are single-
   threaded and only live for the duration of one vm_run(), so a small
   free-list of fully cleaned VMs is safe; nested runs pop their own. */
#define VM_POOL_MAX 8
static BX_TLS VM *g_vm_pool[VM_POOL_MAX];
static BX_TLS int g_vm_pool_count = 0;

/* Thread exit (tls_cleanup.c): free VMs cached by this thread and the
   profiler table.  A VM in vm_pool was already reset by vm_pool_put (prof
   frame arrays freed, env detached, scope pool empty), so it is plain free. */
void bx_vm_thread_cleanup(void) {
    while (g_vm_pool_count > 0) {
        VM *vm = g_vm_pool[--g_vm_pool_count];
        g_vm_pool[g_vm_pool_count] = NULL;
        free(vm);
    }
    for (int i = 0; i < g_prof_func_count; i++) bx_free(g_prof_funcs[i].name);
    free(g_prof_funcs);
    g_prof_funcs = NULL;
    g_prof_func_count = 0;
    g_prof_func_cap = 0;
}

static void vm_pool_put(VM *vm) {
    if (!vm) return;
    free(vm->prof_frame_start);
    free(vm->prof_frame_child);
    free(vm->prof_frame_slot);
    vm->prof_frame_start = NULL;
    vm->prof_frame_child = NULL;
    vm->prof_frame_slot = NULL;
    vm->scope_pool_count = 0;
    vm->env = NULL;
    vm->stack_top = vm->stack;
    vm->frame_count = 0;
    vm->call_depth = 0;
    vm->try_depth = 0;
    if (g_vm_pool_count < VM_POOL_MAX) {
        g_vm_pool[g_vm_pool_count++] = vm;
    } else {
        free(vm);
    }
}

BloomValue vm_run(Chunk *chunk, Env *env, char **source_lines, int source_line_count) {
    /* Heap-allocate the VM: each eval can nest vm_run(), and a VM is far too
       large (~hundreds of KB) to keep several copies on the C stack. */
    VM *vm;
    if (g_vm_pool_count > 0) {
        vm = g_vm_pool[--g_vm_pool_count];
        /* Reset only the fields read before being overwritten below. */
        vm->stack_top = vm->stack;
        vm->frame_count = 0;
        vm->call_depth = 0;
        vm->try_depth = 0;
        vm->env = NULL;
        vm->script_args = NULL;
        vm->script_argc = 0;
        vm->source_lines = NULL;
        vm->source_line_count = 0;
        vm->prof_frame_start = NULL;
        vm->prof_frame_child = NULL;
        vm->prof_frame_slot = NULL;
        vm->scope_pool_count = 0;
    } else {
        vm = (VM *)calloc(1, sizeof(VM));
    }
    if (!vm) { perror("calloc"); exit(1); }
    /* Record the outermost vm_run() stack anchor for the nested-eval
       headroom guard (see eval_stack_nearly_full above). */
    char eval_stack_probe;
    if (!g_eval_stack_base) g_eval_stack_base = &eval_stack_probe;
    vm->source_lines = source_lines;
    vm->source_line_count = source_line_count;
    vm->stack_top = vm->stack;
    vm->script_argc = g_script_argc;
    vm->script_args = g_script_args;
    vm->try_depth = 0;
    vm->profiling = g_prof_enabled;
    uint64_t prof_t0 = 0;
    if (vm->profiling) {
        vm->prof_frame_start = (uint64_t *)calloc(FRAMES_MAX, sizeof(uint64_t));
        vm->prof_frame_child = (uint64_t *)calloc(FRAMES_MAX, sizeof(uint64_t));
        vm->prof_frame_slot  = (int *)malloc((size_t)FRAMES_MAX * sizeof(int));
        if (!vm->prof_frame_start || !vm->prof_frame_child || !vm->prof_frame_slot) {
            free(vm->prof_frame_start); free(vm->prof_frame_child); free(vm->prof_frame_slot);
            vm->prof_frame_start = vm->prof_frame_child = NULL;
            vm->prof_frame_slot = NULL;
            vm->profiling = 0;
        } else {
            for (int i = 0; i < FRAMES_MAX; i++) vm->prof_frame_slot[i] = -1;
            prof_t0 = prof_now_ns();
        }
    }
    jmp_buf *volatile prev_try_jmps = g_bx_try_jmps;
    volatile int prev_try_depth = g_bx_try_depth;
    g_bx_try_jmps = vm->try_jmps;
    g_bx_try_depth = -1;
    /* If an enclosing run is inside a try block (e.g. a module imported from
       a catchable import), keep diagnostics suppressed while this nested run
       propagates its error outward. */
    volatile int did_suppress = 0;
    if (prev_try_depth >= 0) {
        g_bx_error_print_suppress++;
        did_suppress = 1;
    }

    Env *env_arg = env;
    volatile int created_env = (env_arg == NULL);
    Env *volatile initial_env = env_arg ? env_arg : env_new(NULL);
    if (created_env) env_mark_root((Env *)initial_env);
    Env *volatile prev_current_env = g_bx_current_env;
    vm->env = (Env *)initial_env;
    g_bx_current_env = (Env *)initial_env;

    /* Uncaught runtime errors unwind through this guard so VM stack values,
       frame chunk references, and created environments are always released. */
    ErrorGuard run_guard;
    error_guard_push(&run_guard);
    if (setjmp(run_guard.jmp) != 0) {
        g_preload_in_progress = 0;
        jit_decline_set_suppress(0);
        vm_release_frame_envs(vm, vm->frame_count - 1, 0);
        for (int fi = vm->frame_count - 1; fi >= 0; fi--) {
            if (vm->frames[fi].owns_chunk) {
                chunk_release(vm->frames[fi].chunk);
                vm->frames[fi].owns_chunk = 0;
                vm->frames[fi].chunk = NULL;
            }
        }
        while (vm->stack_top > vm->stack) {
            BloomValue v = POP();
            value_drop(&v);
        }
        for (int ti = 0; ti < vm->try_depth && ti < 16; ti++)
            error_guard_pop(&vm->try_guards[ti]);
        while (vm->env && vm->env != (Env *)initial_env) {
            Env *p = vm->env->parent;
            env_release(vm->env);
            vm->env = p;
        }
        if (created_env)
            env_force_free((Env *)initial_env);
        g_bx_current_env = (Env *)prev_current_env;
        g_bx_try_jmps = (jmp_buf *)prev_try_jmps;
        g_bx_try_depth = prev_try_depth;
        error_guard_pop(&run_guard);
        if (did_suppress) g_bx_error_print_suppress--;
        for (int pi = 0; pi < vm->scope_pool_count; pi++)
            env_release(vm->scope_pool[pi]);
        vm_pool_put(vm);
        error_rethrow();
    }

    /* Push initial frame (volatile: OP_TRY catches errors via longjmp). */
    CallFrame *volatile frame = &vm->frames[0];
    frame->chunk      = chunk;
    frame->ip         = chunk->code;
    frame->return_env = NULL;
    frame->env_parent = NULL;
    frame->try_base   = 0;
    vm->frame_count   = 1;

    /* Fast-path IP pointer */
    uint8_t *ip = frame->ip;
    /* ── Computed goto dispatch table ── */
    static void *dispatch_table[] = {
        [OP_CONST]           = &&op_OP_CONST,
        [OP_CONST16]         = &&op_OP_CONST16,
        [OP_CLOSURE]         = &&op_OP_CLOSURE,
        [OP_CLOSURE16]       = &&op_OP_CLOSURE16,
        [OP_TRUE]            = &&op_OP_TRUE,
        [OP_FALSE]           = &&op_OP_FALSE,
        [OP_NONE]            = &&op_OP_NONE,
        [OP_POP]             = &&op_OP_POP,
        [OP_DUP]             = &&op_OP_DUP,
        [OP_DUP2]            = &&op_OP_DUP2,
        [OP_TO_BOOL]         = &&op_OP_TO_BOOL,
        [OP_DEFINE]          = &&op_OP_DEFINE,
        [OP_SET]             = &&op_OP_SET,
        [OP_GET]             = &&op_OP_GET,
        [OP_IS_SET_LOCAL]    = &&op_OP_IS_SET_LOCAL,
        [OP_GET_SLOT]        = &&op_OP_GET_SLOT,
        [OP_SET_SLOT]        = &&op_OP_SET_SLOT,
        [OP_APPEND]          = &&op_OP_APPEND,
        [OP_APPEND_SLOT]     = &&op_OP_APPEND_SLOT,
        [OP_ADD]             = &&op_OP_ADD,
        [OP_SUB]             = &&op_OP_SUB,
        [OP_MUL]             = &&op_OP_MUL,
        [OP_DIV]             = &&op_OP_DIV,
        [OP_MOD]             = &&op_OP_MOD,
        [OP_EQ]              = &&op_OP_EQ,
        [OP_NEQ]             = &&op_OP_NEQ,
        [OP_LT]              = &&op_OP_LT,
        [OP_GT]              = &&op_OP_GT,
        [OP_LTE]             = &&op_OP_LTE,
        [OP_GTE]             = &&op_OP_GTE,
        [OP_CASE_EQ]         = &&op_OP_CASE_EQ,
        [OP_NOT]             = &&op_OP_NOT,
        [OP_NEG]             = &&op_OP_NEG,
        [OP_CAT]             = &&op_OP_CAT,
        [OP_JMP]             = &&op_OP_JMP,
        [OP_LOOP]            = &&op_OP_LOOP,
        [OP_JMP_FALSE]       = &&op_OP_JMP_FALSE,
        [OP_JMP_TRUE]        = &&op_OP_JMP_TRUE,
        [OP_CALL]            = &&op_OP_CALL,
        [OP_RETURN]          = &&op_OP_RETURN,
        [OP_RETURN_NONE]     = &&op_OP_RETURN_NONE,
        [OP_PRINT]           = &&op_OP_PRINT,
        [OP_PRINT_INLINE]    = &&op_OP_PRINT_INLINE,
        [OP_READ]            = &&op_OP_READ,
        [OP_EXIT]            = &&op_OP_EXIT,
        [OP_MAKE_LIST]       = &&op_OP_MAKE_LIST,
        [OP_MAKE_MAP]        = &&op_OP_MAKE_MAP,
        [OP_GET_INDEX]       = &&op_OP_GET_INDEX,
        [OP_GET_INDEX_VAR]   = &&op_OP_GET_INDEX_VAR,
        [OP_INDEX_ASSIGN]    = &&op_OP_INDEX_ASSIGN,
        [OP_INDEX_ASSIGN_PATH]       = &&op_OP_INDEX_ASSIGN_PATH,
        [OP_INDEX_ASSIGN_PATH_STACK] = &&op_OP_INDEX_ASSIGN_PATH_STACK,
        [OP_JIT_TRY]         = &&op_OP_JIT_TRY,
        [OP_JIT_LOOP]        = &&op_OP_JIT_LOOP,
        [OP_SJIT]            = &&op_OP_SJIT,
        [OP_SJIT_FUNC]       = &&op_OP_SJIT_FUNC,
        [OP_SJIT_LOOP]       = &&op_OP_SJIT_LOOP,
        [OP_SJIT_BLOCK]      = &&op_OP_SJIT_BLOCK,
        [OP_PUSH_LIST]       = &&op_OP_PUSH_LIST,
        [OP_LIST_POP]        = &&op_OP_LIST_POP,
        [OP_LIST_FIRST]      = &&op_OP_LIST_FIRST,
        [OP_LIST_LAST]       = &&op_OP_LIST_LAST,
        [OP_LIST_SORT]       = &&op_OP_LIST_SORT,
        [OP_LIST_SLICE]      = &&op_OP_LIST_SLICE,
        [OP_LIST_MERGE]      = &&op_OP_LIST_MERGE,
        [OP_LIST_AT]         = &&op_OP_LIST_AT,
        [OP_LIST_TYPE]       = &&op_OP_LIST_TYPE,
        [OP_LIST_TYPED]      = &&op_OP_LIST_TYPED,
        [OP_MAP_GEN_SNAP]    = &&op_OP_MAP_GEN_SNAP,
        [OP_MAP_GEN_CHECK]   = &&op_OP_MAP_GEN_CHECK,
        [OP_MAP_GEN_SNAP_VAR]  = &&op_OP_MAP_GEN_SNAP_VAR,
        [OP_MAP_GEN_CHECK_VAR] = &&op_OP_MAP_GEN_CHECK_VAR,
        [OP_MAP_GET]         = &&op_OP_MAP_GET,
        [OP_MAP_HAS]         = &&op_OP_MAP_HAS,
        [OP_MAP_DEL]         = &&op_OP_MAP_DEL,
        [OP_MAP_DEL_VAR]     = &&op_OP_MAP_DEL_VAR,
        [OP_MAP_KEYS]        = &&op_OP_MAP_KEYS,
        [OP_MAP_VALS]        = &&op_OP_MAP_VALS,
        [OP_MAP_LEN]         = &&op_OP_MAP_LEN,
        [OP_MAP_MERGE]       = &&op_OP_MAP_MERGE,
        [OP_PUSH_SCOPE]      = &&op_OP_PUSH_SCOPE,
        [OP_POP_SCOPE]       = &&op_OP_POP_SCOPE,
        [OP_LEN]             = &&op_OP_LEN,
        [OP_LEN_VAR]         = &&op_OP_LEN_VAR,
        [OP_STR_BYTES]       = &&op_OP_STR_BYTES,
        [OP_TYPE_OF_VAR]     = &&op_OP_TYPE_OF_VAR,
        [OP_STR_CONV]        = &&op_OP_STR_CONV,
        [OP_INT_CONV]        = &&op_OP_INT_CONV,
        [OP_FLOAT_CONV]      = &&op_OP_FLOAT_CONV,
        [OP_TYPE_OF]         = &&op_OP_TYPE_OF,
        [OP_IN]              = &&op_OP_IN,
        [OP_PROBE]           = &&op_OP_PROBE,
        [OP_PROBE_SCOPE]     = &&op_OP_PROBE_SCOPE,
        [OP_STR_UPPER]       = &&op_OP_STR_UPPER,
        [OP_STR_LOWER]       = &&op_OP_STR_LOWER,
        [OP_STR_CHAR]        = &&op_OP_STR_CHAR,
        [OP_STR_SPLIT]       = &&op_OP_STR_SPLIT,
        [OP_STR_HAS]         = &&op_OP_STR_HAS,
        [OP_STR_TRIM]        = &&op_OP_STR_TRIM,
        [OP_STR_REPLACE]     = &&op_OP_STR_REPLACE,
        [OP_STR_STARTS_WITH] = &&op_OP_STR_STARTS_WITH,
        [OP_STR_ENDS_WITH]   = &&op_OP_STR_ENDS_WITH,
        [OP_STR_INDEX]       = &&op_OP_STR_INDEX,
        [OP_STR_JOIN]        = &&op_OP_STR_JOIN,
        [OP_STR_REPEAT]      = &&op_OP_STR_REPEAT,
        [OP_STR_FMT]         = &&op_OP_STR_FMT,
        [OP_SQRT]            = &&op_OP_SQRT,
        [OP_POW]             = &&op_OP_POW,
        [OP_ABS]             = &&op_OP_ABS,
        [OP_FLOOR]           = &&op_OP_FLOOR,
        [OP_CEIL]            = &&op_OP_CEIL,
        [OP_NUM_ROUND]       = &&op_OP_NUM_ROUND,
        [OP_NUM_RAND]        = &&op_OP_NUM_RAND,
        [OP_NUM_LOG]         = &&op_OP_NUM_LOG,
        [OP_NUM_EXP]         = &&op_OP_NUM_EXP,
        [OP_NUM_SIGMOID]     = &&op_OP_NUM_SIGMOID,
        [OP_NUM_TANH]        = &&op_OP_NUM_TANH,
        [OP_NUM_RELU]        = &&op_OP_NUM_RELU,
        [OP_TIME]            = &&op_OP_TIME,
        [OP_READ_FILE]       = &&op_OP_READ_FILE,
        [OP_WRITE_FILE]      = &&op_OP_WRITE_FILE,
        [OP_IO_EXISTS]       = &&op_OP_IO_EXISTS,
        [OP_IO_DELETE]       = &&op_OP_IO_DELETE,
        [OP_APPEND_FILE]     = &&op_OP_APPEND_FILE,
        [OP_SYS_MEM_FREE]    = &&op_OP_SYS_MEM_FREE,
        [OP_SYS_SLEEP]       = &&op_OP_SYS_SLEEP,
        [OP_SYS_CPU_COUNT]   = &&op_OP_SYS_CPU_COUNT,
        [OP_SYS_TIME_MS]     = &&op_OP_SYS_TIME_MS,
        [OP_SYS_ARGS]        = &&op_OP_SYS_ARGS,
        [OP_TRY]             = &&op_OP_TRY,
        [OP_POP_TRY]         = &&op_OP_POP_TRY,
        [OP_ASSERT]          = &&op_OP_ASSERT,
        [OP_ASSERT_CMP]      = &&op_OP_ASSERT_CMP,
        [OP_NULLISH]         = &&op_OP_NULLISH,
        [OP_SWAP]            = &&op_OP_SWAP,
        [OP_THROTTLE]        = &&op_OP_THROTTLE,
        [OP_IMPORT]          = &&op_OP_IMPORT,
        [OP_SELECTIVE_IMPORT]= &&op_OP_SELECTIVE_IMPORT,
        [OP_HELP]            = &&op_OP_HELP,
        [OP_EVAL]            = &&op_OP_EVAL,
        [OP_JSON_PARSE]      = &&op_OP_JSON_PARSE,
        [OP_JSON_STRINGIFY]  = &&op_OP_JSON_STRINGIFY,
        [OP_JSON_STRINGIFY_VAR] = &&op_OP_JSON_STRINGIFY_VAR,
        [OP_PUSH_INTO]       = &&op_OP_PUSH_INTO,
        [OP_FOREIGN_FUNC]    = &&op_OP_FOREIGN_FUNC,
        [OP_FFI_ERRNO]       = &&op_OP_FFI_ERRNO,
        [OP_DEFINE_SLOT]     = &&op_OP_DEFINE_SLOT,
        [OP_GET_INDEX_SLOT]  = &&op_OP_GET_INDEX_SLOT,
        [OP_HALT]            = &&op_OP_HALT,
        [OP_BREAK]           = &&op_OP_BREAK,
        [OP_CONTINUE]        = &&op_OP_CONTINUE,
        [OP_LIST_POP_STACK]  = &&op_OP_LIST_POP_STACK,
        [OP_LIST_SORT_STACK] = &&op_OP_LIST_SORT_STACK,
        [OP_NET_TCP]          = &&op_OP_NET_TCP,
        [OP_NET_BIND]         = &&op_OP_NET_BIND,
        [OP_NET_LISTEN]       = &&op_OP_NET_LISTEN,
        [OP_NET_ACCEPT]       = &&op_OP_NET_ACCEPT,
        [OP_NET_CONNECT]      = &&op_OP_NET_CONNECT,
        [OP_NET_SEND]         = &&op_OP_NET_SEND,
        [OP_NET_RECV]         = &&op_OP_NET_RECV,
        [OP_NET_CLOSE]        = &&op_OP_NET_CLOSE,
        [OP_NET_SETTIMEOUT]   = &&op_OP_NET_SETTIMEOUT,
        [OP_NET_SETHEARTBEAT] = &&op_OP_NET_SETHEARTBEAT,
        [OP_NET_FLUSH]        = &&op_OP_NET_FLUSH,
        [OP_NET_SEND_FILE]    = &&op_OP_NET_SEND_FILE,
        [OP_NET_RECV_FILE]    = &&op_OP_NET_RECV_FILE,
        [OP_NET_LOCAL_PORT]   = &&op_OP_NET_LOCAL_PORT,
        [OP_NET_CHUNK]        = &&op_OP_NET_CHUNK,
        [OP_NET_NEGOTIATE]    = &&op_OP_NET_NEGOTIATE,
        [OP_NET_TEST_DROP]    = &&op_OP_NET_TEST_DROP,
        [OP_NET_TEST_DUP]     = &&op_OP_NET_TEST_DUP,
        [OP_NET_TEST_FD]      = &&op_OP_NET_TEST_FD,
        [OP_NET_TEST_RAW]     = &&op_OP_NET_TEST_RAW,
        [OP_NET_TEST_LEGACY]  = &&op_OP_NET_TEST_LEGACY,
        [OP_PROC_RUN]         = &&op_OP_PROC_RUN,
    };


#define READ_BYTE()  (*ip++)
#define READ_U16()   (ip += 2, read_u16(ip[-2], ip[-1]))
#define CURR_LINE()  (frame->chunk->lines[(int)(ip - frame->chunk->code) - 1])
#define CURR_COL()   (frame->chunk->cols[(int)(ip - frame->chunk->code) - 1])

    uint8_t op;
    const int profiling = vm->profiling;
#define DISPATCH() do { op = READ_BYTE(); \
        g_vm_col = CURR_COL(); \
        if (profiling) g_prof_ops[op]++; \
        goto *dispatch_table[op]; } while(0)
    DISPATCH();

            /* ── Constants / literals ── */
            op_OP_CONST: {
                int idx = READ_BYTE();
                PUSH(value_clone_fast(frame->chunk->consts[idx]));
                DISPATCH();
            }
            op_OP_CONST16: {
                int idx = READ_U16();
                PUSH(value_clone_fast(frame->chunk->consts[idx]));
                DISPATCH();
            }
            op_OP_CLOSURE: {
                int idx = READ_BYTE();
                BloomValue fn = value_clone(frame->chunk->consts[idx]);
                fn.func.closure_env = env_retain(vm->env);
                fn.func.closure_weak = 0;
                PUSH(fn);
                DISPATCH();
            }
            op_OP_CLOSURE16: {
                int idx = READ_U16();
                BloomValue fn = value_clone(frame->chunk->consts[idx]);
                fn.func.closure_env = env_retain(vm->env);
                fn.func.closure_weak = 0;
                PUSH(fn);
                DISPATCH();
            }
            op_OP_TRUE:  PUSH(val_bool(1)); DISPATCH();
            op_OP_FALSE: PUSH(val_bool(0)); DISPATCH();
            op_OP_NONE:  PUSH(val_none()); DISPATCH();

            /* ── Stack ops ── */
            op_OP_POP:
                if (vm->stack_top > vm->stack) {
                    BloomValue v = POP();
                    value_drop(&v);
                }
                DISPATCH();

            op_OP_DUP: {
                BloomValue top = value_clone(PEEK(0));
                PUSH(top);
                DISPATCH();
            }
            op_OP_DUP2: {
                /* [a, b] -> [a, b, a, b] (used by assert's comparison form
                   so each operand is evaluated exactly once). */
                BloomValue a = value_clone(PEEK(1));
                BloomValue b = value_clone(PEEK(0));
                PUSH(a);
                PUSH(b);
                DISPATCH();
            }

            op_OP_TO_BOOL: {
                BloomValue v = POP();
                int t = value_truthy(v);
                value_drop(&v);
                PUSH(val_bool(t));
                DISPATCH();
            }

            /* ── Variables ── */
            op_OP_DEFINE: {
                int idx = READ_BYTE();
                BloomValue v = POP();
                if (v.type == VAL_FUNC && v.func.closure_env == vm->env && !v.func.closure_weak) {
                    /* Self-capturing binding inside its own env is a weak edge;
                       avoids a refcount cycle for recursive functions. */
                    v.func.closure_weak = 1;
                    env_release(vm->env);
                }
                /* Round 4, item E: env_set_local_move() resolves ownership of
                   v before any memory-limit abort can escape (*v is VAL_NONE
                   on abort: stored in the env chain or released inside), so
                   the cleanup only tags the site. */
                ErrorGuard dg;
                error_guard_push(&dg);
                if (setjmp(dg.jmp) != 0) {
                    error_guard_pop(&dg);
                    ABORT_SITE("OP_DEFINE");
                    error_rethrow();
                }
                env_set_local_move(vm->env, frame->chunk->names[idx], &v);
                error_guard_pop(&dg);
                DISPATCH();
            }
            op_OP_SET: {
#if BLOOMX_SLOT_STATS
                g_name_set++;
#endif
                int idx = READ_BYTE();
                BloomValue v = POP();
                const char *sname = frame->chunk->names[idx];
                if (v.type == VAL_FUNC && v.func.closure_env == vm->env && !v.func.closure_weak &&
                    env_has_local(vm->env, sname)) {
                    v.func.closure_weak = 1;
                    env_release(vm->env);
                }
                /* Assignment never creates a binding.  The compiler rejects
                   assignments to undeclared names; this guard covers the
                   dynamic cases (captured names, resonate-merged scopes)
                   where the binding can still be missing at runtime. */
                if (!env_assign_move(vm->env, sname, &v)) {
                    value_drop(&v);
                    error_runtime(vm, CURR_LINE(), CURR_COL(), "undefined variable '%s'", sname);
                }
                DISPATCH();
            }
            op_OP_GET: {
#if BLOOMX_SLOT_STATS
                g_name_get++;
#endif
                int idx = READ_BYTE();
                const char *name = frame->chunk->names[idx];
                BloomValue v = vm_get_var_h(vm->env, name, frame->chunk->name_hashes[idx],
                                            CURR_LINE(), vm);
                PUSH(v);
                DISPATCH();
            }
            op_OP_GET_SLOT: {
                /* u8 depth, u8 creation ordinal, u8 name index.  The slot
                   (depth, ordinal) is re-validated against the live env;
                   any mismatch falls back to the ordinary name lookup. */
                int depth = READ_BYTE();
                int ord   = READ_BYTE();
                int idx   = READ_BYTE();
                const char *name = frame->chunk->names[idx];
                BloomValue *p = env_slot_ptr_fast(vm->env, depth, ord, name);
                if (p) {
#if BLOOMX_SLOT_STATS
                    g_slot_get_hit++;
#endif
                    PUSH(value_clone_fast(*p));
                    DISPATCH();
                }
#if BLOOMX_SLOT_STATS
                g_slot_get_fallback++;
#endif
                BloomValue v = vm_get_var_h(vm->env, name, frame->chunk->name_hashes[idx],
                                            CURR_LINE(), vm);
                PUSH(v);
                DISPATCH();
            }
            op_OP_SET_SLOT: {
                int depth = READ_BYTE();
                int ord   = READ_BYTE();
                int idx   = READ_BYTE();
                BloomValue v = POP();
                const char *sname = frame->chunk->names[idx];
                if (v.type == VAL_FUNC && v.func.closure_env == vm->env && !v.func.closure_weak &&
                    env_has_local(vm->env, sname)) {
                    v.func.closure_weak = 1;
                    env_release(vm->env);
                }
                if (env_assign_slot_move_fast(vm->env, depth, ord, sname, &v)) {
#if BLOOMX_SLOT_STATS
                    g_slot_set_hit++;
#endif
                    DISPATCH();
                }
#if BLOOMX_SLOT_STATS
                g_slot_set_fallback++;
#endif
                if (env_assign_move(vm->env, sname, &v))
                    DISPATCH();
                value_drop(&v);
                error_runtime(vm, CURR_LINE(), CURR_COL(), "undefined variable '%s'", sname);
            }
            op_OP_APPEND: op_OP_APPEND_SLOT: {
                /* `s = s + R`.  Stack: [old value of s (L), R].  When the
                   variable still holds L's string and L is its only extra
                   owner (refs == 2: the variable + the stack copy) the bytes
                   are appended into the variable's buffer in place, doubling
                   capacity as needed.  Everything else (shared or interned
                   string, non-string operands, R changed s) follows the
                   ordinary `+` rules.  Pushes the new value for the OP_SET /
                   OP_SET_SLOT that follows. */
                int depth = 0, ord = 0, idx;
                if (op == OP_APPEND_SLOT) {
                    depth = READ_BYTE();
                    ord   = READ_BYTE();
                    idx   = READ_BYTE();
                } else {
                    idx = READ_BYTE();
                }
                const char *aname = frame->chunk->names[idx];
                int aln = CURR_LINE();
                BloomValue R = POP();
                BloomValue L = POP();
                BloomValue aresult;
                /* Numeric fast path: no variable lookup is needed because the
                   following SET[_SLOT] stores the result anyway. */
                if (L.type == VAL_INT && R.type == VAL_INT) {
                    long long r;
                    if (__builtin_add_overflow(L.i, R.i, &r))
                        error_runtime(vm, aln, g_vm_col,
                                      "integer overflow in addition");
                    PUSH(val_int(r));
                    DISPATCH();
                }
                if (L.type == VAL_FLOAT && R.type == VAL_FLOAT) {
                    PUSH(val_float(L.f + R.f));
                    DISPATCH();
                }
                BloomValue *volatile dst = NULL;
                if (op == OP_APPEND_SLOT)
                    dst = env_slot_ptr_fast(vm->env, depth, ord, aname);
                if (!dst)
                    dst = env_get_ptr(vm->env, aname);
                if (dst && L.type == VAL_STR && R.type == VAL_STR &&
                    dst->type == VAL_STR && dst->s == L.s && L.s != NULL) {
                    BxStrHdr *h = ((BxStrHdr *)L.s) - 1;
                    if (h->refs == 2) {
                        /* Drop the stack's reference; the variable keeps the
                           single reference the in-place append requires. */
                        bx_str_release(L.s);
                        L.type = VAL_NONE; L.s = NULL;
                        {
                            /* The in-place append grows by bx_realloc, which
                               can raise an uncatchable memory-limit longjmp;
                               R has been popped and is released before
                               unwinding.  dst->s still owns the old buffer on
                               that path. */
                            ErrorGuard ag;
                            volatile int grown;
                            error_guard_push(&ag);
                            if (setjmp(ag.jmp) != 0) {
                                error_guard_pop(&ag);
                                value_drop(&R);
                                ABORT_SITE(op == OP_APPEND_SLOT ? "OP_APPEND_SLOT" : "OP_APPEND");
                                error_rethrow();
                            }
                            grown = bx_str_append_inplace(&dst->s, R.s, strlen(R.s));
                            error_guard_pop(&ag);
                            if (grown) {
                                value_drop(&R);
                                PUSH(value_clone(*dst));
                                DISPATCH();
                            }
                        }
                        L = value_clone(*dst);   /* growth refused: rebuild */
                    }
                }
                {
                    /* vm_add_generic()'s bx_str_concat() can raise an
                       uncatchable memory-limit longjmp after L/R were popped,
                       so release both operands before unwinding.  Its own
                       normal / catchable-error returns have already dropped
                       them and value_drop() is idempotent, so this cleanup
                       is safe on every path. */
                    ErrorGuard vg;
                    error_guard_push(&vg);
                    if (setjmp(vg.jmp) != 0) {
                        error_guard_pop(&vg);
                        value_drop(&L);
                        value_drop(&R);
                        ABORT_SITE(op == OP_APPEND_SLOT ? "OP_APPEND_SLOT" : "OP_APPEND");
                        error_rethrow();
                    }
                    aresult = vm_add_generic(vm, L, R, aln);
                    error_guard_pop(&vg);
                }
                PUSH(aresult);
                DISPATCH();
            }
            op_OP_IS_SET_LOCAL: {
                int idx = READ_BYTE();
                const char *name = frame->chunk->names[idx];
                PUSH(val_bool(env_has_local(vm->env, name)));
                DISPATCH();
            }

            /* ── Arithmetic / comparison ── */
            op_OP_ADD: op_OP_CAT: op_OP_SUB: op_OP_MUL:
            op_OP_DIV: op_OP_MOD:
            op_OP_EQ:  op_OP_NEQ: op_OP_CASE_EQ:
            op_OP_LT:  op_OP_GT: op_OP_LTE: op_OP_GTE: {
                int ln = CURR_LINE();
                BloomValue R = POP();
                BloomValue L = POP();
                BloomValue result;

                /* String concat for + */
                if (op == OP_ADD && L.type == VAL_STR && R.type == VAL_STR) {
                    /* bx_str_concat() can raise an uncatchable memory-limit
                       longjmp; L and R have been popped, so release them
                       before unwinding. */
                    BloomValue volatile vres;
                    ErrorGuard cg;
                    error_guard_push(&cg);
                    if (setjmp(cg.jmp) != 0) {
                        error_guard_pop(&cg);
                        value_drop(&L); value_drop(&R);
                        ABORT_SITE("OP_ADD");
                        error_rethrow();
                    }
                    vres.type = VAL_STR;
                    vres.s = bx_str_concat(L.s, R.s);
                    error_guard_pop(&cg);
                    result = vres;
                    value_drop(&L); value_drop(&R);
                    PUSH(result);
                    DISPATCH();
                }

                /* String comparisons */
                if (L.type == VAL_STR && R.type == VAL_STR) {
                    int cmp = strcmp(L.s, R.s);
                    switch (op) {
                        case OP_EQ: case OP_CASE_EQ: result = val_bool(cmp == 0); break;
                        case OP_NEQ: result = val_bool(cmp != 0); break;
                        case OP_LT:  result = val_bool(cmp <  0); break;
                        case OP_GT:  result = val_bool(cmp >  0); break;
                        case OP_LTE: result = val_bool(cmp <= 0); break;
                        case OP_GTE: result = val_bool(cmp >= 0); break;
                        default:
                            value_drop(&L); value_drop(&R);
                            error_runtime(vm, ln, CURR_COL(), "operator not supported on strings");
                            result = val_none(); break;
                    }
                    value_drop(&L); value_drop(&R);
                    PUSH(result);
                    DISPATCH();
                }

                /* Bool equality */
                if (L.type == VAL_BOOL && R.type == VAL_BOOL) {
                    if      (op == OP_EQ || op == OP_CASE_EQ) result = val_bool(L.b == R.b);
                    else if (op == OP_NEQ) result = val_bool(L.b != R.b);
                    else { value_drop(&L); value_drop(&R); error_runtime(vm, ln, CURR_COL(), "operator not supported on bools"); result = val_none(); }
                    value_drop(&L); value_drop(&R);
                    PUSH(result);
                    DISPATCH();
                }

                /* Numeric */
                if ((L.type == VAL_INT || L.type == VAL_FLOAT) &&
                    (R.type == VAL_INT || R.type == VAL_FLOAT)) {
                    int both_int = L.type == VAL_INT && R.type == VAL_INT;
                    switch (op) {
                        case OP_ADD:
                            if (both_int) {
                                long long r;
                                if (__builtin_add_overflow(L.i, R.i, &r)) {
                                    value_drop(&L); value_drop(&R);
                                    error_runtime(vm, ln, CURR_COL(), "integer overflow in addition");
                                }
                                result = val_int(r);
                            } else result = val_float(to_float_vm(L) + to_float_vm(R));
                            break;
                        case OP_SUB:
                            if (both_int) {
                                long long r;
                                if (__builtin_sub_overflow(L.i, R.i, &r)) {
                                    value_drop(&L); value_drop(&R);
                                    error_runtime(vm, ln, CURR_COL(), "integer overflow in subtraction");
                                }
                                result = val_int(r);
                            } else result = val_float(to_float_vm(L) - to_float_vm(R));
                            break;
                        case OP_MUL:
                            if (both_int) {
                                long long r;
                                if (__builtin_mul_overflow(L.i, R.i, &r)) {
                                    value_drop(&L); value_drop(&R);
                                    error_runtime(vm, ln, CURR_COL(), "integer overflow in multiplication");
                                }
                                result = val_int(r);
                            } else result = val_float(to_float_vm(L) * to_float_vm(R));
                            break;
                        case OP_DIV:
                            if ((both_int && R.i == 0) || (!both_int && to_float_vm(R) == 0.0)) {
                                value_drop(&L); value_drop(&R);
                                error_runtime(vm, ln, CURR_COL(), "division by zero");
                            }
                            if (both_int && L.i == LLONG_MIN && R.i == -1) {
                                value_drop(&L); value_drop(&R);
                                error_runtime(vm, ln, CURR_COL(), "integer overflow in division");
                            }
                            result = both_int ? val_int(L.i / R.i) : val_float(to_float_vm(L) / to_float_vm(R)); break;
                        case OP_MOD:
                            if (!both_int) {
                                value_drop(&L); value_drop(&R);
                                error_runtime(vm, ln, CURR_COL(), "'%%' requires integers");
                            }
                            if (R.i == 0) {
                                value_drop(&L); value_drop(&R);
                                error_runtime(vm, ln, CURR_COL(), "modulo by zero");
                            }
                            if (L.i == LLONG_MIN && R.i == -1) {
                                value_drop(&L); value_drop(&R);
                                error_runtime(vm, ln, CURR_COL(), "integer overflow in modulo");
                            }
                            result = val_int(L.i % R.i); break;
                        case OP_EQ: case OP_CASE_EQ: case OP_NEQ: case OP_LT: case OP_GT:
                        case OP_LTE: case OP_GTE: {
                            int o = num_cmp(L, R);   /* exact; 2 = unordered (NaN) */
                            switch (op) {
                                case OP_EQ: case OP_CASE_EQ: result = val_bool(o == 0); break;
                                case OP_NEQ: result = val_bool(o != 0); break;
                                case OP_LT:  result = val_bool(o == -1); break;
                                case OP_GT:  result = val_bool(o == 1); break;
                                case OP_LTE: result = val_bool(o == -1 || o == 0); break;
                                default:     result = val_bool(o == 1 || o == 0); break;
                            }
                            break;
                        }
                        default: result = val_none(); break;
                    }
                    value_drop(&L); value_drop(&R);
                    PUSH(result);
                    DISPATCH();
                }

                /* Deep equality for lists/maps, plus none comparisons */
                if ((op == OP_EQ || op == OP_NEQ || op == OP_CASE_EQ) &&
                    (L.type == VAL_LIST || L.type == VAL_MAP || L.type == VAL_NONE ||
                     L.type == VAL_HANDLE ||
                     R.type == VAL_LIST || R.type == VAL_MAP || R.type == VAL_NONE ||
                     R.type == VAL_HANDLE)) {
                    int eq = value_equals(L, R);
                    value_drop(&L); value_drop(&R);
                    PUSH(val_bool(op == OP_NEQ ? !eq : eq));
                    DISPATCH();
                }

                value_drop(&L); value_drop(&R);
                /* Equality never raises on mismatched types: `==` / `switch
                   case` compare values of different types as "not equal" and
                   `!=` as "not equal" -> true.  Ordering comparisons (`<|`,
                   `|>`, `<=`, `>=`) and arithmetic still raise the
                   type-mismatch error below. */
                if (op == OP_EQ || op == OP_CASE_EQ) {
                    PUSH(val_bool(0));
                    DISPATCH();
                }
                if (op == OP_NEQ) {
                    PUSH(val_bool(1));
                    DISPATCH();
                }
                error_runtime(vm, ln, CURR_COL(), "type mismatch in binary operation");
                DISPATCH();
            }

            /* ── 'in' operator ── */
            op_OP_IN: {
                int ln = CURR_LINE();
                int found = 0;
                BloomValue haystack = POP();
                BloomValue needle = POP();

                if (haystack.type == VAL_LIST) {
                    for (int i = 0; i < haystack.list.len; i++) {
                        if (value_equals(haystack.list.items[i], needle)) {
                            found = 1;
                            break;
                        }
                    }
                } else if (haystack.type == VAL_STR && needle.type == VAL_STR) {
                    found = strstr(haystack.s, needle.s) != NULL;
                } else if (haystack.type == VAL_MAP && needle.type == VAL_STR) {
                    found = map_has(&haystack, needle.s);
                } else {
                    value_drop(&haystack);
                    value_drop(&needle);
                    error_runtime(vm, ln, CURR_COL(), "E300: right side of 'in' must be a list, str, or map");
                }

                value_drop(&haystack);
                value_drop(&needle);
                PUSH(val_bool(found));
                DISPATCH();
            }

            /* ── probe ── */
            op_OP_PROBE: {
                int name_idx = READ_BYTE();
                const char *name = frame->chunk->names[name_idx];
                BloomValue v = POP();

                /* Round 4, item E: value_print() builds a display string with
                   bx_malloc / bx_realloc; drop the popped operand on abort. */
                ErrorGuard pg;
                error_guard_push(&pg);
                if (setjmp(pg.jmp) != 0) {
                    error_guard_pop(&pg);
                    value_drop(&v);
                    ABORT_SITE("OP_PROBE");
                    error_rethrow();
                }
                printf("[%s : %s] = ", name, value_type_name(v.type));
                value_print(v);
                error_guard_pop(&pg);
                printf("\n");

                value_drop(&v);
                DISPATCH();
            }
            op_OP_PROBE_SCOPE:
                printf("[scope dump]\n");
                env_dump(vm->env);
                DISPATCH();

            /* ── Unary ── */
            op_OP_NEG: {
                BloomValue v = POP();
                if (v.type == VAL_INT) {
                    if (v.i == LLONG_MIN) {
                        error_runtime(vm, CURR_LINE(), CURR_COL(), "integer overflow in unary '-'");
                    }
                    PUSH(val_int(-v.i));
                }
                else if (v.type == VAL_FLOAT) PUSH(val_float(-v.f));
                else { value_drop(&v); error_runtime(vm, CURR_LINE(), CURR_COL(), "unary '-' requires a number"); }
                value_drop(&v);
                DISPATCH();
            }
            op_OP_NOT: {
                BloomValue v = POP();
                int t = value_truthy(v);
                value_drop(&v);
                PUSH(val_bool(!t));
                DISPATCH();
            }

            /* ── Control flow ── */
            op_OP_JMP: {
                uint16_t offset = READ_U16();
                ip += offset;
                DISPATCH();
            }
            op_OP_LOOP: {
                uint16_t offset = READ_U16();
                ip -= offset;
                /* P1 time-limit checkpoint (interpreter): one TLS pointer
                   test + byte load, only for limited instances. */
                if (g_bx_limit_flag &&
                    __atomic_load_n(g_bx_limit_flag, __ATOMIC_ACQUIRE))
                    bx_limit_exceeded(vm, CURR_LINE(), CURR_COL());
                DISPATCH();
            }
            op_OP_JMP_FALSE: {
                uint16_t offset = READ_U16();
                BloomValue v = POP();
                int t = value_truthy(v);
                value_drop(&v);
                if (!t) ip += offset;
                DISPATCH();
            }
            op_OP_JMP_TRUE: {
                uint16_t offset = READ_U16();
                BloomValue v = POP();
                int t = value_truthy(v);
                value_drop(&v);
                if (t) ip += offset;
                DISPATCH();
            }

            /* ── try/catch (Stage 13) ── */
            op_OP_TRY: {
                uint16_t catch_offset = READ_U16();
                int slot = vm->try_depth;
                if (slot >= 16) {
                    error_runtime(vm, CURR_LINE(), CURR_COL(), "too many nested try blocks");
                }
                vm->try_ips[slot]    = (int)(ip - frame->chunk->code) + (int)catch_offset;
                vm->try_frames[slot] = vm->frame_count - 1;
                vm->try_envs[slot]   = vm->env;
                vm->try_stack_tops[slot] = vm->stack_top;
                vm->try_depth = slot + 1;
                g_bx_try_depth = slot;
                ErrorGuard *try_guard = &vm->try_guards[slot];
                /* Marked as a try guard so the uncatchable time limit (E901)
                   unwinds past it instead of being caught by this catch. */
                error_guard_push_try(try_guard);
                if (setjmp(try_guard->jmp) != 0) {
                    /* Error thrown (possibly in a callee): restore the frame,
                       instruction pointer, environment chain, and value stack
                       captured when this try block was entered. Derive the
                       active slot from VM state, not from locals (including a
                       guard pointer) that an inner try may have overwritten
                       before longjmp. */
                    int caught = vm->try_depth - 1;
                    if (caught < 0) caught = 0;
                    if (caught > 15) caught = 15;
                    error_guard_pop(&vm->try_guards[caught]);
                    int fi = vm->try_frames[caught];
                    Env *saved_env = vm->try_envs[caught];
                    BloomValue *saved_top = vm->try_stack_tops[caught];

                    /* Release any callee frames / environments / chunk references. */
                    vm_release_frame_envs(vm, vm->frame_count - 1, fi);
                    while (vm->frame_count > fi + 1) {
                        vm->frame_count--;
                        CallFrame *dead = &vm->frames[vm->frame_count];
                        if (dead->owns_chunk) {
                            chunk_release(dead->chunk);
                            dead->owns_chunk = 0;
                            dead->chunk = NULL;
                        }
                    }
                    frame = &vm->frames[fi];
                    ip = frame->chunk->code + vm->try_ips[caught];
                    frame->ip = ip;

                    while (vm->env && vm->env != saved_env) {
                        Env *p = vm->env->parent;
                        env_release(vm->env);
                        vm->env = p;
                    }
                    if (!vm->env) vm->env = saved_env;

                    while (vm->stack_top > saved_top) {
                        BloomValue tmp = POP();
                        value_drop(&tmp);
                    }

                    vm->try_depth = caught;
                    g_bx_try_depth = vm->try_depth - 1;
                    uint8_t name_idx = READ_BYTE();
                    const char *var_name = frame->chunk->names[name_idx];
                    BloomValue err_val = val_str(g_bx_last_error);
                    env_set_local(vm->env, var_name, err_val);
                    value_drop(&err_val);
                }
                DISPATCH();
            }
            op_OP_POP_TRY: {
                if (vm->try_depth > 0) {
                    vm->try_depth--;
                    error_guard_pop(&vm->try_guards[vm->try_depth]);
                }
                g_bx_try_depth = vm->try_depth - 1;
                DISPATCH();
            }
            op_OP_ASSERT: {
                int ln = CURR_LINE();
                BloomValue msg = POP();
                BloomValue cond = POP();
                int truth = value_truthy(cond);
                value_drop(&cond);
                if (!truth) {
                    char err_msg[512];
                    if (msg.type == VAL_STR && msg.s)
                        snprintf(err_msg, sizeof(err_msg), "%s", msg.s);
                    else
                        snprintf(err_msg, sizeof(err_msg), "assertion failed");
                    value_drop(&msg);
                    error_runtime(vm, ln, CURR_COL(), "%s", err_msg);
                }
                value_drop(&msg);
                PUSH(val_none());
                DISPATCH();
            }
            op_OP_ASSERT_CMP: {
                /* Stack: [left, right, cond, msg] — operands evaluated once. */
                int ln = CURR_LINE();
                BloomValue msg = POP();
                BloomValue cond = POP();
                BloomValue right = POP();
                BloomValue left = POP();
                int truth = value_truthy(cond);
                value_drop(&cond);
                if (!truth) {
                    /* Round 4, item E: value_to_str() can raise a memory-limit
                       abort; free the partial strings and drop the popped
                       operands before unwinding. */
                    char err_msg[512];
                    char *volatile left_str = NULL;
                    char *volatile right_str = NULL;
                    ErrorGuard ag;
                    error_guard_push(&ag);
                    if (setjmp(ag.jmp) != 0) {
                        error_guard_pop(&ag);
                        if (right_str) bx_free((void *)right_str);
                        if (left_str) bx_free((void *)left_str);
                        value_drop(&left);
                        value_drop(&right);
                        value_drop(&msg);
                        ABORT_SITE("OP_ASSERT_CMP");
                        error_rethrow();
                    }
                    left_str = value_to_str(left);
                    right_str = value_to_str(right);
                    
                    if (msg.type == VAL_STR && msg.s) {
                        snprintf(err_msg, sizeof(err_msg), "%s\n  left:  %s\n  right: %s", msg.s, (const char *)left_str, (const char *)right_str);
                    } else {
                        snprintf(err_msg, sizeof(err_msg), "assertion failed\n  left:  %s\n  right: %s", (const char *)left_str, (const char *)right_str);
                    }
                    bx_free((void *)left_str);
                    bx_free((void *)right_str);
                    error_guard_pop(&ag);
                    value_drop(&left);
                    value_drop(&right);
                    value_drop(&msg);
                    error_runtime(vm, ln, CURR_COL(), "%s", err_msg);
                }
                value_drop(&left);
                value_drop(&right);
                value_drop(&msg);
                PUSH(val_none());
                DISPATCH();
            }
            op_OP_NULLISH: {
                /* Pop left and right, return left if not none, else right */
                BloomValue right = POP();
                BloomValue left = POP();
                if (left.type == VAL_NONE) {
                    PUSH(right);
                    value_drop(&left);
                } else {
                    PUSH(left);
                    value_drop(&right);
                }
                DISPATCH();
            }
            op_OP_SWAP: {
                /* Pop var2 name, pop var1 name, swap their values */
                int ln = CURR_LINE();
                BloomValue v2_name = POP();
                BloomValue v1_name = POP();
                if (v1_name.type != VAL_STR || v2_name.type != VAL_STR) {
                    value_drop(&v1_name);
                    value_drop(&v2_name);
                    error_runtime(vm, ln, CURR_COL(), "swap() internal error: expected variable names");
                }
                /* Verify both exist before env_get() can error_runtime(), so
                   the popped name strings are dropped on the error path. */
                if (!env_exists(vm->env, v1_name.s)) {
                    char err_msg[256];
                    snprintf(err_msg, sizeof(err_msg), "undefined variable '%s'", v1_name.s);
                    value_drop(&v1_name);
                    value_drop(&v2_name);
                    error_runtime(vm, ln, CURR_COL(), "%s", err_msg);
                }
                if (!env_exists(vm->env, v2_name.s)) {
                    char err_msg[256];
                    snprintf(err_msg, sizeof(err_msg), "undefined variable '%s'", v2_name.s);
                    value_drop(&v1_name);
                    value_drop(&v2_name);
                    error_runtime(vm, ln, CURR_COL(), "%s", err_msg);
                }
                /* Get current values */
                BloomValue val1 = env_get(vm->env, v1_name.s, ln, vm);
                BloomValue val2 = env_get(vm->env, v2_name.s, ln, vm);
                /* Swap them */
                env_set(vm->env, v1_name.s, value_clone(val2));
                env_set(vm->env, v2_name.s, value_clone(val1));
                /* Clean up temporary values and names */
                value_drop(&val1);
                value_drop(&val2);
                value_drop(&v1_name);
                value_drop(&v2_name);
                PUSH(val_none());
                DISPATCH();
            }
            op_OP_PUSH_INTO: {
                int ln = CURR_LINE();
                int arg_count = READ_BYTE();
                int name_idx = READ_BYTE();
                const char *varname = frame->chunk->names[name_idx];

                BloomValue *target = env_get_ptr(vm->env, varname);
                if (!target) error_runtime(vm, ln, CURR_COL(), "':>' target variable '%s' not defined", varname);

                if (arg_count == 1) {
                    BloomValue val = POP();
                    if (target->type == VAL_LIST) {
                        /* Round 4, item E: bx_list_grow() can raise a
                           memory-limit abort while `val` is still owned
                           here; release it before unwinding. */
                        ErrorGuard pig;
                        error_guard_push(&pig);
                        if (setjmp(pig.jmp) != 0) {
                            error_guard_pop(&pig);
                            value_drop(&val);
                            ABORT_SITE("OP_PUSH_INTO");
                            error_rethrow();
                        }
                        int new_len = target->list.len + 1;
                        bx_list_grow(target, new_len);   /* COW when shared */
                        error_guard_pop(&pig);
                        target->list.items[new_len - 1] = val;
                    } else if (target->type == VAL_MAP) {
                        if (val.type != VAL_STR) {
                            value_drop(&val);
                            error_runtime(vm, ln, CURR_COL(), "map key must be a string for ':>'");
                        }
                        /* Round 4, item E: map_set() can raise a
                           memory-limit abort; release the popped key. */
                        ErrorGuard pig;
                        error_guard_push(&pig);
                        if (setjmp(pig.jmp) != 0) {
                            error_guard_pop(&pig);
                            value_drop(&val);
                            ABORT_SITE("OP_PUSH_INTO");
                            error_rethrow();
                        }
                        map_set(target, val.s, val_none());
                        error_guard_pop(&pig);
                        value_drop(&val);
                    } else {
                        value_drop(target);
                        *target = val;
                    }
                } else if (arg_count == 2) {
                    BloomValue second = POP();
                    BloomValue first = POP();
                    if (target->type == VAL_LIST && first.type == VAL_INT) {
                        /* Two-argument list form is (index, value), matching
                           maps' (key, value) order. */
                        long long volatile idx = first.i;
                        if (idx < 0) idx += target->list.len;
                        if (idx < 0 || idx > target->list.len) {
                            value_drop(&first);
                            value_drop(&second);
                            error_runtime(vm, ln, CURR_COL(), "list insert index out of range");
                        }
                        /* Round 4, item E: bx_list_grow() can raise a
                           memory-limit abort while first/second are owned. */
                        ErrorGuard pig;
                        error_guard_push(&pig);
                        if (setjmp(pig.jmp) != 0) {
                            error_guard_pop(&pig);
                            value_drop(&first);
                            value_drop(&second);
                            ABORT_SITE("OP_PUSH_INTO");
                            error_rethrow();
                        }
                        int new_len = target->list.len + 1;
                        bx_list_grow(target, new_len);   /* COW when shared */
                        error_guard_pop(&pig);
                        for (int i = new_len - 1; i > idx; i--)
                            target->list.items[i] = target->list.items[i - 1];
                        target->list.items[idx] = second;
                        value_drop(&first);
                    } else if (target->type == VAL_MAP) {
                        if (first.type != VAL_STR) {
                            value_drop(&first);
                            value_drop(&second);
                            error_runtime(vm, ln, CURR_COL(), "map key must be a string for ':>'");
                        }
                        /* Round 4, item E: see the one-argument map case. */
                        ErrorGuard pig;
                        error_guard_push(&pig);
                        if (setjmp(pig.jmp) != 0) {
                            error_guard_pop(&pig);
                            value_drop(&first);
                            value_drop(&second);
                            ABORT_SITE("OP_PUSH_INTO");
                            error_rethrow();
                        }
                        map_set(target, first.s, second);
                        error_guard_pop(&pig);
                        value_drop(&first);
                        value_drop(&second);
                    } else {
                        value_drop(&first);
                        value_drop(&second);
                        error_runtime(vm, ln, CURR_COL(), "':>' operator not supported for this type");
                    }
                } else {
                    error_runtime(vm, ln, CURR_COL(), "':>' operator requires 1 or 2 values");
                }
                DISPATCH();
            }

            op_OP_THROTTLE: {
                /* Brief sleep (1ms) to prevent CPU hogging in tight loops */
                #ifdef _WIN32
                Sleep(1); /* 1ms on Windows */
                #elif defined(__linux__)
                struct timespec ts = {0, 1000000}; /* 1ms */
                nanosleep(&ts, NULL);
                #else
                usleep(1000); /* 1ms fallback for macOS/Unix */
                #endif
                DISPATCH();
            }

            op_OP_BREAK:
            op_OP_CONTINUE: {
                uint8_t hi = READ_BYTE();
                uint8_t lo = READ_BYTE();
                int16_t off = read_i16(hi, lo);
                ip += off;
                DISPATCH();
            }

            /* ── I/O ── */
            op_OP_PRINT: {
                BloomValue v = POP();
                /* Round 4, item E: value_print() can raise a memory-limit
                   abort inside value_to_str(); drop the popped operand. */
                ErrorGuard pg;
                error_guard_push(&pg);
                if (setjmp(pg.jmp) != 0) {
                    error_guard_pop(&pg);
                    value_drop(&v);
                    ABORT_SITE("OP_PRINT");
                    error_rethrow();
                }
                value_print(v);
                error_guard_pop(&pg);
                printf("\n");
                value_drop(&v);
                DISPATCH();
            }

            op_OP_PRINT_INLINE: {
                BloomValue v = POP();
                /* Round 4, item E: see OP_PRINT. */
                ErrorGuard pg;
                error_guard_push(&pg);
                if (setjmp(pg.jmp) != 0) {
                    error_guard_pop(&pg);
                    value_drop(&v);
                    ABORT_SITE("OP_PRINT_INLINE");
                    error_rethrow();
                }
                value_print(v);
                error_guard_pop(&pg);
                value_drop(&v);
                DISPATCH();
            }

            op_OP_READ: {
                int ln_read = CURR_LINE();
                BloomValue prompt = POP();
                if (prompt.type == VAL_STR && prompt.s[0] != '\0')
                    printf("%s", prompt.s);
                fflush(stdout);
                /* static buffer: keeps 4 KiB out of vm_run's stack frame
                   (eval nests vm_run, so frame size is multiplied) */
                static char buf[4096];
                if (!fgets(buf, sizeof(buf), stdin))
                    buf[0] = '\0';
                buf[strcspn(buf, "\n")] = '\0';
                value_drop(&prompt);
                PUSH(val_str(buf));
                limit_check(vm, ln_read, CURR_COL());
                DISPATCH();
            }

            op_OP_EXIT: {
                int ln = CURR_LINE();
                BloomValue codeval = POP();
                if (codeval.type != VAL_INT) {
                    value_drop(&codeval);
                    error_runtime(vm, ln, CURR_COL(), "exit code must be an integer");
                }
                int status = (int)codeval.i;
                value_drop(&codeval);
                if (g_bx_exit_intercept)
                    error_exit_signal(vm, ln, CURR_COL(), status);
                exit(status);
            }

            /* ── Scope management ── */
            op_OP_PUSH_SCOPE:
                if (vm->scope_pool_count > 0) {
                    Env *e = vm->scope_pool[--vm->scope_pool_count];
                    e->parent = vm->env;
                    if (vm->env) env_retain(vm->env);
                    e->count = 0;
                    e->order_count = 0;
                    e->refs  = 1;
                    e->root  = 0;
                    vm->env = e;
                } else {
                    vm->env = env_new(vm->env);
                }
                DISPATCH();
            op_OP_POP_SCOPE: {
                Env *parent = vm->env->parent;
                Env *e = vm->env;
                /* Exclusive: park it for reuse instead of freeing.  An env
                   holding bindings is emptied first (values dropped, keys
                   freed) and its table arrays are kept; only an env shared
                   with a closure (refs > 1) takes the release path. */
                if (!e->root && e->refs == 1 && e->capacity <= 64 &&
                    vm->scope_pool_count < 16) {
                    env_recycle_reset(e);
                    if (parent) env_release(parent);
                    vm->scope_pool[vm->scope_pool_count++] = e;
                } else {
                    env_release(e);
                }
                vm->env = parent;
                DISPATCH();
            }

            /* ── Lists ── */
            op_OP_MAKE_LIST: {
                int count = READ_BYTE();
                BloomValue list;
                list.type      = VAL_LIST;
                list.list.items = bx_list_alloc(count);
                list.list.len  = count;
                /* Items are on stack in order (first pushed = index 0) */
                for (int i = count - 1; i >= 0; i--) {
                    BloomValue item = POP();
                    list.list.items[i] = item;  /* take ownership */
                }
                PUSH(list);
                DISPATCH();
            }
            op_OP_MAKE_MAP: {
                int count = READ_BYTE();
                /* Round 4, item E: every popped pair lives either in the
                   keys/vals arrays or (while it is being inserted) in
                   cur_key/cur_val, so a memory-limit abort inside bx_malloc or
                   map_set frees the partial map and all values still owned
                   here.  Entries already inserted into `map` are owned by it. */
                volatile BloomValue map;
                map = val_map_empty();
                BloomValue *volatile keys = NULL;
                BloomValue *volatile vals = NULL;
                volatile int popped_all = 0;
                volatile int next_i = -1;
                volatile BloomValue cur_key, cur_val;
                cur_key = val_none();
                cur_val = val_none();
                ErrorGuard mg;
                error_guard_push(&mg);
                if (setjmp(mg.jmp) != 0) {
                    error_guard_pop(&mg);
                    value_drop((BloomValue *)&cur_key);
                    value_drop((BloomValue *)&cur_val);
                    if (popped_all) {
                        for (int j = 0; j <= next_i; j++) {
                            value_drop(&vals[j]);
                            value_drop(&keys[j]);
                        }
                    }
                    if (keys) bx_free((void *)keys);
                    if (vals) bx_free((void *)vals);
                    value_drop((BloomValue *)&map);
                    ABORT_SITE("OP_MAKE_MAP");
                    error_rethrow();
                }
                keys = (BloomValue *)bx_malloc((size_t)count * sizeof(BloomValue));
                vals = (BloomValue *)bx_malloc((size_t)count * sizeof(BloomValue));
                for (int i = 0; i < count; i++) {
                    vals[i] = POP();
                    keys[i] = POP();
                }
                popped_all = 1;
                next_i = count - 1;
                for (int i = count - 1; i >= 0; i--) {
                    cur_val = vals[i]; vals[i] = val_none();
                    cur_key = keys[i]; keys[i] = val_none();
                    if (((BloomValue)cur_key).type != VAL_STR) {
                        error_guard_pop(&mg);
                        for (int j = 0; j <= i; j++) {
                            value_drop(&vals[j]);
                            value_drop(&keys[j]);
                        }
                        value_drop((BloomValue *)&cur_val);
                        value_drop((BloomValue *)&cur_key);
                        bx_free((void *)keys);
                        bx_free((void *)vals);
                        value_drop((BloomValue *)&map);
                        error_runtime(vm, CURR_LINE(), CURR_COL(), "map literal keys must be strings");
                    }
                    map_set((BloomValue *)&map, ((BloomValue)cur_key).s, (BloomValue)cur_val);
                    value_drop((BloomValue *)&cur_key); cur_key = val_none();
                    value_drop((BloomValue *)&cur_val); cur_val = val_none();
                    next_i = i - 1;
                }
                error_guard_pop(&mg);
                bx_free((void *)keys);
                bx_free((void *)vals);
                PUSH((BloomValue)map);
                DISPATCH();
            }

            op_OP_GET_INDEX: {
                int ln = CURR_LINE();
                BloomValue idx = POP();
                BloomValue obj = POP();

                if (obj.type == VAL_LIST) {
                    if (idx.type != VAL_INT) {
                        value_drop(&obj); value_drop(&idx);
                        error_runtime(vm, ln, CURR_COL(), "list index must be an integer");
                    }
                    long long i = idx.i;
                    if (i < 0) i += obj.list.len;
                    if (i < 0 || i >= obj.list.len) {
                        value_drop(&obj); value_drop(&idx);
                        error_runtime(vm, ln, CURR_COL(), "list index out of range");
                    }
                    BloomValue item = value_clone(obj.list.items[i]);
                    value_drop(&obj); value_drop(&idx);
                    PUSH(item);
                } else if (obj.type == VAL_STR) {
                    if (idx.type != VAL_INT) {
                        value_drop(&obj); value_drop(&idx);
                        error_runtime(vm, ln, CURR_COL(), "string index must be an integer");
                    }
                    /* Round 4, item E: bx_utf8_char_at() allocates and
                       val_str_take() owns the character buffer (freeing it if
                       its own allocation aborts); drop obj/idx on abort. */
                    char *volatile ch = NULL;
                    ErrorGuard sg;
                    error_guard_push(&sg);
                    if (setjmp(sg.jmp) != 0) {
                        error_guard_pop(&sg);
                        if (ch) bx_free((void *)ch);
                        value_drop(&obj); value_drop(&idx);
                        ABORT_SITE("OP_GET_INDEX");
                        error_rethrow();
                    }
                    ch = bx_utf8_char_at(obj.s, idx.i, NULL);
                    if (!ch) {
                        error_guard_pop(&sg);
                        value_drop(&obj); value_drop(&idx);
                        error_runtime(vm, ln, CURR_COL(), "string index out of range");
                    }
                    char *t = (char *)ch;
                    ch = NULL;                  /* val_str_take owns the buffer */
                    BloomValue cv = val_str_take(t);
                    error_guard_pop(&sg);
                    value_drop(&obj); value_drop(&idx);
                    PUSH(cv);
                } else if (obj.type == VAL_MAP) {
                    if (idx.type == VAL_STR) {
                        BloomValue item = map_get(&obj, idx.s);
                        value_drop(&obj); value_drop(&idx);
                        PUSH(item);
                    } else if (idx.type == VAL_INT) {
                        long long i = idx.i;
                        if (i < 0) i += obj.map.len;
                        if (i < 0 || i >= obj.map.len) {
                            value_drop(&obj); value_drop(&idx);
                            error_runtime(vm, ln, CURR_COL(), "map index out of range (map keys are strings; an integer reads the key at that position)");
                        }
                        int slot = obj.map.order[i];
                        /* Round 4, item E: val_str() allocates while obj and
                           idx are popped and owned here. */
                        BloomValue key;
                        ErrorGuard kg;
                        error_guard_push(&kg);
                        if (setjmp(kg.jmp) != 0) {
                            error_guard_pop(&kg);
                            value_drop(&obj); value_drop(&idx);
                            ABORT_SITE("OP_GET_INDEX");
                            error_rethrow();
                        }
                        key = val_str(obj.map.keys[slot]);
                        error_guard_pop(&kg);
                        value_drop(&obj); value_drop(&idx);
                        PUSH(key);
                    } else {
                        value_drop(&obj); value_drop(&idx);
                        error_runtime(vm, ln, CURR_COL(), "map index must be string or integer");
                    }
                } else {
                    value_drop(&obj); value_drop(&idx);
                    error_runtime(vm, ln, CURR_COL(), "type is not subscriptable");
                }
                DISPATCH();
            }

            op_OP_GET_INDEX_VAR: {
                int ln = CURR_LINE();
                int nidx = READ_BYTE();
                int col = CURR_COL();
                const char *varname = frame->chunk->names[nidx];
                BloomValue idx = POP();
                BloomValue *obj = env_get_ptr_h(vm->env, varname,
                                                frame->chunk->name_hashes[nidx]);
                if (!obj) {
                    value_drop(&idx);
                    error_runtime(vm, ln, col, "undefined variable '%s'", varname);
                }
                vm_index_get(vm, obj, idx, ln, col, "OP_GET_INDEX_VAR");
                DISPATCH();
            }

            op_OP_GET_INDEX_SLOT: {
                /* u8 depth, u8 creation ordinal, u8 name index.  Resolve the
                   container through the compile-time slot first; any mismatch
                   falls back to the ordinary name lookup. */
                int ln = CURR_LINE();
                int depth = READ_BYTE();
                int ord   = READ_BYTE();
                int nidx  = READ_BYTE();
                int col = CURR_COL();
                const char *varname = frame->chunk->names[nidx];
                BloomValue idx = POP();
                BloomValue *obj = env_slot_ptr_fast(vm->env, depth, ord, varname);
                if (!obj)
                    obj = env_get_ptr_h(vm->env, varname,
                                        frame->chunk->name_hashes[nidx]);
                if (!obj) {
                    value_drop(&idx);
                    error_runtime(vm, ln, col, "undefined variable '%s'", varname);
                }
                vm_index_get(vm, obj, idx, ln, col, "OP_GET_INDEX_SLOT");
                DISPATCH();
            }

            op_OP_INDEX_ASSIGN: {
                int ln   = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];

                BloomValue idx_v = POP();
                BloomValue val   = POP();

                /* Find the list in env directly */
                BloomValue *lv = env_get_ptr(vm->env, varname);
                if (!lv) {
                    value_drop(&idx_v); value_drop(&val);
                    error_runtime(vm, ln, CURR_COL(), "undefined variable in index assign");
                }
                if (lv->type == VAL_MAP) {
                    if (idx_v.type != VAL_STR) {
                        value_drop(&idx_v); value_drop(&val);
                        error_runtime(vm, ln, CURR_COL(), "map key must be a string");
                    }
                    /* Round 4, item E: map_set() can raise a memory-limit
                       abort while idx_v (key) and val are still owned here. */
                    ErrorGuard mg;
                    error_guard_push(&mg);
                    if (setjmp(mg.jmp) != 0) {
                        error_guard_pop(&mg);
                        value_drop(&idx_v); value_drop(&val);
                        ABORT_SITE("OP_INDEX_ASSIGN");
                        error_rethrow();
                    }
                    map_set(lv, idx_v.s, val);
                    error_guard_pop(&mg);
                    value_drop(&val);
                } else {
                    if (lv->type != VAL_LIST) {
                        value_drop(&idx_v); value_drop(&val);
                        error_runtime(vm, ln, CURR_COL(), "index assign: not a list");
                    }
                    if (idx_v.type != VAL_INT) {
                        value_drop(&idx_v); value_drop(&val);
                        error_runtime(vm, ln, CURR_COL(), "list index must be integer");
                    }

                    long long volatile i = idx_v.i;
                    if (i < 0) i += lv->list.len;
                    if (i < 0 || i >= lv->list.len) {
                        value_drop(&idx_v); value_drop(&val);
                        error_runtime(vm, ln, CURR_COL(), "list index out of range");
                    }

                    /* Round 4, item E: bx_list_cow() can raise a memory-limit
                       abort while idx_v and val are still owned here. */
                    ErrorGuard lg;
                    error_guard_push(&lg);
                    if (setjmp(lg.jmp) != 0) {
                        error_guard_pop(&lg);
                        value_drop(&idx_v); value_drop(&val);
                        ABORT_SITE("OP_INDEX_ASSIGN");
                        error_rethrow();
                    }
                    bx_list_cow(lv);                        /* COW when shared */
                    error_guard_pop(&lg);
                    value_drop(&lv->list.items[i]);
                    lv->list.items[i] = val; /* take ownership */
                }
                value_drop(&idx_v);
                DISPATCH();
            }

            op_OP_INDEX_ASSIGN_PATH: {
                int ln    = CURR_LINE();
                int nidx  = READ_BYTE();
                int depth = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue *root = env_get_ptr(vm->env, varname);
                index_assign_path_op(vm, root, varname, depth, ln);
                DISPATCH();
            }

            op_OP_INDEX_ASSIGN_PATH_STACK: {
                int ln    = CURR_LINE();
                int depth = READ_BYTE();
                index_assign_path_stack_op(vm, depth, ln);
                DISPATCH();
            }

            op_OP_PUSH_LIST: {
                int ln   = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue new_item = POP();

                BloomValue *lv = env_get_ptr(vm->env, varname);
                if (!lv) {
                    value_drop(&new_item);
                    error_runtime(vm, ln, CURR_COL(), "push_list: undefined variable");
                }
                if (lv->type != VAL_LIST) {
                    value_drop(&new_item);
                    error_runtime(vm, ln, CURR_COL(), "push_list: not a list");
                }

                /* Round 4, item E: bx_list_grow() can raise a memory-limit
                   abort while new_item is still owned here. */
                ErrorGuard pg;
                error_guard_push(&pg);
                if (setjmp(pg.jmp) != 0) {
                    error_guard_pop(&pg);
                    value_drop(&new_item);
                    ABORT_SITE("OP_PUSH_LIST");
                    error_rethrow();
                }
                int new_len = lv->list.len + 1;
                bx_list_grow(lv, new_len);                /* COW when shared */
                error_guard_pop(&pg);
                lv->list.items[new_len - 1] = new_item;   /* take ownership */
                DISPATCH();
            }

            /* ── Built-in shortcuts ── */
            op_OP_LEN: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type == VAL_LIST)      PUSH(val_int(v.list.len));
                else if (v.type == VAL_STR)  PUSH(val_int(bx_str_chars(v.s)));
                else if (v.type == VAL_MAP)  PUSH(val_int(v.map.len));
                else { value_drop(&v); error_runtime(vm, ln, CURR_COL(), "len() requires list or str"); }
                value_drop(&v);
                DISPATCH();
            }

            op_OP_LEN_VAR: {
                int ln = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue *v = env_get_ptr(vm->env, varname);
                if (!v) error_runtime(vm, ln, CURR_COL(), "undefined variable '%s'", varname);
                if (v->type == VAL_LIST)     PUSH(val_int(v->list.len));
                else if (v->type == VAL_STR) PUSH(val_int(bx_str_chars(v->s)));
                else if (v->type == VAL_MAP) PUSH(val_int(v->map.len));
                else error_runtime(vm, ln, CURR_COL(), "len() requires list or str");
                DISPATCH();
            }

            op_OP_STR_BYTES: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_STR) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "str.bytes() requires a string");
                }
                long long n = (long long)bx_str_byte_len(v.s);
                value_drop(&v);
                PUSH(val_int(n));
                DISPATCH();
            }

            op_OP_TYPE_OF_VAR: {
                int ln = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue *v = env_get_ptr(vm->env, varname);
                if (!v) error_runtime(vm, ln, CURR_COL(), "undefined variable '%s'", varname);
                PUSH(val_str(value_type_name(v->type)));
                DISPATCH();
            }

            op_OP_STR_CONV: {
                /* Round 4, item E: value_to_str() can raise a memory-limit
                   abort while v is still owned here; the display buffer is
                   handed to val_str_take(), which frees it on abort. */
                BloomValue v = POP();
                char *volatile s = NULL;
                ErrorGuard cg;
                error_guard_push(&cg);
                if (setjmp(cg.jmp) != 0) {
                    error_guard_pop(&cg);
                    if (s) bx_free((void *)s);
                    value_drop(&v);
                    ABORT_SITE("OP_STR_CONV");
                    error_rethrow();
                }
                s = value_to_str(v);
                char *t = (char *)s;
                s = NULL;                       /* val_str_take owns the buffer */
                BloomValue out = val_str_take(t);
                error_guard_pop(&cg);
                value_drop(&v);
                PUSH(out);
                DISPATCH();
            }

            op_OP_STR_UPPER: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_STR) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "str.upper() requires a string");
                }
                /* A memory-limit longjmp can fire in bx_malloc() or in
                   val_str() (the string copy): free the buffer and drop the
                   popped operand before rethrowing. */
                char *volatile buf = NULL;
                ErrorGuard ug;
                error_guard_push(&ug);
                if (setjmp(ug.jmp) != 0) {
                    error_guard_pop(&ug);
                    if (buf) bx_free(buf);
                    value_drop(&v);
                    ABORT_SITE("OP_STR_UPPER");
                    error_rethrow();
                }
                size_t n = strlen(v.s);
                buf = (char *)bx_malloc(n + 1);
                if (!buf) {
                    error_guard_pop(&ug);
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "memory allocation failed in str.upper()");
                }
                for (size_t i = 0; i < n; i++) buf[i] = (char)toupper((unsigned char)v.s[i]);
                buf[n] = '\0';
                BloomValue out = val_str((char *)buf);
                bx_free(buf); buf = NULL;
                value_drop(&v);
                error_guard_pop(&ug);
                PUSH(out);
                DISPATCH();
            }

            op_OP_STR_LOWER: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_STR) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "str.lower() requires a string");
                }
                /* A memory-limit longjmp can fire in bx_malloc() or in
                   val_str() (the string copy): free the buffer and drop the
                   popped operand before rethrowing. */
                char *volatile buf = NULL;
                ErrorGuard ug;
                error_guard_push(&ug);
                if (setjmp(ug.jmp) != 0) {
                    error_guard_pop(&ug);
                    if (buf) bx_free(buf);
                    value_drop(&v);
                    ABORT_SITE("OP_STR_LOWER");
                    error_rethrow();
                }
                size_t n = strlen(v.s);
                buf = (char *)bx_malloc(n + 1);
                if (!buf) {
                    error_guard_pop(&ug);
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "memory allocation failed in str.lower()");
                }
                for (size_t i = 0; i < n; i++) buf[i] = (char)tolower((unsigned char)v.s[i]);
                buf[n] = '\0';
                BloomValue out = val_str((char *)buf);
                bx_free(buf); buf = NULL;
                value_drop(&v);
                error_guard_pop(&ug);
                PUSH(out);
                DISPATCH();
            }
            op_OP_STR_CHAR: {
                int ln = CURR_LINE();
                BloomValue idx = POP();
                BloomValue sv  = POP();
                if (sv.type != VAL_STR) {
                    value_drop(&sv); value_drop(&idx);
                    error_runtime(vm, ln, CURR_COL(), "str.char() first argument must be a string");
                }
                if (idx.type != VAL_INT) {
                    value_drop(&sv); value_drop(&idx);
                    error_runtime(vm, ln, CURR_COL(), "str.char() index must be an integer");
                }
                /* Round 4, item E: bx_utf8_char_at() allocates; val_str_take()
                   owns the character buffer (and frees it on its own abort). */
                char *volatile ch = NULL;
                ErrorGuard cg;
                error_guard_push(&cg);
                if (setjmp(cg.jmp) != 0) {
                    error_guard_pop(&cg);
                    if (ch) bx_free((void *)ch);
                    value_drop(&sv);
                    value_drop(&idx);
                    ABORT_SITE("OP_STR_CHAR");
                    error_rethrow();
                }
                ch = bx_utf8_char_at(sv.s, idx.i, NULL);
                if (!ch) {
                    error_guard_pop(&cg);
                    value_drop(&sv); value_drop(&idx);
                    error_runtime(vm, ln, CURR_COL(), "str.char() index out of range");
                }
                char *t = (char *)ch;
                ch = NULL;                      /* val_str_take owns the buffer */
                BloomValue cv = val_str_take(t);
                error_guard_pop(&cg);
                value_drop(&sv);
                value_drop(&idx);
                PUSH(cv);
                DISPATCH();
            }
            op_OP_STR_SPLIT: {
                int ln = CURR_LINE();
                BloomValue delim = POP();
                BloomValue sv    = POP();
                if (sv.type    != VAL_STR) {
                    value_drop(&sv); value_drop(&delim);
                    error_runtime(vm, ln, CURR_COL(), "str.split() first argument must be a string");
                }
                if (delim.type != VAL_STR) {
                    value_drop(&sv); value_drop(&delim);
                    error_runtime(vm, ln, CURR_COL(), "str.split() delimiter must be a string");
                }

                /* The list build and the per-segment strings can raise an
                   uncatchable memory-limit longjmp.  The partial list (kept
                   in volatile holders), the segment buffer and the popped
                   operands are released before rethrowing. */
                BloomValue *volatile items = NULL;
                volatile int vlen = 0;
                char *volatile seg = NULL;
                ErrorGuard sg;
                error_guard_push(&sg);
                if (setjmp(sg.jmp) != 0) {
                    error_guard_pop(&sg);
                    if (items) {
                        BloomValue partial;
                        partial.type = VAL_LIST;
                        partial.list.items = (BloomValue *)items;
                        partial.list.len = vlen;
                        value_drop(&partial);
                    }
                    if (seg) bx_free(seg);
                    value_drop(&sv); value_drop(&delim);
                    ABORT_SITE("OP_STR_SPLIT");
                    error_rethrow();
                }

                const char *src  = sv.s;
                size_t dlen = strlen(delim.s);

                if (dlen == 0) {
                    /* Empty delimiter — split into individual characters */
                    size_t slen = strlen(src);
                    items = bx_list_alloc((int)slen);
                    vlen  = (int)slen;
                    for (size_t i = 0; i < slen; i++) {
                        char ch[2] = { src[i], '\0' };
                        ((BloomValue *)items)[i] = val_str(ch);
                    }
                } else {
                    const char *p = src;
                    while (1) {
                        const char *found = strstr(p, delim.s);
                        size_t seg_len = found ? (size_t)(found - p) : strlen(p);
                        seg = (char *)bx_malloc(seg_len + 1);
                        memcpy(seg, p, seg_len);
                        seg[seg_len] = '\0';

                        int new_len = vlen + 1;
                        BloomValue grow;
                        grow.type = VAL_LIST;
                        grow.list.items = (BloomValue *)items;
                        grow.list.len = vlen;
                        bx_list_grow(&grow, new_len);
                        items = grow.list.items;
                        vlen  = grow.list.len;
                        ((BloomValue *)items)[new_len - 1] = val_str((char *)seg);
                        bx_free(seg); seg = NULL;

                        if (!found) break;
                        p = found + dlen;
                    }
                }

                value_drop(&sv);
                value_drop(&delim);
                error_guard_pop(&sg);
                BloomValue result;
                result.type = VAL_LIST;
                result.list.items = (BloomValue *)items;
                result.list.len = vlen;
                PUSH(result);
                DISPATCH();
            }
            op_OP_STR_HAS: {
                int ln = CURR_LINE();
                BloomValue sub = POP();
                BloomValue sv  = POP();
                if (sv.type != VAL_STR || sub.type != VAL_STR) {
                    value_drop(&sv); value_drop(&sub);
                    error_runtime(vm, ln, CURR_COL(), "str.has() requires two strings");
                }
                int found = (strstr(sv.s, sub.s) != NULL);
                value_drop(&sv); value_drop(&sub);
                PUSH(val_bool(found));
                DISPATCH();
            }

            op_OP_STR_TRIM: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_STR) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "str.trim() requires a string");
                }
                const char *s = v.s;
                while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
                volatile size_t len = strlen(s);
                while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t' ||
                                   s[len-1] == '\n' || s[len-1] == '\r')) len--;
                char *volatile result = NULL;
                ErrorGuard tg;
                error_guard_push(&tg);
                if (setjmp(tg.jmp) != 0) {
                    error_guard_pop(&tg);
                    if (result) bx_free(result);
                    value_drop(&v);
                    ABORT_SITE("OP_STR_TRIM");
                    error_rethrow();
                }
                result = (char *)bx_malloc(len + 1);
                memcpy(result, s, len);
                result[len] = '\0';
                BloomValue rv = val_str((char *)result);
                bx_free(result); result = NULL;
                value_drop(&v);
                error_guard_pop(&tg);
                PUSH(rv);
                DISPATCH();
            }

            op_OP_STR_REPLACE: {
                int ln = CURR_LINE();
                BloomValue newv = POP();
                BloomValue oldv = POP();
                BloomValue sv   = POP();
                if (sv.type != VAL_STR || oldv.type != VAL_STR || newv.type != VAL_STR) {
                    value_drop(&sv); value_drop(&oldv); value_drop(&newv);
                    error_runtime(vm, ln, CURR_COL(), "str.replace() requires three strings");
                }
                if (strlen(oldv.s) == 0) {
                    BloomValue r = value_clone(sv);
                    value_drop(&sv); value_drop(&oldv); value_drop(&newv);
                    PUSH(r);
                    DISPATCH();
                }
                size_t slen   = strlen(sv.s);
                size_t oldlen = strlen(oldv.s);
                size_t newlen = strlen(newv.s);
                int count = 0;
                const char *p = sv.s;
                while ((p = strstr(p, oldv.s))) { count++; p += oldlen; }
                /* exact allocation: remove count*oldlen, add count*newlen */
                size_t rlen = slen - (size_t)count * oldlen +
                              (size_t)count * newlen + 1;
                char *volatile result = NULL;
                ErrorGuard rg;
                error_guard_push(&rg);
                if (setjmp(rg.jmp) != 0) {
                    error_guard_pop(&rg);
                    if (result) bx_free(result);
                    value_drop(&sv); value_drop(&oldv); value_drop(&newv);
                    ABORT_SITE("OP_STR_REPLACE");
                    error_rethrow();
                }
                result = (char *)bx_malloc(rlen);
                char *w = result;
                p = sv.s;
                const char *found;
                while ((found = strstr(p, oldv.s))) {
                    size_t pre = (size_t)(found - p);
                    memcpy(w, p, pre); w += pre;
                    memcpy(w, newv.s, newlen); w += newlen;
                    p = found + oldlen;
                }
                strcpy(w, p);
                BloomValue rv = val_str((char *)result);
                bx_free(result); result = NULL;
                value_drop(&sv); value_drop(&oldv); value_drop(&newv);
                error_guard_pop(&rg);
                PUSH(rv);
                DISPATCH();
            }

            op_OP_STR_STARTS_WITH: {
                int ln = CURR_LINE();
                BloomValue prefix = POP();
                BloomValue sv     = POP();
                if (sv.type != VAL_STR || prefix.type != VAL_STR) {
                    value_drop(&sv); value_drop(&prefix);
                    error_runtime(vm, ln, CURR_COL(), "str.starts_with() requires two strings");
                }
                size_t plen = strlen(prefix.s);
                int result  = (strncmp(sv.s, prefix.s, plen) == 0);
                value_drop(&sv); value_drop(&prefix);
                PUSH(val_bool(result));
                DISPATCH();
            }

            op_OP_STR_ENDS_WITH: {
                int ln = CURR_LINE();
                BloomValue suffix = POP();
                BloomValue sv     = POP();
                if (sv.type != VAL_STR || suffix.type != VAL_STR) {
                    value_drop(&sv); value_drop(&suffix);
                    error_runtime(vm, ln, CURR_COL(), "str.ends_with() requires two strings");
                }
                size_t slen   = strlen(sv.s);
                size_t suflen = strlen(suffix.s);
                int result = (slen >= suflen &&
                              strcmp(sv.s + slen - suflen, suffix.s) == 0);
                value_drop(&sv); value_drop(&suffix);
                PUSH(val_bool(result));
                DISPATCH();
            }

            op_OP_STR_INDEX: {
                int ln = CURR_LINE();
                BloomValue sub = POP();
                BloomValue sv  = POP();
                if (sv.type != VAL_STR || sub.type != VAL_STR) {
                    value_drop(&sv); value_drop(&sub);
                    error_runtime(vm, ln, CURR_COL(), "str.index() requires two strings");
                }
                const char *found = strstr(sv.s, sub.s);
                long long idx = -1;
                if (found) {
                    /* Character (code point) index, consistent with str.char. */
                    idx = 0;
                    const unsigned char *p = (const unsigned char *)sv.s;
                    while (p < (const unsigned char *)found) {
                        p += bx_utf8_seq_len(p);
                        idx++;
                    }
                }
                value_drop(&sv); value_drop(&sub);
                PUSH(val_int(idx));
                DISPATCH();
            }

            op_OP_STR_JOIN: {
                int ln = CURR_LINE();
                BloomValue sep = POP();
                BloomValue lst = POP();
                if (lst.type != VAL_LIST || sep.type != VAL_STR) {
                    value_drop(&lst); value_drop(&sep);
                    error_runtime(vm, ln, CURR_COL(), "str.join() requires a list and a string separator");
                }
                /* buf grows by bx_realloc and value_to_str() allocates a
                   temporary for non-string items; either can raise an
                   uncatchable memory-limit longjmp.  Both are tracked in
                   volatile holders and released before rethrowing. */
                volatile size_t cap = 256, len = 0;
                char *volatile buf = NULL;
                char *volatile tmp = NULL;
                ErrorGuard jg;
                error_guard_push(&jg);
                if (setjmp(jg.jmp) != 0) {
                    error_guard_pop(&jg);
                    if (tmp) bx_free(tmp);
                    if (buf) bx_free(buf);
                    value_drop(&lst); value_drop(&sep);
                    ABORT_SITE("OP_STR_JOIN");
                    error_rethrow();
                }
                buf = (char *)bx_malloc(cap);
                buf[0] = '\0';
                size_t seplen = strlen(sep.s);
                for (int i = 0; i < lst.list.len; i++) {
                    /* Use value_to_str for everything — avoids stack buffer
                       truncation risk for long floats or nested lists. */
                    char *s;
                    int need_free;
                    if (lst.list.items[i].type == VAL_STR) {
                        s = lst.list.items[i].s;
                        need_free = 0;
                    } else {
                        s = value_to_str(lst.list.items[i]);
                        need_free = 1;
                        tmp = s;
                    }
                    size_t ilen  = strlen(s);
                    size_t extra = ilen + (i < lst.list.len - 1 ? seplen : 0);
                    while (len + extra + 2 >= cap) { cap *= 2; buf = (char *)bx_realloc(buf, cap); }
                    memcpy(buf + len, s, ilen); len += ilen;
                    if (need_free) { bx_free(s); tmp = NULL; }
                    if (i < lst.list.len - 1) {
                        memcpy(buf + len, sep.s, seplen); len += seplen;
                    }
                }
                buf[len] = '\0';
                BloomValue rv = val_str((char *)buf);
                bx_free(buf); buf = NULL;
                value_drop(&lst); value_drop(&sep);
                error_guard_pop(&jg);
                PUSH(rv);
                DISPATCH();
            }

            op_OP_STR_REPEAT: {
                int ln = CURR_LINE();
                BloomValue n_v = POP(); /* count */
                BloomValue s_v = POP(); /* string */
                if (s_v.type != VAL_STR || n_v.type != VAL_INT) {
                    value_drop(&s_v); value_drop(&n_v);
                    error_runtime(vm, ln, CURR_COL(), "str.repeat() requires (str, int)");
                }
                if (n_v.i < 0) {
                    value_drop(&s_v); value_drop(&n_v);
                    error_runtime(vm, ln, CURR_COL(), "str.repeat() count must be non-negative");
                }

                size_t slen = strlen(s_v.s);
                size_t rep  = (size_t)n_v.i;
                if (rep != 0 && slen > (SIZE_MAX / rep)) {
                    value_drop(&s_v); value_drop(&n_v);
                    error_runtime(vm, ln, CURR_COL(), "str.repeat() size overflow");
                }

                volatile size_t out_len = slen * rep;
                /* str.repeat() has its own fixed 64 MB result ceiling; the
                   general allocation limit (512 MB by default, or a lower
                   BLOOMX_MAX_ALLOC_MB) still applies to the actual malloc. */
                if (out_len >= (size_t)BX_STR_REPEAT_MAX_BYTES) {
                    value_drop(&s_v);
                    value_drop(&n_v);
                    error_runtime(vm, ln, CURR_COL(),
                        "str.repeat() result too large: %zu bytes (limit is %zu MB)",
                        out_len, (size_t)BX_STR_REPEAT_MAX_BYTES / (1024u * 1024u));
                }
                char *volatile buf = NULL;
                ErrorGuard rg;
                error_guard_push(&rg);
                if (setjmp(rg.jmp) != 0) {
                    error_guard_pop(&rg);
                    if (buf) bx_free(buf);
                    value_drop(&s_v);
                    value_drop(&n_v);
                    ABORT_SITE("OP_STR_REPEAT");
                    error_rethrow();
                }
                buf = (char *)bx_malloc(out_len + 1);

                char *p = buf;
                for (size_t i = 0; i < rep; i++) {
                    memcpy(p, s_v.s, slen);
                    p += slen;
                }
                buf[out_len] = '\0';

                BloomValue rv = val_str((char *)buf);
                bx_free(buf); buf = NULL;
                value_drop(&s_v);
                value_drop(&n_v);
                error_guard_pop(&rg);
                PUSH(rv);
                DISPATCH();
            }

            /* str.fmt(template, args) / str.sprintf(template, args):
               substitute placeholders in template from the args list.
                 {}    next positional argument, left to right
                 {N}   argument at zero-based index N (1-9 decimal digits)
                 {{ }} literal braces
               Any other brace sequence is copied through unchanged.  A
               placeholder whose index is past the end of args raises a
               catchable runtime error.  Values convert like str.from(). */
            op_OP_STR_FMT: {
                int ln = CURR_LINE();
                BloomValue args_v = POP();
                BloomValue tpl_v = POP();
                if (tpl_v.type != VAL_STR || args_v.type != VAL_LIST) {
                    value_drop(&tpl_v); value_drop(&args_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "str.fmt() requires (str, list)");
                }
                const char *t = tpl_v.s;
                size_t tlen = strlen(t);
                volatile size_t cap = tlen + 16, len = 0;
                /* out grows by bx_realloc and each {} argument allocates a
                   temporary via value_to_str(); both (and the final string
                   copy) can raise an uncatchable memory-limit longjmp. */
                char *volatile out = NULL;
                char *volatile helper = NULL;
                ErrorGuard fg;
                error_guard_push(&fg);
                if (setjmp(fg.jmp) != 0) {
                    error_guard_pop(&fg);
                    if (helper) bx_free(helper);
                    if (out) bx_free(out);
                    value_drop(&tpl_v);
                    value_drop(&args_v);
                    ABORT_SITE("OP_STR_FMT");
                    error_rethrow();
                }
                out = (char *)bx_malloc(cap);
                out[0] = '\0';
                long long next = 0;
                size_t i = 0;
                while (i < tlen) {
                    char ch = t[i];
                    if (ch == '{') {
                        if (i + 1 < tlen && t[i + 1] == '{') {
                            if (len + 2 > cap) { cap *= 2; out = (char *)bx_realloc(out, cap); }
                            out[len++] = '{'; out[len] = '\0';
                            i += 2;
                            continue;
                        }
                        size_t j = i + 1;
                        int ok = 1, digits = 0;
                        long long idx = 0;
                        while (j < tlen && t[j] != '}') {
                            char d = t[j];
                            if (d >= '0' && d <= '9') {
                                digits++;
                                if (digits > 9) ok = 0;
                                else idx = idx * 10 + (d - '0');
                            } else ok = 0;
                            j++;
                        }
                        if (ok && j < tlen) {
                            long long pick = digits > 0 ? idx : next++;
                            if (pick < 0 || pick >= args_v.list.len) {
                                int got = args_v.list.len;
                                error_guard_pop(&fg);      /* catchable error: leave the guard */
                                value_drop(&tpl_v); value_drop(&args_v);
                                bx_free(out); out = NULL;
                                error_runtime(vm, ln, CURR_COL(),
                                    "str.fmt(): missing argument at index %lld (got %d argument(s))",
                                    pick, got);
                            }
                            char *sv = value_to_str(args_v.list.items[pick]);
                            helper = sv;
                            size_t sn = strlen(sv);
                            if (len + sn + 1 > cap) {
                                size_t nc = cap * 2;
                                while (nc < len + sn + 1) nc *= 2;
                                out = (char *)bx_realloc(out, nc);
                                cap = nc;
                            }
                            memcpy(out + len, sv, sn);
                            len += sn;
                            out[len] = '\0';
                            bx_free(sv); helper = NULL;
                            i = j + 1;
                        } else {
                            if (len + 2 > cap) { cap *= 2; out = (char *)bx_realloc(out, cap); }
                            out[len++] = '{'; out[len] = '\0';
                            i++;
                        }
                    } else if (ch == '}') {
                        if (len + 2 > cap) { cap *= 2; out = (char *)bx_realloc(out, cap); }
                        out[len++] = '}'; out[len] = '\0';
                        i += (i + 1 < tlen && t[i + 1] == '}') ? 2 : 1;
                    } else {
                        if (len + 2 > cap) { cap *= 2; out = (char *)bx_realloc(out, cap); }
                        out[len++] = ch; out[len] = '\0';
                        i++;
                    }
                }
                char *ft = (char *)out;
                out = NULL;                /* val_str_take owns it, also on abort */
                BloomValue rv = val_str_take(ft);
                value_drop(&tpl_v);
                value_drop(&args_v);
                error_guard_pop(&fg);
                PUSH(rv);
                DISPATCH();
            }

            op_OP_INT_CONV: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type == VAL_INT)   { PUSH(v); DISPATCH(); }
                if (v.type == VAL_FLOAT) { long long i = (long long)v.f; value_drop(&v); PUSH(val_int(i)); DISPATCH(); }
                if (v.type == VAL_STR) {
                    char *end = NULL;
                    errno = 0;
                    long long i = strtoll(v.s, &end, 10);
                    int invalid = (end == v.s) || (*end != '\0') ||
                                  isspace((unsigned char)v.s[0]);
                    if (!invalid && errno == ERANGE) {
                        value_drop(&v);
                        error_runtime(vm, ln, CURR_COL(), "int() number out of range");
                        DISPATCH();
                    }
                    if (invalid) {
                        value_drop(&v);
                        error_runtime(vm, ln, CURR_COL(), "int() cannot parse string (use parse_int from stdlib/str.bx for safe parsing)");
                        DISPATCH();
                    }
                    value_drop(&v);
                    PUSH(val_int(i));
                    DISPATCH();
                }
                value_drop(&v);
                error_runtime(vm, ln, CURR_COL(), "int() cannot convert this type");
                DISPATCH();
            }
            op_OP_FLOAT_CONV: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type == VAL_FLOAT) { PUSH(v); DISPATCH(); }
                if (v.type == VAL_INT)   { double f = (double)v.i; value_drop(&v); PUSH(val_float(f)); DISPATCH(); }
                if (v.type == VAL_STR) {
                    char *end = NULL;
                    errno = 0;
                    double f = strtod(v.s, &end);
                    int invalid = (end == v.s) || (*end != '\0') ||
                                  isspace((unsigned char)v.s[0]);
                    if (!invalid && errno == ERANGE) {
                        value_drop(&v);
                        error_runtime(vm, ln, CURR_COL(), "float() number out of range");
                        DISPATCH();
                    }
                    if (invalid) {
                        value_drop(&v);
                        error_runtime(vm, ln, CURR_COL(), "float() cannot parse string (use parse_float from stdlib/str.bx for safe parsing)");
                        DISPATCH();
                    }
                    value_drop(&v);
                    PUSH(val_float(f));
                    DISPATCH();
                }
                value_drop(&v);
                error_runtime(vm, ln, CURR_COL(), "float() cannot convert this type");
                DISPATCH();
            }

            op_OP_SQRT: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    const char *got = v.type == VAL_STR ? "str" : v.type == VAL_BOOL ? "bool" : v.type == VAL_NONE ? "none" : "unknown";
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.sqrt() requires a number, got %s", got);
                }
                double val = (v.type == VAL_FLOAT) ? v.f : (double)v.i;
                if (val < 0) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.sqrt() requires non-negative number, got %g", val);
                }
                value_drop(&v);
                PUSH(val_float(sqrt(val)));
                DISPATCH();
            }

            op_OP_POW: {
                int ln = CURR_LINE();
                BloomValue exp_v = POP();
                BloomValue base_v = POP();
                if ((base_v.type != VAL_INT && base_v.type != VAL_FLOAT) ||
                    (exp_v.type != VAL_INT && exp_v.type != VAL_FLOAT)) {
                    value_drop(&base_v); value_drop(&exp_v);
                    error_runtime(vm, ln, CURR_COL(), "num.pow() requires numbers");
                }
                double b = (base_v.type == VAL_FLOAT) ? base_v.f : (double)base_v.i;
                double e = (exp_v.type == VAL_FLOAT) ? exp_v.f : (double)exp_v.i;
                value_drop(&base_v);
                value_drop(&exp_v);
                PUSH(val_float(pow(b, e)));
                DISPATCH();
            }

            op_OP_ABS: {
                BloomValue v = POP();
                if (v.type == VAL_INT) {
                    long long val = v.i;
                    /* Unsigned negation: defined for INT64_MIN (abs(INT64_MIN)
                       stays INT64_MIN, like the native JIT's wrapping neg). */
                    PUSH(val_int(val < 0 ? (long long)(0ULL - (unsigned long long)val) : val));
                } else if (v.type == VAL_FLOAT) {
                    double val = v.f;
                    PUSH(val_float(val < 0 ? -val : val));
                } else {
                    value_drop(&v);
                    error_runtime(vm, CURR_LINE(), CURR_COL(), "abs() requires int or float");
                }
                value_drop(&v);
                DISPATCH();
            }

            op_OP_FLOOR: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.floor() requires a number");
                }
                double val = (v.type == VAL_FLOAT) ? v.f : (double)v.i;
                value_drop(&v);
                PUSH(val_int((long long)floor(val)));
                DISPATCH();
            }

            op_OP_CEIL: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.ceil() requires a number");
                }
                double val = (v.type == VAL_FLOAT) ? v.f : (double)v.i;
                value_drop(&v);
                PUSH(val_int((long long)ceil(val)));
                DISPATCH();
            }

            op_OP_NUM_ROUND: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.round() requires a number");
                }
                double d = (v.type == VAL_INT) ? (double)v.i : v.f;
                value_drop(&v);
                PUSH(val_int((long long)round(d)));
                DISPATCH();
            }

            op_OP_NUM_RAND: {
                static int seeded = 0;
                if (!seeded) { srand((unsigned)time(NULL)); seeded = 1; }
                double r = (double)rand() / (double)RAND_MAX;
                PUSH(val_float(r));
                DISPATCH();
            }
            op_OP_NUM_LOG: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    const char *got = v.type == VAL_STR ? "str" : v.type == VAL_BOOL ? "bool" : v.type == VAL_NONE ? "none" : "unknown";
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.log() requires a number, got %s", got);
                }
                double x = (v.type == VAL_INT) ? (double)v.i : v.f;
                if (x <= 0.0) { value_drop(&v); error_runtime(vm, ln, CURR_COL(), "num.log() requires x > 0, got %g", x); }
                value_drop(&v);
                PUSH(val_float(log(x)));
                DISPATCH();
            }
            op_OP_NUM_EXP: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.exp() requires a number");
                }
                double x = (v.type == VAL_INT) ? (double)v.i : v.f;
                value_drop(&v);
                PUSH(val_float(exp(x)));
                DISPATCH();
            }
            op_OP_NUM_SIGMOID: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.sigmoid() requires a number");
                }
                double x = (v.type == VAL_INT) ? (double)v.i : v.f;
                value_drop(&v);
                PUSH(val_float(1.0 / (1.0 + exp(-x))));
                DISPATCH();
            }
            op_OP_NUM_TANH: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.tanh() requires a number");
                }
                double x = (v.type == VAL_INT) ? (double)v.i : v.f;
                value_drop(&v);
                PUSH(val_float(tanh(x)));
                DISPATCH();
            }
            op_OP_NUM_RELU: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_INT && v.type != VAL_FLOAT) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "num.relu() requires a number");
                }
                double x = (v.type == VAL_INT) ? (double)v.i : v.f;
                value_drop(&v);
                PUSH(val_float(x > 0.0 ? x : 0.0));
                DISPATCH();
            }

            /* ── Stage 5 stdlib ── */
            op_OP_TIME: {
                /* Wall-clock time (Unix epoch seconds), not CPU time. */
                #ifdef _WIN32
                PUSH(val_float((double)time(NULL)));
                #else
                struct timespec ts;
                if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
                    PUSH(val_float((double)ts.tv_sec + (double)ts.tv_nsec / 1e9));
                else
                    PUSH(val_float((double)time(NULL)));
                #endif
                DISPATCH();
            }

            op_OP_READ_FILE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "io.read_file");
                BloomValue path_v = POP();
                if (path_v.type != VAL_STR) { value_drop(&path_v); error_runtime(vm, ln, CURR_COL(), "read_file() requires a string path"); }
                io_append_sync(path_v.s);
                FILE *volatile f = fopen(path_v.s, "r");
                if (!f) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "read_file(): cannot open '%s'", path_v.s);
                    value_drop(&path_v);
                    error_runtime(vm, ln, CURR_COL(), "%s", msg);
                }
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                rewind(f);
                /* The buffer allocation and the final string copy can raise
                   an uncatchable memory-limit longjmp: close the file, free
                   the buffer and drop the path before rethrowing. */
                char *volatile buf = NULL;
                ErrorGuard rg;
                error_guard_push(&rg);
                if (setjmp(rg.jmp) != 0) {
                    error_guard_pop(&rg);
                    if (buf) bx_free(buf);
                    if (f) fclose(f);
                    value_drop(&path_v);
                    ABORT_SITE("OP_READ_FILE");
                    error_rethrow();
                }
                buf = (char *)bx_malloc(sz + 1);
                size_t n = fread((char *)buf, 1, sz, f);
                ((char *)buf)[n] = '\0';
                fclose(f); f = NULL;
                char *rt = (char *)buf;
                buf = NULL;                /* val_str_take owns it, also on abort */
                BloomValue rv = val_str_take(rt);
                value_drop(&path_v);
                error_guard_pop(&rg);
                PUSH(rv);
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }

            op_OP_WRITE_FILE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "io.write_file");
                BloomValue data_v = POP();
                BloomValue path_v = POP();
                if (path_v.type != VAL_STR) {
                    value_drop(&path_v); value_drop(&data_v);
                    error_runtime(vm, ln, CURR_COL(), "write_file() requires a string path");
                }
                if (data_v.type != VAL_STR) {
                    value_drop(&path_v); value_drop(&data_v);
                    error_runtime(vm, ln, CURR_COL(), "write_file() requires string data");
                }
                io_append_sync(path_v.s);
                FILE *f = fopen(path_v.s, "w");
                if (!f) {
                    value_drop(&path_v); value_drop(&data_v);
                    error_runtime(vm, ln, CURR_COL(), "write_file(): cannot open file");
                }
                fputs(data_v.s, f);
                fclose(f);
                value_drop(&path_v);
                value_drop(&data_v);
                PUSH(val_none());
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }

            op_OP_IO_EXISTS: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "io.exists");
                BloomValue path = POP();
                if (path.type != VAL_STR) { value_drop(&path); error_runtime(vm, ln, CURR_COL(), "io.exists() requires a string path"); }
                FILE *ef = fopen(path.s, "r");
                int exists = (ef != NULL);
                if (ef) fclose(ef);
                value_drop(&path);
                PUSH(val_bool(exists));
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }
            op_OP_IO_DELETE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "io.delete_file");
                BloomValue path = POP();
                if (path.type != VAL_STR) { value_drop(&path); error_runtime(vm, ln, CURR_COL(), "io.delete_file() requires a string path"); }
                io_append_sync(path.s);
                int ok = (remove(path.s) == 0);
                value_drop(&path);
                PUSH(val_bool(ok));
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }

            op_OP_APPEND_FILE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "io.append_file");
                BloomValue data = POP();
                BloomValue path = POP();
                if (path.type != VAL_STR) {
                    value_drop(&path); value_drop(&data);
                    error_runtime(vm, ln, CURR_COL(), "io.append_file() requires a string path");
                }
                if (data.type != VAL_STR) {
                    value_drop(&path); value_drop(&data);
                    error_runtime(vm, ln, CURR_COL(), "io.append_file() requires string data");
                }
                if (!g_af_fp || !g_af_path || strcmp(g_af_path, path.s) != 0) {
                    io_append_close();
                    g_af_fp = fopen(path.s, "a");
                    if (!g_af_fp) {
                        value_drop(&path); value_drop(&data);
                        error_runtime(vm, ln, CURR_COL(), "io.append_file(): cannot open file");
                    }
                    /* The cached handle lives until exit or the next io.* touch;
                       keep it out of any child started by proc.run(). */
                    { int fd = fileno(g_af_fp); if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC); }
                    g_af_path = (char *)malloc(strlen(path.s) + 1);
                    if (g_af_path) strcpy(g_af_path, path.s);
                    atexit(io_append_close);
                }
                fputs(data.s, g_af_fp);
                value_drop(&path);
                value_drop(&data);
                PUSH(val_none());
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }

            op_OP_TYPE_OF: {
                BloomValue v = POP();
                const char *tn;
                switch (v.type) {
                    case VAL_INT:   tn = "int";   break;
                    case VAL_FLOAT: tn = "float"; break;
                    case VAL_STR:   tn = "str";   break;
                    case VAL_BOOL:  tn = "bool";  break;
                    case VAL_LIST:  tn = "list";  break;
                    case VAL_FUNC:  tn = "func";  break;
                    case VAL_MAP:   tn = "map";   break;
                    case VAL_HANDLE: tn = "handle"; break;
                    case VAL_REF:   tn = "ref";   break;
                    default:        tn = "none";  break;
                }
                value_drop(&v);
                PUSH(val_str(tn));
                DISPATCH();
            }

            op_OP_HELP: {
                BloomValue v = POP();
                bx_help(v);
                value_drop(&v);
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_EVAL: {
                int ln = CURR_LINE();
                BloomValue src = POP();
                if (src.type != VAL_STR) {
                    value_drop(&src);
                    error_runtime(vm, ln, CURR_COL(), "eval() requires a string");
                }
                if (g_eval_depth >= BX_MAX_PARSE_DEPTH) {
                    value_drop(&src);
                    error_compile(ln, 0,
                                  "eval nesting too deep: max %d",
                                  BX_MAX_PARSE_DEPTH);
                }
                /* Native stack headroom guard: catch the case where the next
                   vm_run()/parser/compiler frames would overflow the C stack
                   before the depth cap can fire (debug/ASan builds, small
                   RLIMIT_STACK).  Same catchable E200 as the depth cap. */
                char eval_stack_here;
                if (eval_stack_nearly_full(&eval_stack_here)) {
                    value_drop(&src);
                    error_compile(ln, 0,
                                  "eval nesting too deep: native stack limit reached");
                }
                g_eval_depth++;
                int volatile suppress_print = (vm->try_depth > 0);
                if (suppress_print) g_bx_error_print_suppress++;
                ErrorGuard eval_guard;
                error_guard_push(&eval_guard);
                if (setjmp(eval_guard.jmp) != 0) {
                    g_eval_depth--;
                    if (suppress_print) g_bx_error_print_suppress--;
                    value_drop(&src);
                    error_guard_pop(&eval_guard);
                    ABORT_SITE("OP_EVAL");
                    error_rethrow();
                }

                BloomValue result = vm_exec_source(src.s, vm->env);
                value_drop(&src);
                g_eval_depth--;
                if (suppress_print) g_bx_error_print_suppress--;
                error_guard_pop(&eval_guard);
                PUSH(result);
                DISPATCH();
            }

            op_OP_JSON_PARSE: {
                int ln = CURR_LINE();
                BloomValue strict_v = POP();
                BloomValue src = POP();
                if (src.type != VAL_STR) {
                    value_drop(&src);
                    value_drop(&strict_v);
                    error_runtime(vm, ln, CURR_COL(), "json.parse() requires a string");
                }
                if (strict_v.type != VAL_BOOL) {
                    value_drop(&src);
                    value_drop(&strict_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "json.parse() strict argument must be a bool");
                }
                char err[256];
                err[0] = '\0';
                /* Round 4, item E + R1: the parser allocates through
                   bx_malloc / bx_realloc and can raise a memory-limit abort.
                   The popped operands (and any result the parser already
                   stored in *out) are released here; in-progress containers,
                   pending values and buffers are released by bx_json_parse's
                   own ErrorGuard registry (see src/json.c). */
                volatile BloomValue result;
                result = val_none();
                ErrorGuard jg;
                error_guard_push(&jg);
                if (setjmp(jg.jmp) != 0) {
                    error_guard_pop(&jg);
                    value_drop((BloomValue *)&result);
                    value_drop(&src);
                    value_drop(&strict_v);
                    ABORT_SITE("OP_JSON_PARSE");
                    error_rethrow();
                }
                const BxJsonBackend *jb = bx_json_backend_default();
                int ok = jb->parse(src.s, strlen(src.s), strict_v.b,
                                   (BloomValue *)&result,
                                   err, sizeof(err), json_warn_cb);
                error_guard_pop(&jg);
                value_drop(&src);
                value_drop(&strict_v);
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s",
                                  err[0] ? err : "invalid JSON");
                PUSH((BloomValue)result);
                DISPATCH();
            }

            op_OP_JSON_STRINGIFY: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                char *volatile out = NULL;
                char err[256];
                err[0] = '\0';
                /* Round 4, item E: the stringifier builds its output with
                   bx_realloc; a memory-limit abort frees the partial buffer
                   and drops the popped operand.  val_str_take() owns `out`
                   (and frees it if its own allocation aborts), so the local
                   is cleared before that call. */
                ErrorGuard jg;
                error_guard_push(&jg);
                if (setjmp(jg.jmp) != 0) {
                    error_guard_pop(&jg);
                    if (out) bx_free((void *)out);
                    value_drop(&v);
                    ABORT_SITE("OP_JSON_STRINGIFY");
                    error_rethrow();
                }
                const BxJsonBackend *jb = bx_json_backend_default();
                int ok = jb->stringify(v, (char **)&out, err, sizeof(err));
                error_guard_pop(&jg);
                if (!ok) {
                    bx_free((void *)out);
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "%s",
                                  err[0] ? err : "cannot serialize value to JSON");
                }
                char *t = (char *)out;
                out = NULL;                     /* val_str_take owns the buffer */
                BloomValue sv = val_str_take(t); /* copies into a refcounted string */
                value_drop(&v);
                PUSH(sv);
                DISPATCH();
            }

            op_OP_JSON_STRINGIFY_VAR: {
                int ln   = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue *vp = env_get_ptr(vm->env, varname);
                if (!vp)
                    error_runtime(vm, ln, CURR_COL(), "undefined variable '%s'", varname);
                char *volatile out = NULL;
                char err[256];
                err[0] = '\0';
                /* Round 4, item E: see OP_JSON_STRINGIFY (the value itself
                   stays owned by the environment). */
                ErrorGuard jg;
                error_guard_push(&jg);
                if (setjmp(jg.jmp) != 0) {
                    error_guard_pop(&jg);
                    if (out) bx_free((void *)out);
                    ABORT_SITE("OP_JSON_STRINGIFY");
                    error_rethrow();
                }
                const BxJsonBackend *jb = bx_json_backend_default();
                int ok = jb->stringify(*vp, (char **)&out, err, sizeof(err));
                error_guard_pop(&jg);
                if (!ok) {
                    bx_free((void *)out);
                    error_runtime(vm, ln, CURR_COL(), "%s",
                                  err[0] ? err : "cannot serialize value to JSON");
                }
                char *t = (char *)out;
                out = NULL;                     /* val_str_take owns the buffer */
                PUSH(val_str_take(t)); /* copies into a refcounted string */
                DISPATCH();
            }


            /* ── Networking (net.c) ─────────────────────────────────────
             * Every net.c call returns 1/0 with a message; a 0 becomes a
             * catchable error_runtime(), exactly like json.parse().  Handles
             * are plain ints; net.c validates them, so a stale or bogus
             * handle is just another clean runtime error. */

            op_OP_NET_TCP: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.tcp");
                char err[256]; err[0] = '\0';
                int h = 0;
                if (!bx_net_open_tcp(&h, err, sizeof(err)))
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.tcp() failed");
                PUSH(val_int(h));
                DISPATCH();
            }

            op_OP_NET_BIND: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.bind");
                int argc = READ_BYTE();
                char err[256]; err[0] = '\0';
                if (argc == 3) {
                    BloomValue port_v = POP();
                    BloomValue host_v = POP();
                    BloomValue sock_v = POP();
                    if (sock_v.type != VAL_INT || host_v.type != VAL_STR ||
                        port_v.type != VAL_INT) {
                        value_drop(&sock_v); value_drop(&host_v); value_drop(&port_v);
                        error_runtime(vm, ln, CURR_COL(),
                                      "net.bind() expects (sock, host, port)");
                    }
                    int h = (int)sock_v.i;
                    int ok = bx_net_bind(h, host_v.s, (int)port_v.i, err, sizeof(err));
                    value_drop(&sock_v); value_drop(&host_v); value_drop(&port_v);
                    if (!ok)
                        error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.bind() failed");
                    PUSH(val_int(h));
                } else {
                    BloomValue port_v = POP();
                    BloomValue host_v = POP();
                    if (host_v.type != VAL_STR || port_v.type != VAL_INT) {
                        value_drop(&host_v); value_drop(&port_v);
                        error_runtime(vm, ln, CURR_COL(), "net.bind() expects (host, port)");
                    }
                    int h = 0;
                    int ok = bx_net_open_tcp(&h, err, sizeof(err));
                    if (ok)
                        ok = bx_net_bind(h, host_v.s, (int)port_v.i, err, sizeof(err));
                    if (!ok) {
                        if (h > 0) {
                            char scratch[64];
                            bx_net_close(h, scratch, sizeof(scratch));
                        }
                        char msg[256];
                        snprintf(msg, sizeof(msg), "%s", err[0] ? err : "net.bind() failed");
                        value_drop(&host_v); value_drop(&port_v);
                        error_runtime(vm, ln, CURR_COL(), "%s", msg);
                    }
                    value_drop(&host_v); value_drop(&port_v);
                    PUSH(val_int(h));
                }
                DISPATCH();
            }

            op_OP_NET_LISTEN: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.listen");
                BloomValue backlog_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || backlog_v.type != VAL_INT) {
                    value_drop(&sock_v); value_drop(&backlog_v);
                    error_runtime(vm, ln, CURR_COL(), "net.listen() expects (sock, backlog)");
                }
                char err[256]; err[0] = '\0';
                int ok = bx_net_listen((int)sock_v.i, (int)backlog_v.i, err, sizeof(err));
                value_drop(&sock_v); value_drop(&backlog_v);
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.listen() failed");
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_ACCEPT: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.accept");
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT) {
                    value_drop(&sock_v);
                    error_runtime(vm, ln, CURR_COL(), "net.accept() requires a socket handle");
                }
                char err[256]; err[0] = '\0';
                int out = 0;
                int ok = bx_net_accept((int)sock_v.i, &out, err, sizeof(err));
                value_drop(&sock_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.accept() failed");
                PUSH(val_int(out));
                DISPATCH();
            }

            op_OP_NET_CONNECT: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.connect");
                BloomValue force_v = POP();
                BloomValue port_v = POP();
                BloomValue host_v = POP();
                if (host_v.type != VAL_STR || port_v.type != VAL_INT ||
                    force_v.type != VAL_INT) {
                    value_drop(&host_v); value_drop(&port_v); value_drop(&force_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "net.connect() expects (host, port [, force_size])");
                }
                char err[256]; err[0] = '\0';
                int out = 0;
                int ok = bx_net_connect(host_v.s, (int)port_v.i, (int)force_v.i,
                                        &out, err, sizeof(err));
                value_drop(&host_v); value_drop(&port_v); value_drop(&force_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok) {
                    /* On failure net.connect has already freed its handle. */
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.connect() failed");
                }
                PUSH(val_int(out));
                DISPATCH();
            }

            op_OP_NET_SEND: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.send");
                BloomValue data_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || data_v.type != VAL_STR) {
                    value_drop(&sock_v); value_drop(&data_v);
                    error_runtime(vm, ln, CURR_COL(), "net.send() expects (sock, string)");
                }
                char err[256]; err[0] = '\0';
                size_t queued = 0;
                int ok = bx_net_send((int)sock_v.i, data_v.s, strlen(data_v.s),
                                     &queued, err, sizeof(err));
                value_drop(&sock_v); value_drop(&data_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.send() failed");
                PUSH(val_int((long long)queued));
                DISPATCH();
            }

            op_OP_NET_RECV: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.recv");
                BloomValue max_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || max_v.type != VAL_INT) {
                    value_drop(&sock_v); value_drop(&max_v);
                    error_runtime(vm, ln, CURR_COL(), "net.recv() expects (sock, max_bytes)");
                }
                char err[256]; err[0] = '\0';
                char *volatile out = NULL;
                size_t outlen = 0;
                int eof = 0, timedout = 0;
                int ok;
                /* Round 4, item E: bx_net_recv() allocates its receive buffer
                   with bx_malloc and can raise a memory-limit abort; free the
                   partial buffer and drop the (integer) operands on abort. */
                ErrorGuard ng;
                error_guard_push(&ng);
                if (setjmp(ng.jmp) != 0) {
                    error_guard_pop(&ng);
                    if (out) bx_free((void *)out);
                    value_drop(&sock_v); value_drop(&max_v);
                    ABORT_SITE("OP_NET_RECV");
                    error_rethrow();
                }
                ok = bx_net_recv((int)sock_v.i, (size_t)max_v.i, (char **)&out, &outlen,
                                 &eof, &timedout, err, sizeof(err));
                error_guard_pop(&ng);
                value_drop(&sock_v); value_drop(&max_v);
                if (!ok) {
                    bx_free((void *)out);
                    limit_check(vm, ln, CURR_COL());
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.recv() failed");
                }
                if (eof) {
                    bx_free((void *)out);    /* bx_net_recv() returns a bx_ block */
                    PUSH(val_none());
                } else if (timedout || !out) {
                    bx_free((void *)out);
                    PUSH(val_str(""));
                } else {
                    PUSH(val_str_take((char *)out));
                }
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }

            op_OP_NET_CLOSE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.close");
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT) {
                    value_drop(&sock_v);
                    error_runtime(vm, ln, CURR_COL(), "net.close() requires a socket handle");
                }
                char err[256]; err[0] = '\0';
                int ok = bx_net_close((int)sock_v.i, err, sizeof(err));
                value_drop(&sock_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.close() failed");
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_SETTIMEOUT: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.settimeout");
                BloomValue sec_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT ||
                    (sec_v.type != VAL_INT && sec_v.type != VAL_FLOAT)) {
                    value_drop(&sock_v); value_drop(&sec_v);
                    error_runtime(vm, ln, CURR_COL(), "net.settimeout() expects (sock, seconds)");
                }
                char err[256]; err[0] = '\0';
                double secs = sec_v.type == VAL_INT ? (double)sec_v.i : sec_v.f;
                int ok = bx_net_settimeout((int)sock_v.i, secs, err, sizeof(err));
                value_drop(&sock_v); value_drop(&sec_v);
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.settimeout() failed");
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_SETHEARTBEAT: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.setheartbeat");
                BloomValue sec_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT ||
                    (sec_v.type != VAL_INT && sec_v.type != VAL_FLOAT)) {
                    value_drop(&sock_v); value_drop(&sec_v);
                    error_runtime(vm, ln, CURR_COL(), "net.setheartbeat() expects (sock, seconds)");
                }
                char err[256]; err[0] = '\0';
                double secs = sec_v.type == VAL_INT ? (double)sec_v.i : sec_v.f;
                int ok = bx_net_setheartbeat((int)sock_v.i, secs, err, sizeof(err));
                value_drop(&sock_v); value_drop(&sec_v);
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.setheartbeat() failed");
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_FLUSH: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.flush");
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT) {
                    value_drop(&sock_v);
                    error_runtime(vm, ln, CURR_COL(), "net.flush() requires a socket handle");
                }
                char err[256]; err[0] = '\0';
                int ok = bx_net_flush((int)sock_v.i, err, sizeof(err));
                value_drop(&sock_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.flush() failed");
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_SEND_FILE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.send_file");
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "net.send_file");
                BloomValue path_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || path_v.type != VAL_STR) {
                    value_drop(&sock_v); value_drop(&path_v);
                    error_runtime(vm, ln, CURR_COL(), "net.send_file() expects (sock, path)");
                }
                char err[256]; err[0] = '\0';
                unsigned long long bytes = 0;
                int ok = bx_net_send_file((int)sock_v.i, path_v.s, &bytes,
                                          err, sizeof(err));
                value_drop(&sock_v); value_drop(&path_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.send_file() failed");
                PUSH(val_int((long long)bytes));
                DISPATCH();
            }

            op_OP_NET_RECV_FILE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.recv_file");
                cap_require(vm, BX_CAP_IO, ln, CURR_COL(), "net.recv_file");
                BloomValue path_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || path_v.type != VAL_STR) {
                    value_drop(&sock_v); value_drop(&path_v);
                    error_runtime(vm, ln, CURR_COL(), "net.recv_file() expects (sock, path)");
                }
                char err[256]; err[0] = '\0';
                char name[BX_NET_MAX_NAME + 1]; name[0] = '\0';
                unsigned long long bytes = 0;
                int ok = bx_net_recv_file((int)sock_v.i, path_v.s, name, sizeof(name),
                                          &bytes, err, sizeof(err));
                value_drop(&sock_v); value_drop(&path_v);
                limit_check(vm, ln, CURR_COL());
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "%s", err[0] ? err : "net.recv_file() failed");
                /* Round 4, item E: building the result map allocates; a
                   memory-limit abort releases the partial map and name. */
                volatile BloomValue res;
                res = val_map_empty();
                BloomValue volatile nm;
                nm = val_none();
                ErrorGuard fg;
                error_guard_push(&fg);
                if (setjmp(fg.jmp) != 0) {
                    error_guard_pop(&fg);
                    value_drop((BloomValue *)&nm);
                    value_drop((BloomValue *)&res);
                    ABORT_SITE("OP_NET_RECV_FILE");
                    error_rethrow();
                }
                nm = val_str(name);
                map_set((BloomValue *)&res, "name", (BloomValue)nm); /* map_set clones */
                value_drop((BloomValue *)&nm);
                nm = val_none();
                map_set((BloomValue *)&res, "bytes", val_int((long long)bytes));
                error_guard_pop(&fg);
                PUSH((BloomValue)res);
                limit_check(vm, ln, CURR_COL());
                DISPATCH();
            }

            op_OP_NET_LOCAL_PORT: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.local_port");
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT) {
                    value_drop(&sock_v);
                    error_runtime(vm, ln, CURR_COL(), "net.local_port() requires a socket handle");
                }
                int port = bx_net_local_port((int)sock_v.i);
                value_drop(&sock_v);
                if (port < 0)
                    error_runtime(vm, ln, CURR_COL(), "net.local_port(): invalid or unbound socket handle");
                PUSH(val_int(port));
                DISPATCH();
            }

            op_OP_NET_CHUNK: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.chunk");
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT) {
                    value_drop(&sock_v);
                    error_runtime(vm, ln, CURR_COL(), "net.chunk() requires a socket handle");
                }
                uint32_t cs = bx_net_chunk((int)sock_v.i);
                value_drop(&sock_v);
                limit_check(vm, ln, CURR_COL());
                PUSH(val_int((long long)cs));
                DISPATCH();
            }

            op_OP_NET_NEGOTIATE: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.negotiate");
                BloomValue b_v = POP();
                BloomValue a_v = POP();
                if (a_v.type != VAL_LIST || b_v.type != VAL_LIST) {
                    value_drop(&a_v); value_drop(&b_v);
                    error_runtime(vm, ln, CURR_COL(), "net.negotiate() expects two lists of sizes");
                }
                uint32_t la[64], lb[64];
                int na = a_v.list.len > 64 ? 64 : a_v.list.len;
                int nb = b_v.list.len > 64 ? 64 : b_v.list.len;
                for (int i = 0; i < na; i++) {
                    if (a_v.list.items[i].type != VAL_INT) {
                        value_drop(&a_v); value_drop(&b_v);
                        error_runtime(vm, ln, CURR_COL(), "net.negotiate(): sizes must be integers");
                    }
                    la[i] = a_v.list.items[i].i < 0 ? 0u : (uint32_t)a_v.list.items[i].i;
                }
                for (int i = 0; i < nb; i++) {
                    if (b_v.list.items[i].type != VAL_INT) {
                        value_drop(&a_v); value_drop(&b_v);
                        error_runtime(vm, ln, CURR_COL(), "net.negotiate(): sizes must be integers");
                    }
                    lb[i] = b_v.list.items[i].i < 0 ? 0u : (uint32_t)b_v.list.items[i].i;
                }
                uint32_t chosen = 0;
                bx_net_negotiate(la, na, lb, nb, &chosen);
                value_drop(&a_v); value_drop(&b_v);
                limit_check(vm, ln, CURR_COL());
                PUSH(val_int((long long)chosen));
                DISPATCH();
            }

            op_OP_NET_TEST_DROP: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.test_drop");
                BloomValue n_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || n_v.type != VAL_INT) {
                    value_drop(&sock_v); value_drop(&n_v);
                    error_runtime(vm, ln, CURR_COL(), "net.test_drop() expects (sock, count)");
                }
                bx_net_test_drop((int)sock_v.i, (int)n_v.i);
                value_drop(&sock_v); value_drop(&n_v);
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_TEST_DUP: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.test_dup");
                BloomValue n_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || n_v.type != VAL_INT) {
                    value_drop(&sock_v); value_drop(&n_v);
                    error_runtime(vm, ln, CURR_COL(), "net.test_dup() expects (sock, count)");
                }
                bx_net_test_dup((int)sock_v.i, (int)n_v.i);
                value_drop(&sock_v); value_drop(&n_v);
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_TEST_LEGACY: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.test_legacy");
                BloomValue on_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || on_v.type != VAL_INT) {
                    value_drop(&sock_v); value_drop(&on_v);
                    error_runtime(vm, ln, CURR_COL(), "net.test_legacy() expects (sock, 0|1)");
                }
                bx_net_test_legacy((int)sock_v.i, (int)on_v.i);
                value_drop(&sock_v); value_drop(&on_v);
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_NET_TEST_FD: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.test_fd");
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT) {
                    value_drop(&sock_v);
                    error_runtime(vm, ln, CURR_COL(), "net.test_fd() requires a socket handle");
                }
                int fd = bx_net_test_fd((int)sock_v.i);
                value_drop(&sock_v);
                PUSH(val_int(fd));
                DISPATCH();
            }

            op_OP_NET_TEST_RAW: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_NET, ln, CURR_COL(), "net.test_raw");
                BloomValue pl_v = POP();
                BloomValue len_v = POP();
                BloomValue nt_v = POP();
                BloomValue tag_v = POP();
                BloomValue type_v = POP();
                BloomValue sock_v = POP();
                if (sock_v.type != VAL_INT || type_v.type != VAL_INT ||
                    tag_v.type != VAL_INT || nt_v.type != VAL_INT ||
                    len_v.type != VAL_INT || pl_v.type != VAL_STR) {
                    value_drop(&sock_v); value_drop(&type_v); value_drop(&tag_v);
                    value_drop(&nt_v); value_drop(&len_v); value_drop(&pl_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "net.test_raw() expects (sock, type, tag, next_tag, length, payload)");
                }
                int ok = bx_net_test_raw((int)sock_v.i, (unsigned)type_v.i,
                                         (uint32_t)tag_v.i, (uint32_t)nt_v.i,
                                         (uint32_t)len_v.i, pl_v.s, strlen(pl_v.s));
                value_drop(&sock_v); value_drop(&type_v); value_drop(&tag_v);
                value_drop(&nt_v); value_drop(&len_v); value_drop(&pl_v);
                if (!ok)
                    error_runtime(vm, ln, CURR_COL(), "net.test_raw(): write failed");
                PUSH(val_none());
                DISPATCH();
            }

            op_OP_PROC_RUN: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_PROC, ln, CURR_COL(), "proc.run");
                BloomValue args_v = POP();
                BloomValue prog_v = POP();
                if (prog_v.type != VAL_STR || args_v.type != VAL_LIST) {
                    value_drop(&prog_v); value_drop(&args_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "proc.run() expects (program: str, args: list of str)");
                }
                if (bx_vm_str_has_nul(prog_v.s)) {
                    value_drop(&prog_v); value_drop(&args_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "proc.run(): program name contains a NUL byte");
                }
                int argc = args_v.list.len;
                if (argc > BX_PROC_MAX_ARGS) {
                    value_drop(&prog_v); value_drop(&args_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "proc.run(): too many arguments (%d, limit %d)",
                                  argc, BX_PROC_MAX_ARGS);
                }
                const char **volatile argv = NULL;
                int bad = -1, nul = -1;
                if (argc > 0) {
                    argv = (const char **)malloc((size_t)argc * sizeof(char *));
                    if (!argv) {
                        value_drop(&prog_v); value_drop(&args_v);
                        error_runtime(vm, ln, CURR_COL(), "proc.run(): out of memory");
                    }
                    for (int i = 0; i < argc; i++) {
                        BloomValue item = args_v.list.items[i];
                        if (item.type != VAL_STR) { bad = i; break; }
                        if (bx_vm_str_has_nul(item.s)) { nul = i; break; }
                        argv[i] = item.s;
                    }
                }
                if (bad >= 0) {
                    const char *got = value_type_name(args_v.list.items[bad].type);
                    free(argv);
                    value_drop(&prog_v); value_drop(&args_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "proc.run(): argument %d must be a string (got %s)",
                                  bad, got);
                }
                if (nul >= 0) {
                    free(argv);
                    value_drop(&prog_v); value_drop(&args_v);
                    error_runtime(vm, ln, CURR_COL(),
                                  "proc.run(): argument %d contains a NUL byte", nul);
                }
                char err[512]; err[0] = '\0';
                char *out_s = NULL, *err_s = NULL;
                size_t out_len = 0, err_len = 0;
                int exit_code = -1;
                /* Capture buffers reserve room for the string header, so
                   the captured bytes become BloomX strings without a second
                   copy (val_str_adopt below). */
                size_t pre = val_str_prefix_bytes();
                /* Round 4, item E: bx_proc_run() grows its capture buffers
                   with bx_malloc / bx_realloc and can raise a memory-limit
                   abort; free argv, the partial capture buffers and the
                   popped operands before unwinding.  (Buffers still inside
                   bx_proc_run() and an unreaped child on abort are documented
                   residuals in docs/archive/hardening/ROUND4_ABORT_AUDIT.md.) */
                int ok;
                ErrorGuard cg;
                error_guard_push(&cg);
                if (setjmp(cg.jmp) != 0) {
                    error_guard_pop(&cg);
                    free(argv);
                    if (out_s) bx_free(out_s);
                    if (err_s) bx_free(err_s);
                    value_drop(&prog_v);
                    value_drop(&args_v);
                    ABORT_SITE("OP_PROC_RUN");
                    error_rethrow();
                }
                /* D2: bound proc.run by the remaining script time budget
                   and by the host-configured default timeout.  If the budget
                   has already run out, do not start the child at all. */
                limit_check(vm, ln, CURR_COL());
                uint64_t tmo = 0;
                {
                    uint64_t rem = bx_limit_remaining_ns();
                    uint64_t budget_ms = 0;
                    if (rem != BX_LIMIT_NO_DEADLINE)
                        budget_ms = rem == 0 ? 0 : (rem + 999999ULL) / 1000000ULL;
                    uint64_t def_ms = g_bx_proc_timeout_ms;
                    if (budget_ms && def_ms) tmo = budget_ms < def_ms ? budget_ms : def_ms;
                    else                     tmo = budget_ms ? budget_ms : def_ms;
                }
                ok = bx_proc_run(prog_v.s, argv, argc, pre,
                                 &out_s, &out_len, &err_s, &err_len,
                                 &exit_code, err, sizeof(err),
                                 tmo, g_bx_limit_flag);
                error_guard_pop(&cg);
                free(argv);
                value_drop(&prog_v);
                value_drop(&args_v);
                if (ok != 1) {
                    /* on failure bx_proc_run leaves the out pointers NULL */
                    if (out_s) bx_free(out_s);
                    if (err_s) bx_free(err_s);
                    /* -2: the stop byte fired while waiting: the script
                       budget ran out, raise the uncatchable E901. */
                    if (ok == -2) bx_limit_exceeded(vm, ln, CURR_COL());
                    /* -1 (timeout) or a failure: if the budget ran out in the
                       meantime, the limit error wins; otherwise it is an
                       ordinary catchable runtime error. */
                    limit_check(vm, ln, CURR_COL());
                    error_runtime(vm, ln, CURR_COL(), "%s",
                                  err[0] ? err : "proc.run() failed");
                }
                BloomValue so = val_str_adopt(out_s, out_len);
                BloomValue se = val_str_adopt(err_s, err_len);
                /* val_map_of3() frees the partial map and any value not yet
                   stored when it aborts, so this guard only tags the site. */
                BloomValue res;
                ErrorGuard mg;
                error_guard_push(&mg);
                if (setjmp(mg.jmp) != 0) {
                    error_guard_pop(&mg);
                    ABORT_SITE("OP_PROC_RUN");
                    error_rethrow();
                }
                res = val_map_of3("stdout", so,
                                  "stderr", se,
                                  "exit_code", val_int((long long)exit_code));
                error_guard_pop(&mg);
                PUSH(res);
                DISPATCH();
            }

            op_OP_LIST_POP: {
                int ln   = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue *lv = env_get_ptr(vm->env, varname);
                if (!lv) error_runtime(vm, ln, CURR_COL(), "list.pop(): undefined variable");
                if (lv->type != VAL_LIST) error_runtime(vm, ln, CURR_COL(), "list.pop(): not a list");
                if (lv->list.len == 0) error_runtime(vm, ln, CURR_COL(), "list.pop() called on empty list");
                bx_list_cow(lv);                          /* COW when shared */
                int last = lv->list.len - 1;
                BloomValue item = lv->list.items[last];   /* moves ownership out */
                lv->list.items[last] = val_none();
                lv->list.len = last;
                ((BxListHdr *)lv->list.items)[-1].len = last;
                PUSH(item);
                DISPATCH();
            }

            op_OP_LIST_POP_STACK: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_LIST) { value_drop(&v); error_runtime(vm, ln, CURR_COL(), "list.pop() requires a list"); }
                if (v.list.len == 0) { value_drop(&v); error_runtime(vm, ln, CURR_COL(), "list.pop() called on empty list"); }
                int last = v.list.len - 1;
                BloomValue item = value_clone(v.list.items[last]);
                v.list.len = last;
                value_drop(&v);
                PUSH(item);
                DISPATCH();
            }

            op_OP_LIST_FIRST: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_LIST || v.list.len == 0) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "list.first() called on empty list");
                }
                BloomValue result = value_clone(v.list.items[0]);
                value_drop(&v);
                PUSH(result);
                DISPATCH();
            }

            op_OP_LIST_LAST: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_LIST || v.list.len == 0) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "list.last() called on empty list");
                }
                BloomValue result = value_clone(v.list.items[v.list.len - 1]);
                value_drop(&v);
                PUSH(result);
                DISPATCH();
            }

            op_OP_LIST_SORT: {
                int ln = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue *lv = env_get_ptr(vm->env, varname);
                if (!lv) error_runtime(vm, ln, CURR_COL(), "list.sort(): undefined variable");
                if (lv->type != VAL_LIST) error_runtime(vm, ln, CURR_COL(), "list.sort(): not a list");
                if (lv->list.len <= 1) DISPATCH();
                bx_list_cow(lv);                          /* COW when shared */

                if (bx_list_sort_items(lv->list.items, lv->list.len)) {
                    error_runtime(vm, ln, CURR_COL(), "list.sort(): only int/float/str supported");
                }
                DISPATCH();
            }
            op_OP_LIST_SORT_STACK: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_LIST) { value_drop(&v); error_runtime(vm, ln, CURR_COL(), "list.sort() requires a list"); }
                if (v.list.len > 1) {
                    /* Round 4, item E: bx_list_cow() / bx_list_sort_items()
                       can raise a memory-limit abort while v is owned. */
                    ErrorGuard sg;
                    error_guard_push(&sg);
                    if (setjmp(sg.jmp) != 0) {
                        error_guard_pop(&sg);
                        value_drop(&v);
                        ABORT_SITE("OP_LIST_SORT_STACK");
                        error_rethrow();
                    }
                    bx_list_cow(&v);                      /* COW when shared */
                    if (bx_list_sort_items(v.list.items, v.list.len)) {
                        error_guard_pop(&sg);
                        value_drop(&v);
                        error_runtime(vm, ln, CURR_COL(), "list.sort(): only int/float/str supported");
                    }
                    error_guard_pop(&sg);
                }
                value_drop(&v);
                DISPATCH();
            }
            op_OP_LIST_SLICE: {
                int ln = CURR_LINE();
                BloomValue end_v = POP();
                BloomValue start_v = POP();
                BloomValue list_v = POP();
                if (list_v.type != VAL_LIST) {
                    value_drop(&end_v);
                    value_drop(&start_v);
                    value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.slice() requires a list");
                }
                if (start_v.type != VAL_INT || end_v.type != VAL_INT) {
                    value_drop(&end_v);
                    value_drop(&start_v);
                    value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.slice() requires integer indices");
                }
                long long start = start_v.i;
                long long end = end_v.i;
                long long len = list_v.list.len;
                if (start < 0) start += len;
                if (end < 0) end += len;
                if (start < 0) start = 0;
                if (end > len) end = len;
                if (start > len) start = len;
                if (end < start) end = start;

                /* bx_list_alloc() can raise an uncatchable memory-limit
                   longjmp (and value_clone() a later one for heap items):
                   release the partial list and the popped operands. */
                int n = (int)(end - start);
                BloomValue *volatile items = NULL;
                ErrorGuard sg;
                error_guard_push(&sg);
                if (setjmp(sg.jmp) != 0) {
                    error_guard_pop(&sg);
                    if (items) {
                        BloomValue partial;
                        partial.type = VAL_LIST;
                        partial.list.items = (BloomValue *)items;
                        partial.list.len = n;
                        value_drop(&partial);
                    }
                    value_drop(&list_v);
                    value_drop(&start_v);
                    value_drop(&end_v);
                    ABORT_SITE("OP_LIST_SLICE");
                    error_rethrow();
                }
                if (n > 0) {
                    items = bx_list_alloc(n);
                    for (int i = 0; i < n; i++) {
                        ((BloomValue *)items)[i] = value_clone(list_v.list.items[(int)start + i]);
                    }
                }
                value_drop(&list_v);
                value_drop(&start_v);
                value_drop(&end_v);
                error_guard_pop(&sg);
                BloomValue out;
                out.type = VAL_LIST;
                out.list.items = (BloomValue *)items;
                out.list.len = n;
                PUSH(out);
                DISPATCH();
            }

            op_OP_LIST_MERGE: {
                int ln = CURR_LINE();
                BloomValue b = POP();
                BloomValue a = POP();
                if (a.type != VAL_LIST || b.type != VAL_LIST) {
                    value_drop(&a); value_drop(&b);
                    error_runtime(vm, ln, CURR_COL(), "list.merge() requires two lists");
                }
                /* The result allocation can raise an uncatchable memory-limit
                   error (longjmp past this opcode, leaving the popped
                   operands orphaned).  Catch it here, drop the operands and
                   any half-built result, then rethrow. */
                int total = a.list.len + b.list.len;
                BloomValue *volatile items = NULL;
                ErrorGuard mg;
                error_guard_push(&mg);
                if (setjmp(mg.jmp) != 0) {
                    error_guard_pop(&mg);
                    if (items) {
                        BloomValue partial;
                        partial.type = VAL_LIST;
                        partial.list.items = (BloomValue *)items;
                        partial.list.len = total;
                        value_drop(&partial);
                    }
                    value_drop(&a);
                    value_drop(&b);
                    ABORT_SITE("OP_LIST_MERGE");
                    error_rethrow();
                }
                items = bx_list_alloc(total);
                for (int i = 0; i < a.list.len; i++)
                    ((BloomValue *)items)[i] = value_clone(a.list.items[i]);
                for (int i = 0; i < b.list.len; i++)
                    ((BloomValue *)items)[a.list.len + i] = value_clone(b.list.items[i]);
                error_guard_pop(&mg);
                BloomValue res;
                res.type = VAL_LIST;
                res.list.items = (BloomValue *)items;
                res.list.len = total;
                value_drop(&a);
                value_drop(&b);
                PUSH(res);
                DISPATCH();
            }

            op_OP_LIST_AT: {
                int ln = CURR_LINE();
                BloomValue idx_v = POP();
                BloomValue list_v = POP();
                if (list_v.type != VAL_LIST) {
                    value_drop(&idx_v); value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.at() requires a list");
                }
                if (idx_v.type != VAL_INT) {
                    value_drop(&idx_v); value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.at() requires an integer index");
                }
                long long idx = idx_v.i;
                long long len = list_v.list.len;
                if (idx < 0) idx += len;
                BloomValue out;
                if (idx < 0 || idx >= len)
                    out = val_none();
                else
                    out = value_clone(list_v.list.items[idx]);
                value_drop(&list_v);
                value_drop(&idx_v);
                PUSH(out);
                DISPATCH();
            }

            op_OP_LIST_TYPE: {
                int ln = CURR_LINE();
                BloomValue v = POP();
                if (v.type != VAL_LIST) {
                    value_drop(&v);
                    error_runtime(vm, ln, CURR_COL(), "list.type() requires a list");
                }
                /* Round 4, item E: val_str() can raise a memory-limit abort
                   while v is still owned here. */
                BloomValue out;
                ErrorGuard tg;
                error_guard_push(&tg);
                if (setjmp(tg.jmp) != 0) {
                    error_guard_pop(&tg);
                    value_drop(&v);
                    ABORT_SITE("OP_LIST_TYPE");
                    error_rethrow();
                }
                if (v.list.len == 0) {
                    out = val_str("empty");
                } else {
                    ValueType t0 = v.list.items[0].type;
                    int same = 1;
                    for (int i = 1; i < v.list.len; i++)
                        if (v.list.items[i].type != t0) { same = 0; break; }
                    out = val_str(same ? value_type_name(t0) : "mixed");
                }
                error_guard_pop(&tg);
                value_drop(&v);
                PUSH(out);
                DISPATCH();
            }

            op_OP_LIST_TYPED: {
                int ln = CURR_LINE();
                BloomValue type_v = POP();
                BloomValue list_v = POP();
                if (list_v.type != VAL_LIST) {
                    value_drop(&type_v); value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.typed() requires a list");
                }
                if (type_v.type != VAL_STR) {
                    value_drop(&type_v); value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.typed() requires a type name string");
                }
                if (bx_vm_str_has_nul(type_v.s)) {
                    value_drop(&type_v); value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "list.typed(): type name contains a NUL byte");
                }
                static const char *const k_valid[] = {
                    "any", "empty", "int", "float", "str", "bool", "none",
                    "list", "map", "func", "mixed"
                };
                int known = 0;
                for (size_t k = 0; k < sizeof(k_valid) / sizeof(k_valid[0]); k++)
                    if (strcmp(type_v.s, k_valid[k]) == 0) { known = 1; break; }
                if (!known) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "list.typed(): unknown type name '%s' (valid: any, int, float, str, bool, none, list, map, func, mixed)",
                             type_v.s);
                    value_drop(&type_v); value_drop(&list_v);
                    error_runtime(vm, ln, CURR_COL(), "%s", msg);
                }
                const char *want = type_v.s;
                if (strcmp(want, "any") != 0 && list_v.list.len > 0) {
                    ValueType t0 = list_v.list.items[0].type;
                    int same = 1;
                    for (int i = 1; i < list_v.list.len; i++)
                        if (list_v.list.items[i].type != t0) { same = 0; break; }
                    const char *actual = same ? value_type_name(t0) : "mixed";
                    if (strcmp(actual, want) != 0) {
                        int bad = 0;
                        if (strcmp(want, "mixed") != 0) {
                            for (int i = 0; i < list_v.list.len; i++) {
                                if (strcmp(value_type_name(list_v.list.items[i].type), want) != 0) {
                                    bad = i;
                                    break;
                                }
                            }
                        }
                        char msg[256];
                        snprintf(msg, sizeof(msg), "list.typed(): expected %s, got %s at index %d",
                                 want, value_type_name(list_v.list.items[bad].type), bad);
                        value_drop(&type_v); value_drop(&list_v);
                        error_runtime(vm, ln, CURR_COL(), "%s", msg);
                    }
                }
                value_drop(&type_v);
                PUSH(list_v);
                DISPATCH();
            }

            op_OP_MAP_GEN_SNAP: {
                BloomValue v = POP();
                long long gen = (v.type == VAL_MAP) ? (long long)v.map.gen : 0;
                value_drop(&v);
                PUSH(val_int(gen));
                DISPATCH();
            }

            op_OP_MAP_GEN_CHECK: {
                BloomValue snap = POP();
                BloomValue val = POP();
                if (val.type == VAL_MAP) {
                    long long current_gen = (long long)val.map.gen;
                    long long saved_gen = (snap.type == VAL_INT) ? snap.i : 0;
                    if (current_gen != saved_gen) {
                        value_drop(&snap);
                        value_drop(&val);
                        error_runtime(vm, CURR_LINE(), CURR_COL(), "map modified during iteration");
                    }
                }
                value_drop(&snap);
                value_drop(&val);
                DISPATCH();
            }

            op_OP_MAP_GEN_SNAP_VAR: {
                int nidx = READ_BYTE();
                BloomValue *v = env_get_ptr(vm->env, frame->chunk->names[nidx]);
                if (v && v->type == VAL_MAP) PUSH(val_int(v->map.gen));
                else PUSH(val_int(-1));
                DISPATCH();
            }

            op_OP_MAP_GEN_CHECK_VAR: {
                int ln = CURR_LINE();
                int var_idx = READ_BYTE();
                int snap_idx = READ_BYTE();
                BloomValue *snap = env_get_ptr(vm->env, frame->chunk->names[snap_idx]);
                if (!snap || snap->type != VAL_INT || snap->i < 0) DISPATCH();
                BloomValue *v = env_get_ptr(vm->env, frame->chunk->names[var_idx]);
                if (!v || v->type != VAL_MAP || (long long)v->map.gen != snap->i) {
                    error_runtime(vm, ln, CURR_COL(), "map modified during iteration");
                }
                DISPATCH();
            }

            op_OP_MAP_GET: {
                int ln = CURR_LINE();
                BloomValue key = POP();
                BloomValue map = POP();
                if (map.type != VAL_MAP || key.type != VAL_STR) {
                    value_drop(&key);
                    value_drop(&map);
                    error_runtime(vm, ln, CURR_COL(), "map.get() requires (map, string)");
                }
                BloomValue out = map_get(&map, key.s);
                value_drop(&key);
                value_drop(&map);
                PUSH(out);
                DISPATCH();
            }
            op_OP_MAP_HAS: {
                int ln = CURR_LINE();
                BloomValue key = POP();
                BloomValue map = POP();
                if (map.type != VAL_MAP || key.type != VAL_STR) {
                    value_drop(&key);
                    value_drop(&map);
                    error_runtime(vm, ln, CURR_COL(), "map.has() requires (map, string)");
                }
                int has = map_has(&map, key.s);
                value_drop(&key);
                value_drop(&map);
                PUSH(val_bool(has));
                DISPATCH();
            }
            op_OP_MAP_DEL: {
                int ln = CURR_LINE();
                BloomValue key = POP();
                BloomValue map = POP();
                if (map.type != VAL_MAP || key.type != VAL_STR) {
                    value_drop(&key); value_drop(&map);
                    error_runtime(vm, ln, CURR_COL(), "map.del() requires (map, string)");
                }
                /* Round 4, item E: map_del() can raise a memory-limit abort
                   (storage rebuild) while key and map are owned here. */
                ErrorGuard dg;
                error_guard_push(&dg);
                if (setjmp(dg.jmp) != 0) {
                    error_guard_pop(&dg);
                    value_drop(&key);
                    value_drop(&map);
                    ABORT_SITE("OP_MAP_DEL");
                    error_rethrow();
                }
                map_del(&map, key.s);
                error_guard_pop(&dg);
                value_drop(&key);
                value_drop(&map);
                DISPATCH();
            }
            op_OP_MAP_DEL_VAR: {
                int ln = CURR_LINE();
                int nidx = READ_BYTE();
                const char *varname = frame->chunk->names[nidx];
                BloomValue key = POP();
                BloomValue *map = env_get_ptr(vm->env, varname);
                if (!map) {
                    value_drop(&key);
                    error_runtime(vm, ln, CURR_COL(), "map.del: undefined variable '%s'", varname);
                }
                if (map->type != VAL_MAP || key.type != VAL_STR) {
                    value_drop(&key);
                    error_runtime(vm, ln, CURR_COL(), "map.del() requires (map, string)");
                }
                /* Round 4, item E: map_del() can raise a memory-limit abort
                   while the popped key is owned here. */
                ErrorGuard dg;
                error_guard_push(&dg);
                if (setjmp(dg.jmp) != 0) {
                    error_guard_pop(&dg);
                    value_drop(&key);
                    ABORT_SITE("OP_MAP_DEL_VAR");
                    error_rethrow();
                }
                map_del(map, key.s);
                error_guard_pop(&dg);
                value_drop(&key);
                DISPATCH();
            }

            op_OP_MAP_MERGE: {
                int ln = CURR_LINE();
                BloomValue map_b = POP();
                BloomValue map_a = POP();
                if (map_a.type != VAL_MAP || map_b.type != VAL_MAP) {
                    value_drop(&map_a); value_drop(&map_b);
                    error_runtime(vm, ln, CURR_COL(), "map.merge() requires (map, map)");
                }

                /* Round 4, item E: building the result map can raise a
                   memory-limit abort; `res` and both popped operands are
                   released before unwinding. */
                BloomValue volatile res;
                res = val_map_empty();
                ErrorGuard mg;
                error_guard_push(&mg);
                if (setjmp(mg.jmp) != 0) {
                    error_guard_pop(&mg);
                    value_drop((BloomValue *)&res);
                    value_drop(&map_a);
                    value_drop(&map_b);
                    ABORT_SITE("OP_MAP_MERGE");
                    error_rethrow();
                }

                /* a keys first. */
                for (int oi = 0; oi < map_a.map.order_len; oi++) {
                    int slot = map_a.map.order[oi];
                    map_set((BloomValue *)&res, map_a.map.keys[slot], map_a.map.vals[slot]);
                }

                /* b keys next; conflicts are deleted+reinserted to move order. */
                for (int oi = 0; oi < map_b.map.order_len; oi++) {
                    int slot = map_b.map.order[oi];
                    const char *key = map_b.map.keys[slot];
                    if (map_has((BloomValue *)&res, key)) {
                        map_del((BloomValue *)&res, key);
                    }
                    map_set((BloomValue *)&res, key, map_b.map.vals[slot]);
                }
                error_guard_pop(&mg);

                value_drop(&map_a);
                value_drop(&map_b);
                PUSH(res);
                DISPATCH();
            }

            op_OP_MAP_KEYS: {
                int ln = CURR_LINE();
                BloomValue map = POP();
                if (map.type != VAL_MAP) { value_drop(&map); error_runtime(vm, ln, CURR_COL(), "map.keys() requires a map"); }
                /* bx_list_alloc() and val_str() can raise an uncatchable
                   memory-limit longjmp: release the partial list and map. */
                int n = map.map.len;
                BloomValue *volatile items = NULL;
                ErrorGuard kg;
                error_guard_push(&kg);
                if (setjmp(kg.jmp) != 0) {
                    error_guard_pop(&kg);
                    if (items) {
                        BloomValue partial;
                        partial.type = VAL_LIST;
                        partial.list.items = (BloomValue *)items;
                        partial.list.len = n;
                        value_drop(&partial);
                    }
                    value_drop(&map);
                    ABORT_SITE("OP_MAP_KEYS");
                    error_rethrow();
                }
                items = bx_list_alloc(n);
                for (int oi = 0; oi < map.map.order_len; oi++) {
                    int slot = map.map.order[oi];
                    ((BloomValue *)items)[oi] = val_str(map.map.keys[slot]);
                }
                value_drop(&map);
                error_guard_pop(&kg);
                BloomValue list;
                list.type = VAL_LIST;
                list.list.items = (BloomValue *)items;
                list.list.len = n;
                PUSH(list);
                DISPATCH();
            }
            op_OP_MAP_VALS: {
                int ln = CURR_LINE();
                BloomValue map = POP();
                if (map.type != VAL_MAP) { value_drop(&map); error_runtime(vm, ln, CURR_COL(), "map.vals() requires a map"); }
                /* bx_list_alloc() (and a later value_clone() for heap
                   values) can raise an uncatchable memory-limit longjmp:
                   release the partial list and map. */
                int n = map.map.len;
                BloomValue *volatile items = NULL;
                ErrorGuard vg;
                error_guard_push(&vg);
                if (setjmp(vg.jmp) != 0) {
                    error_guard_pop(&vg);
                    if (items) {
                        BloomValue partial;
                        partial.type = VAL_LIST;
                        partial.list.items = (BloomValue *)items;
                        partial.list.len = n;
                        value_drop(&partial);
                    }
                    value_drop(&map);
                    ABORT_SITE("OP_MAP_VALS");
                    error_rethrow();
                }
                items = bx_list_alloc(n);
                for (int oi = 0; oi < map.map.order_len; oi++) {
                    int slot = map.map.order[oi];
                    ((BloomValue *)items)[oi] = value_clone(map.map.vals[slot]);
                }
                value_drop(&map);
                error_guard_pop(&vg);
                BloomValue list;
                list.type = VAL_LIST;
                list.list.items = (BloomValue *)items;
                list.list.len = n;
                PUSH(list);
                DISPATCH();
            }
            op_OP_MAP_LEN: {
                int ln = CURR_LINE();
                BloomValue map = POP();
                if (map.type != VAL_MAP) { value_drop(&map); error_runtime(vm, ln, CURR_COL(), "map.len() requires a map"); }
                PUSH(val_int(map.map.len));
                value_drop(&map);
                DISPATCH();
            }

            /* ── Function call ── */
            op_OP_CALL: {
                int ln   = CURR_LINE();
                int argc = READ_BYTE();
                if (g_bx_limit_flag &&
                    __atomic_load_n(g_bx_limit_flag, __ATOMIC_ACQUIRE))
                    bx_limit_exceeded(vm, ln, CURR_COL());

                /* Stack: [... fn | arg0 | arg1 | ... | argN-1]  (argN-1 on top) */
                BloomValue *fn_slot = vm->stack_top - argc - 1;
                if (fn_slot->type != VAL_FUNC)
                    error_runtime(vm, ln, CURR_COL(), "call target is not a function");

                BloomValue fn = *fn_slot;  /* copy (not drop — we need param_names) */

                /* Host C function registered by an embedding host (embed.c).
                   It has no declared arity, so it runs before the arity check
                   and before the bytecode/foreign paths below.  Errors come
                   back as a message and are raised as normal runtime errors,
                   catchable by the script like any other. */
                if (bx_hostfn_is(&fn)) {
                    BloomValue hresult;
                    const char *herr = bx_hostfn_call(fn.func.meta.foreign, argc,
                                                      fn_slot + 1, &hresult);
                    /* D2: a host function can block for a long time; if the
                       budget ran out while it ran, report the limit now. */
                    if (herr) {
                        limit_check(vm, ln, CURR_COL());
                        error_runtime(vm, ln, CURR_COL(), "%s", herr);
                    }
                    for (int ai = 0; ai < argc; ai++)
                        value_drop(fn_slot + 1 + ai);
                    value_drop(fn_slot);
                    vm->stack_top = fn_slot;
                    PUSH(hresult);
                    limit_check(vm, ln, CURR_COL());
                    DISPATCH();
                }

                if (argc < fn.func.min_args || argc > fn.func.pcount)
                    error_runtime(vm, ln, CURR_COL(), "wrong number of arguments");

                /* Foreign C function: type-check + marshall at the boundary.
                   Copy-in/copy-out only; see ffi.c. */
                if (ffi_is_foreign(&fn)) {
                    BloomValue fresult;
                    int fcol = CURR_COL();
                    if (!ffi_try_fast_call(vm, ffi_foreign_ptr(&fn), fn_slot + 1,
                                           argc, ln, fcol, &fresult))
                        ffi_invoke(vm, vm->env, &fn, fn_slot + 1, argc, ln, fcol,
                                   &fresult);
                    for (int ai = 0; ai < argc; ai++)
                        value_drop(fn_slot + 1 + ai);
                    value_drop(fn_slot);
                    vm->stack_top = fn_slot;
                    PUSH(fresult);
                    /* D2: an FFI call can block; report a budget overrun
                       that happened during it as soon as it returns. */
                    limit_check(vm, ln, CURR_COL());
                    DISPATCH();
                }

                /* Gate 3a: an &variable marker is only meaningful to a foreign
                   call (out parameter). */
                for (int ai = 0; ai < argc; ai++) {
                    if (fn_slot[1 + ai].type == VAL_REF)
                        error_runtime(vm, ln, CURR_COL(),
                            "'&variable' is only allowed in a call to a foreign function");
                }

                if (!fn.func.chunk)
                    error_runtime(vm, ln, CURR_COL(), "function has no bytecode (tree-walker only?)");

                /* ── Item 9c (M1): leaf function-body JIT hook ──
                   Runs after the VM's own target/arity/chunk checks (so those
                   errors stay byte-identical) and before any call frame or
                   env is pushed.  The hook is read-only until every guard has
                   passed: a decline leaves the stack untouched and the
                   ordinary OP_CALL below runs.  Profiling skips native
                   execution (the VM runs and profiles as before; a probe
                   records declines) and FASTPATH=0 compiles the hook out.  Only exact arity calls can be native
                   (defaults are evaluated by the VM prologue), and the
                   callee's closed body reads no env, so closure_env needs no
                   check.  On JIT_RUN_ERROR the native code recorded the
                   failing node's line/column; error_runtime raises it before
                   a frame exists, so try/catch sees the same message. */
                if (profiling) {
#if BLOOMX_JIT_FASTPATH
                    /* --profile: the VM runs the call so opcode counts stay
                       exact; the probe only records what a native call would
                       have declined (item 9c, M1). */
                    if (g_bx_jit_fastpath && argc == fn.func.pcount &&
                        argc <= JIT_MAX_PARAMS) {
                        Chunk *cc = fn.func.chunk;
                        JitFuncRunner *fr = (JitFuncRunner *)cc->func_runner;
                        if (!fr) {
                            fr = jit_func_runner_new(cc);
                            if (fr) cc->func_runner = fr;
                        }
                        if (fr)
                            jit_func_runner_probe(fr, fn.func.closure_env,
                                                  vm->env, fn_slot + 1, argc);
                    }
#endif
                } else {
#if BLOOMX_JIT_FASTPATH
                    /* SJIT Stage 6a: a compile-time `func_jit_declined`
                       chunk is a body JIT's function runner can never take
                       (shape declined or fast path off), so the JIT probe
                       is skipped entirely: an owned SJIT site handles the
                       call below, otherwise the VM does.  Chunks JIT can
                       take keep JIT first. */
                    int sjit_skip_jit = 0;
                    {
                        Chunk *occ = fn.func.chunk;
                        int osi = occ->sjit_func_site;
                        if (osi >= 0 && osi < occ->sjit_site_count &&
                            occ->sjit_sites && occ->sjit_sites[osi] &&
                            sjit_site_owned(occ->sjit_sites[osi]))
                            sjit_skip_jit = 1;
                        if (sjit_enabled() && occ->func_jit_declined)
                            sjit_skip_jit = 1;
                    }
                    if (!sjit_skip_jit && g_bx_jit_fastpath &&
                        argc == fn.func.pcount && argc <= JIT_MAX_PARAMS) {
                        Chunk *cc = fn.func.chunk;
                        JitFuncRunner *fr = (JitFuncRunner *)cc->func_runner;
                        if (!fr) {
                            fr = jit_func_runner_new(cc);
                            if (fr) cc->func_runner = fr;
                        }
                        if (fr) {
                            BloomValue jout;
                            int jrc = jit_func_runner_eval(fr,
                                                           vm->frame_count,
                                                           fn.func.closure_env,
                                                           vm->env,
                                                           fn_slot + 1,
                                                           argc, &jout);
                            if (jrc == JIT_RUN_OK) {
                                /* Native call: no callee env frame is pushed,
                                   so the argument slots on the stack are not
                                   moved or freed by frame unwind.  Drop them
                                   here (a temporary list/map argument would
                                   otherwise leak on every call). */
                                for (int ai = 0; ai < argc; ai++)
                                    value_drop(fn_slot + 1 + ai);
                                value_drop(fn_slot);
                                vm->stack_top = fn_slot;
                                PUSH(jout);
                                DISPATCH();
                            }
                            if (jrc == JIT_RUN_LIMIT)
                                bx_limit_exceeded(vm, ln, CURR_COL());
                            if (jrc == JIT_RUN_ERROR) {
                                int jl = jit_func_runner_error_line(fr);
                                int jc = jit_func_runner_error_col(fr);
                                error_runtime(vm, jl > 0 ? jl : ln,
                                              jc > 0 ? jc : CURR_COL(), "%s",
                                              jit_func_runner_error(fr));
                            }
                        }
                    }
                    /* SJIT Stage 1 function hook: JIT has first refusal; a
                       function chunk with an SJIT site is offered to SJIT.
                       SJIT checks its entry guard (one tag check per arg)
                       before running native code.  0 = fall back to the
                       ordinary VM call below (stack untouched). */
                    if (argc == fn.func.pcount && !g_bx_limit_flag) {
                        Chunk *cc = fn.func.chunk;
                        int sidx = cc->sjit_func_site;
                        if (sidx >= 0 && sidx < cc->sjit_site_count &&
                            cc->sjit_sites && cc->sjit_sites[sidx]) {
                            SjitExec sx;
                            /* Stage 5a: the env the callee's body resolves
                               free names in — its closure_env, else the
                               caller's current env (the same parent env the
                               VM frame below would use).  SJIT validates
                               inlined-callee requirements against it. */
                            Env *sjit_lookup_env = fn.func.closure_env
                                                 ? fn.func.closure_env : vm->env;
                            int src = sjit_func_call(cc->sjit_sites[sidx],
                                                     fn_slot + 1, argc,
                                                     sjit_lookup_env, &sx);
                            if (src == 1) {
                                for (int ai = 0; ai < argc; ai++)
                                    value_drop(fn_slot + 1 + ai);
                                value_drop(fn_slot);
                                vm->stack_top = fn_slot;
                                PUSH(sx.ret);
                                DISPATCH();
                            }
                            if (src == -1) {
                                error_runtime(vm,
                                              sx.err_line > 0 ? sx.err_line : ln,
                                              sx.err_col > 0 ? sx.err_col : CURR_COL(),
                                              "%s", sx.err);
                            }
                        }
                    }
#endif
                }

                /* Save current ip into current frame */
                frame->ip = ip;

                /* Lexical scope: callee parent is its captured env (or caller env) */
                Env *parent_env = fn.func.closure_env ? fn.func.closure_env : vm->env;

                /* Push new call frame */
                if (vm->frame_count >= FRAMES_MAX)
                    error_runtime(vm, ln, CURR_COL(), "call stack overflow");
                CallFrame *new_frame = &vm->frames[vm->frame_count++];
                new_frame->chunk      = fn.func.chunk;
                new_frame->ip         = fn.func.chunk->code;
                new_frame->return_env = vm->env;
                new_frame->env_parent = parent_env;
                new_frame->try_base   = vm->try_depth;
                new_frame->owns_chunk = 1;
                chunk_retain(new_frame->chunk);

                if (profiling) {
                    int pfi = vm->frame_count - 1;
                    vm->prof_frame_start[pfi] = prof_now_ns();
                    vm->prof_frame_child[pfi] = 0;
                    vm->prof_frame_slot[pfi]  = prof_slot_for(new_frame->chunk, fn.func.name);
                }

                vm->env = env_new(parent_env);

                /* Bind parameters */
                for (int i = 0; i < argc; i++) {
                    BloomValue *arg = fn_slot + 1 + i;
                    env_set_local_move(vm->env, fn.func.param_names[i], arg);
                }

                /* Remove fn + args from stack (fn_slot itself becomes unused) */
                value_drop(fn_slot); /* drop fn value */
                vm->stack_top = fn_slot;

                /* Switch execution to new frame */
                frame = new_frame;
                ip    = new_frame->ip;
                DISPATCH();
            }

            op_OP_RETURN: {
                if (profiling) prof_frame_done(vm, vm->frame_count - 1);
                BloomValue ret = POP();

                /* Unwind try/catch handlers opened in this call (a `<~`
                   inside a try block skips the OP_POP_TRY; leaving the
                   handler registered lets a later error longjmp into this
                   dead frame).  Handlers of the caller are below try_base. */
                while (vm->try_depth > frame->try_base) {
                    vm->try_depth--;
                    error_guard_pop(&vm->try_guards[vm->try_depth]);
                }
                g_bx_try_depth = vm->try_depth - 1;

                /* Release this call's scopes (closures may keep them alive). */
                Env *boundary = frame->env_parent;
                while (vm->env != boundary && vm->env) {
                    Env *p = vm->env->parent;
                    env_release(vm->env);
                    vm->env = p;
                }
                vm->env = frame->return_env;

                if (frame->owns_chunk) {
                    chunk_release(frame->chunk);
                    frame->owns_chunk = 0;
                    frame->chunk = NULL;
                }
                vm->frame_count--;
                frame = &vm->frames[vm->frame_count - 1];
                ip    = frame->ip;

                /* Clean up any leftover stack values from the function scope */
                PUSH(ret);
                DISPATCH();
            }

            op_OP_RETURN_NONE: {
                if (profiling) prof_frame_done(vm, vm->frame_count - 1);
                /* Unwind this call's try handlers (see OP_RETURN). */
                while (vm->try_depth > frame->try_base) {
                    vm->try_depth--;
                    error_guard_pop(&vm->try_guards[vm->try_depth]);
                }
                g_bx_try_depth = vm->try_depth - 1;
                /* Release this call's scopes (closures may keep them alive). */
                Env *boundary = frame->env_parent;
                while (vm->env != boundary && vm->env) {
                    Env *p = vm->env->parent;
                    env_release(vm->env);
                    vm->env = p;
                }
                vm->env = frame->return_env;

                if (frame->owns_chunk) {
                    chunk_release(frame->chunk);
                    frame->owns_chunk = 0;
                    frame->chunk = NULL;
                }
                vm->frame_count--;
                frame = &vm->frames[vm->frame_count - 1];
                ip    = frame->ip;

                PUSH(val_none());
                DISPATCH();
            }

            /* ── sys builtins (Stage 12) ── */
            op_OP_SYS_MEM_FREE: {
                /* Returns free RAM in MB as int using sysinfo() */
                long mem_free_mb = 0;
                #ifdef __linux__
                struct sysinfo si;
                if (sysinfo(&si) == 0) {
                    mem_free_mb = (long)(si.freeram / 1024 / 1024);
                }
                #endif
                PUSH(val_int(mem_free_mb));
                DISPATCH();
            }
            op_OP_SYS_SLEEP: {
                /* Sleep for ms milliseconds using nanosleep() */
                int ln = CURR_LINE();
                BloomValue ms_val = POP();
                if (ms_val.type != VAL_INT) {
                    value_drop(&ms_val);
                    error_runtime(vm, ln, CURR_COL(), "sys.sleep() requires an integer (milliseconds)");
                }
                #ifdef __linux__
                if (ms_val.i > 0) {
                    /* D2: clamp the sleep to what is left of the instance's
                       time budget (a 5 s sleep under a 150 ms budget ends at
                       ~150 ms and the check below raises E901), and loop on
                       EINTR so a signal cannot cut the sleep short. */
                    uint64_t want_ms = (uint64_t)ms_val.i;
                    uint64_t rem = bx_limit_remaining_ns();
                    if (rem != BX_LIMIT_NO_DEADLINE) {
                        uint64_t rem_ms = rem == 0 ? 0 : (rem + 999999ULL) / 1000000ULL;
                        if (rem_ms < want_ms) want_ms = rem_ms;
                    }
                    if (want_ms > 1000000000000ULL) want_ms = 1000000000000ULL;
                    uint64_t end = bx_limit_mono_ns() + want_ms * 1000000ULL;
                    for (;;) {
                        uint64_t now = bx_limit_mono_ns();
                        if (now >= end) break;
                        uint64_t left = end - now;
                        struct timespec ts;
                        ts.tv_sec = (time_t)(left / 1000000000ULL);
                        ts.tv_nsec = (long)(left % 1000000000ULL);
                        if (nanosleep(&ts, NULL) == 0) break;
                    }
                }
                #endif
                value_drop(&ms_val);
                limit_check(vm, ln, CURR_COL());
                PUSH(val_none());
                DISPATCH();
            }
            op_OP_SYS_CPU_COUNT: {
                /* Returns number of logical CPU cores */
                long cpu_count = 1;
                #ifdef __linux__
                cpu_count = sysconf(_SC_NPROCESSORS_ONLN);
                if (cpu_count < 1) cpu_count = 1;
                #endif
                PUSH(val_int(cpu_count));
                DISPATCH();
            }
            op_OP_SYS_TIME_MS: {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                long long ms = (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
                PUSH(val_int(ms));
                DISPATCH();
            }
            op_OP_SYS_ARGS: {
                /* Round 4, item E: val_str() can raise a memory-limit abort
                   while the partially built list is owned here. */
                volatile BloomValue args;
                args.type = VAL_LIST;
                args.list.items = bx_list_alloc(vm->script_argc);
                args.list.len = vm->script_argc;
                for (int i = 0; i < args.list.len; i++) args.list.items[i] = val_none();
                ErrorGuard ag;
                error_guard_push(&ag);
                if (setjmp(ag.jmp) != 0) {
                    error_guard_pop(&ag);
                    BloomValue a = args;
                    value_drop(&a);
                    ABORT_SITE("OP_SYS_ARGS");
                    error_rethrow();
                }
                for (int i = 0; i < args.list.len; i++) {
                    args.list.items[i] = val_str(vm->script_args[i]);
                }
                error_guard_pop(&ag);
                BloomValue a = args;
                PUSH(a);
                DISPATCH();
            }

            /* ── Module import (Stage 6) ── */
            op_OP_SELECTIVE_IMPORT: {
                int ln = CURR_LINE();
                cap_require(vm, BX_CAP_IMPORT, ln, CURR_COL(), "resonate/import");
                int path_idx = READ_BYTE();
                int name_count = READ_BYTE();
                BloomValue pv = value_clone(frame->chunk->consts[path_idx]);
                if (pv.type != VAL_STR) {
                    value_drop(&pv);
                    error_runtime(vm, ln, CURR_COL(), "selective import path must be string");
                }
                char *volatile path_copy = bx_strdup(pv.s);
                value_drop(&pv);

                ErrorGuard import_guard;
                error_guard_push(&import_guard);
                if (setjmp(import_guard.jmp) != 0) {
                    bx_free((void *)path_copy);
                    error_guard_pop(&import_guard);
                    ABORT_SITE("OP_SELECTIVE_IMPORT");
                    error_rethrow();
                }

                Env *menv = module_get_or_load((const char *)path_copy, ln, vm);
                for (int i = 0; i < name_count; i++) {
                    int nidx = READ_BYTE();
                    BloomValue nv = value_clone(frame->chunk->consts[nidx]);
                    if (nv.type != VAL_STR) {
                        value_drop(&nv);
                        error_runtime(vm, ln, CURR_COL(), "selective resonate: symbol name must be string");
                    }
                    BloomValue *sym = env_get_ptr_local_only(menv, nv.s);
                    if (!sym) {
                        char err_msg[512];
                        snprintf(err_msg, sizeof(err_msg),
                                 "selective resonate: '%s' not found in '%s'",
                                 nv.s, (const char *)path_copy);
                        value_drop(&nv);
                        error_runtime(vm, ln, CURR_COL(), "%s", err_msg);
                    }
                    /* Functions keep their module environment via closure capture;
                       values are copied into the importing scope. */
                    env_set_local(vm->env, nv.s, *sym);
                    value_drop(&nv);
                }
                bx_free((void *)path_copy);
                path_copy = NULL;
                error_guard_pop(&import_guard);
                DISPATCH();
            }
            op_OP_IMPORT: {
                int ln   = CURR_LINE();
                cap_require(vm, BX_CAP_IMPORT, ln, CURR_COL(), "resonate/import");
                int cidx = READ_BYTE();
                BloomValue pv = value_clone(frame->chunk->consts[cidx]);
                if (pv.type != VAL_STR) {
                    value_drop(&pv);
                    error_runtime(vm, ln, CURR_COL(), "import requires a string path");
                }
                char *volatile path_copy = bx_strdup(pv.s);
                value_drop(&pv);

                /* Read namespace from stack (pushed by compiler) */
                BloomValue ns_val = POP();
                int has_namespace = (ns_val.type == VAL_STR && ns_val.s && ns_val.s[0]);
                char *volatile ns_copy = has_namespace ? bx_strdup(ns_val.s) : NULL;
                value_drop(&ns_val);

                ErrorGuard import_guard;
                error_guard_push(&import_guard);
                if (setjmp(import_guard.jmp) != 0) {
                    bx_free((void *)path_copy);
                    bx_free((void *)ns_copy);
                    error_guard_pop(&import_guard);
                    ABORT_SITE("OP_IMPORT");
                    error_rethrow();
                }

                Env *menv = module_get_or_load((const char *)path_copy, ln, vm);
                if (ns_copy) {
                    BloomValue ns_map = val_map_from_env(menv);
                    env_define_move(vm->env, (const char *)ns_copy, &ns_map);
                    value_drop(&ns_map);
                    bx_free((void *)ns_copy);
                    ns_copy = NULL;
                } else {
                    env_merge(menv, vm->env, vm, ln, CURR_COL());
                }
                bx_free((void *)path_copy);
                path_copy = NULL;
                error_guard_pop(&import_guard);
                DISPATCH();
            }

            op_OP_JIT_TRY: {
                int ridx = READ_BYTE();
                uint16_t fallback = READ_U16();
                JitRunner *jr = (JitRunner *)frame->chunk->runners[ridx];
                BloomValue jout = val_none();
                int jrc = jit_runner_eval(jr, vm->env, &jout);
                if (jrc == JIT_RUN_OK) {
                    PUSH(jout);
                    ip += fallback;       /* skip the fallback bytecode */
                    DISPATCH();
                }
                if (jrc == JIT_RUN_ERROR) {
                    int jl = jit_runner_error_line(jr);
                    int jc = jit_runner_error_col(jr);
                    error_runtime(vm, jl > 0 ? jl : CURR_LINE(),
                                  jc > 0 ? jc : CURR_COL(), "%s", jit_runner_error(jr));
                }
                /* Not handled by the JIT: ip already points at the fallback. */
                DISPATCH();
            }

            op_OP_JIT_LOOP: {
                int ridx = READ_BYTE();
                uint16_t fallback = READ_U16();
                JitLoopRunner *lr =
                    (JitLoopRunner *)frame->chunk->loop_runners[ridx];
                int jrc = jit_loop_runner_eval(lr, vm->env, vm->frame_count);
                if (jrc == JIT_RUN_OK) {
                    ip += fallback;       /* skip the ordinary loop bytecode */
                    DISPATCH();
                }
                if (jrc == JIT_RUN_LIMIT)
                    bx_limit_exceeded(vm, CURR_LINE(), CURR_COL());
                if (jrc == JIT_RUN_ERROR) {
                    int jl = jit_loop_runner_error_line(lr);
                    int jc = jit_loop_runner_error_col(lr);
                    error_runtime(vm, jl > 0 ? jl : CURR_LINE(),
                                  jc > 0 ? jc : CURR_COL(), "%s",
                                  jit_loop_runner_error(lr));
                }
                /* Not handled / deopt: native code mutated nothing; ip
                   already points at the ordinary loop bytecode. */
                DISPATCH();
            }

            op_OP_SJIT: {
                uint8_t sidx = READ_BYTE();
                uint16_t fallback = READ_U16();
                if (sidx == 0xFF) {
                    /* Legacy Stage 0 loop/block marker: always declines. */
                    if (!g_bx_limit_flag && sjit_enter(SJIT_SITE_LOOP, CURR_LINE(), CURR_COL()))
                        ip += fallback;
                }
                /* Stage 1: no loop sites; ip points at the ordinary bytecode. */
                DISPATCH();
            }

            op_OP_SJIT_FUNC: {
                uint8_t sidx = READ_BYTE();
                uint16_t fallback = READ_U16();
                if (sidx == 0xFF) {
                    if (!g_bx_limit_flag && sjit_enter(SJIT_SITE_FUNC, CURR_LINE(), CURR_COL()))
                        ip += fallback;
                    DISPATCH();
                }
                /* Stage 1: the function call site is served from the OP_CALL
                   hook; this in-body marker only labels the site for --debug.
                   Reaching it means the VM is running the fallback body. */
                DISPATCH();
            }

            op_OP_SJIT_BLOCK: {
                uint8_t sidx = READ_BYTE();
                uint16_t fallback = READ_U16();
                Chunk *sc = frame->chunk;
                void *site = (sc->sjit_sites && sidx < sc->sjit_site_count)
                                 ? sc->sjit_sites[sidx] : NULL;
                SjitExec sx;
                int src = sjit_block_call(site, vm->env, &sx);
                if (src == 1) {
                    ip += fallback;       /* whole if-block ran natively */
                    DISPATCH();
                }
                if (src == -1) {
                    error_runtime(vm,
                                  sx.err_line > 0 ? sx.err_line : CURR_LINE(),
                                  sx.err_col > 0 ? sx.err_col : CURR_COL(),
                                  "%s", sx.err);
                }
                /* Decline / deopt: nothing ran; ip already points at the
                   ordinary if bytecode, which runs the block from start. */
                DISPATCH();
            }

            op_OP_SJIT_LOOP: {
                uint8_t sidx = READ_BYTE();
                uint16_t fallback = READ_U16();
                Chunk *sc = frame->chunk;
                void *site = (sc->sjit_sites && sidx < sc->sjit_site_count)
                                 ? sc->sjit_sites[sidx] : NULL;
                SjitExec sx;
                int src = sjit_loop_call(site, vm->env, &sx);
                if (src == 1) {
                    ip += fallback;       /* whole loop ran natively */
                    DISPATCH();
                }
                if (src == -1) {
                    error_runtime(vm,
                                  sx.err_line > 0 ? sx.err_line : CURR_LINE(),
                                  sx.err_col > 0 ? sx.err_col : CURR_COL(),
                                  "%s", sx.err);
                }
                /* Decline / deopt: nothing ran; ip already points at the
                   ordinary loop bytecode, which runs the loop from start. */
                DISPATCH();
            }

            op_OP_FOREIGN_FUNC: {
                int ln = CURR_LINE();
                int col = CURR_COL();
                int lib_idx = READ_BYTE();
                int fn_idx  = READ_BYTE();
                int sig_idx = READ_BYTE();
                BloomValue lv = frame->chunk->consts[lib_idx];
                BloomValue nv = frame->chunk->consts[fn_idx];
                BloomValue sv = frame->chunk->consts[sig_idx];
                if (lv.type != VAL_STR || nv.type != VAL_STR || sv.type != VAL_STR)
                    error_runtime(vm, ln, col, "foreign declaration: malformed metadata");
                BloomValue fv;
                ffi_bind(vm, lv.s, nv.s, sv.s, ln, col, &fv);
                PUSH(fv);
                DISPATCH();
            }
            op_OP_FFI_ERRNO: {
                PUSH(val_int((long long)ffi_read_errno()));
                DISPATCH();
            }
            op_OP_DEFINE_SLOT: {
                int ord = READ_BYTE();
                int idx = READ_BYTE();
                BloomValue v = POP();
                const char *dname = frame->chunk->names[idx];
                if (v.type == VAL_FUNC && v.func.closure_env == vm->env && !v.func.closure_weak) {
                    v.func.closure_weak = 1;
                    env_release(vm->env);
                }
                /* Round 4, item E: both calls resolve ownership of v before
                   a memory-limit abort can escape (see OP_DEFINE). */
                ErrorGuard dg;
                error_guard_push(&dg);
                if (setjmp(dg.jmp) != 0) {
                    error_guard_pop(&dg);
                    ABORT_SITE("OP_DEFINE_SLOT");
                    error_rethrow();
                }
                if (!env_define_slot_move(vm->env, ord, dname,
                                          frame->chunk->name_hashes[idx], &v))
                    env_set_local_move(vm->env, dname, &v);
                error_guard_pop(&dg);
                DISPATCH();
            }
            op_OP_HALT:
                goto done;

done:;
    for (int ti = 0; ti < vm->try_depth && ti < 16; ti++)
        error_guard_pop(&vm->try_guards[ti]);
    error_guard_pop(&run_guard);
    /* Release any function-frame chunk references left by an early exit. */
    for (int fi = vm->frame_count - 1; fi >= 0; fi--) {
        if (vm->frames[fi].owns_chunk) {
            chunk_release(vm->frames[fi].chunk);
            vm->frames[fi].owns_chunk = 0;
        }
    }
    /* Collect last value on stack (if any) */
    BloomValue result = val_none();
    if (vm->stack_top > vm->stack) {
        result = POP();
    }

    /* Drop remaining stack values */
    while (vm->stack_top > vm->stack) {
        BloomValue v = POP();
        value_drop(&v);
    }

    g_bx_try_jmps = (jmp_buf *)prev_try_jmps;
    g_bx_try_depth = prev_try_depth;
    if (did_suppress) g_bx_error_print_suppress--;
    while (vm->env && vm->env != (Env *)initial_env) {
        Env *p = vm->env->parent;
        env_release(vm->env);
        vm->env = p;
    }
    if (created_env) env_force_free((Env *)initial_env);
    g_bx_current_env = (Env *)prev_current_env;
    for (int pi = 0; pi < vm->scope_pool_count; pi++)
        env_release(vm->scope_pool[pi]);
    if (profiling) g_prof_total_ns += prof_now_ns() - prof_t0;
    vm_pool_put(vm);
    return result;

#undef READ_BYTE
#undef READ_U16
#undef CURR_LINE
}

/* ── Convenience: compile + run a source string ──────────────────────────── */

BloomValue vm_exec_source(const char *source, Env *env) {
    Lexer   *volatile l = NULL;
    Parser  *volatile p = NULL;
    ASTNode *volatile ast = NULL;
    int      volatile parsed = 0;
    Chunk chunk;
    chunk_init(&chunk);

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        if (parsed) {
            if (ast) ast_free((ASTNode *)ast);
            if (p) parser_free((Parser *)p);
        } else {
            if (p) parser_free((Parser *)p);
        }
        if (l) lexer_free((Lexer *)l);
        chunk_free(&chunk);
        error_guard_pop(&guard);
        error_rethrow();
    }

    l   = lexer_new(source);
    p   = parser_new((Lexer *)l);
    ast = parser_parse((Parser *)p);
    parsed = 1;

    if (p->had_error) {
        /* Parse errors set had_error *and* normally longjmp via error_parser
           (handled by the guard above). If the parser returned normally with
           had_error set, propagate the error to the caller's handler / try
           block rather than silently returning none. */
        ast_free((ASTNode *)ast);
        parser_free((Parser *)p);
        lexer_free((Lexer *)l);
        chunk_free(&chunk);
        error_guard_pop(&guard);
        error_runtime(NULL, 0, 0, "syntax error in evaluated source");
    }

    compile_ast_seeded((ASTNode *)ast, &chunk, env);

    /* AST no longer needed after compile */
    ast_free((ASTNode *)ast); ast = NULL;
    parser_free((Parser *)p); p = NULL;
    lexer_free((Lexer *)l);   l = NULL;

    BloomValue result = vm_run(&chunk, env, NULL, 0);
    chunk_free(&chunk);
    error_guard_pop(&guard);
    return result;
}

/* ── Disassembler (--debug) ───────────────────────────────────────────────── */

/* Operand layout of each opcode (the bytes that follow the opcode byte). */
enum {
    DIS_NONE = 0,
    DIS_CONST8,      /* u8: constant pool index                        */
    DIS_CONST16,     /* u16: constant pool index (wide overflow form)  */
    DIS_NAME8,       /* u8: name pool index                            */
    DIS_U8,          /* u8: plain integer (argc, item count)           */
    DIS_JMP16,       /* u16: forward offset (signed; target = next+off)*/
    DIS_LOOP16,      /* u16: backward offset            (next - off)    */
    DIS_TRY16,       /* u16: catch offset               (next + off)    */
    DIS_SJIT,        /* u8 site index + u16 fallback offset            */
    DIS_SELECTIVE,   /* u8 path const, u8 count, count * u8 const idx  */
    DIS_PUSH_INTO,   /* u8 count, u8 name index                        */
    DIS_GEN_CHECK,   /* u8 var name index, u8 snapshot name index      */
    DIS_NAME8_U8,    /* u8 name pool index, u8 plain integer           */
    DIS_RUNNER_JMP16, /* u8 runner index, u16 fallback offset           */
    DIS_SLOT3,       /* u8 depth, u8 ordinal, u8 name index            */
    DIS_ORD_NAME,    /* u8 creation ordinal, u8 name index             */
    DIS_FOREIGN      /* u8 lib const, u8 name const, u8 sig const      */
};

typedef struct {
    const char *name;
    uint8_t     fmt;
} DisOpInfo;

static const DisOpInfo k_dis_ops[OP__COUNT] = {
    [OP_CONST]                { "CONST", DIS_CONST8 },
    [OP_CONST16]              { "CONST16", DIS_CONST16 },
    [OP_CLOSURE]              { "CLOSURE", DIS_CONST8 },
    [OP_CLOSURE16]            { "CLOSURE16", DIS_CONST16 },
    [OP_TRUE]                 { "TRUE", DIS_NONE },
    [OP_FALSE]                { "FALSE", DIS_NONE },
    [OP_NONE]                 { "NONE", DIS_NONE },
    [OP_POP]                  { "POP", DIS_NONE },
    [OP_DUP]                  { "DUP", DIS_NONE },
    [OP_DUP2]                 { "DUP2", DIS_NONE },
    [OP_TO_BOOL]              { "TO_BOOL", DIS_NONE },
    [OP_DEFINE]               { "DEFINE", DIS_NAME8 },
    [OP_SET]                  { "SET", DIS_NAME8 },
    [OP_GET]                  { "GET", DIS_NAME8 },
    [OP_IS_SET_LOCAL]         { "IS_SET_LOCAL", DIS_NAME8 },
    [OP_GET_SLOT]             { "GET_SLOT", DIS_SLOT3 },
    [OP_SET_SLOT]             { "SET_SLOT", DIS_SLOT3 },
    [OP_APPEND]               { "APPEND", DIS_NAME8 },
    [OP_APPEND_SLOT]          { "APPEND_SLOT", DIS_SLOT3 },
    [OP_ADD]                  { "ADD", DIS_NONE },
    [OP_SUB]                  { "SUB", DIS_NONE },
    [OP_MUL]                  { "MUL", DIS_NONE },
    [OP_DIV]                  { "DIV", DIS_NONE },
    [OP_MOD]                  { "MOD", DIS_NONE },
    [OP_EQ]                   { "EQ", DIS_NONE },
    [OP_NEQ]                  { "NEQ", DIS_NONE },
    [OP_LT]                   { "LT", DIS_NONE },
    [OP_GT]                   { "GT", DIS_NONE },
    [OP_LTE]                  { "LTE", DIS_NONE },
    [OP_GTE]                  { "GTE", DIS_NONE },
    [OP_CASE_EQ]              { "CASE_EQ", DIS_NONE },
    [OP_NOT]                  { "NOT", DIS_NONE },
    [OP_NEG]                  { "NEG", DIS_NONE },
    [OP_CAT]                  { "CAT", DIS_NONE },
    [OP_JMP]                  { "JMP", DIS_JMP16 },
    [OP_LOOP]                 { "LOOP", DIS_LOOP16 },
    [OP_JMP_FALSE]            { "JMP_FALSE", DIS_JMP16 },
    [OP_JMP_TRUE]             { "JMP_TRUE", DIS_JMP16 },
    [OP_CALL]                 { "CALL", DIS_U8 },
    [OP_RETURN]               { "RETURN", DIS_NONE },
    [OP_RETURN_NONE]          { "RETURN_NONE", DIS_NONE },
    [OP_PRINT]                { "PRINT", DIS_NONE },
    [OP_PRINT_INLINE]         { "PRINT_INLINE", DIS_NONE },
    [OP_READ]                 { "READ", DIS_NONE },
    [OP_EXIT]                 { "EXIT", DIS_NONE },
    [OP_MAKE_LIST]            { "MAKE_LIST", DIS_U8 },
    [OP_MAKE_MAP]             { "MAKE_MAP", DIS_U8 },
    [OP_GET_INDEX]            { "GET_INDEX", DIS_NONE },
    [OP_GET_INDEX_VAR]        { "GET_INDEX_VAR", DIS_NAME8 },
    [OP_INDEX_ASSIGN]         { "INDEX_ASSIGN", DIS_NAME8 },
    [OP_INDEX_ASSIGN_PATH]       { "INDEX_ASSIGN_PATH", DIS_NAME8_U8 },
    [OP_INDEX_ASSIGN_PATH_STACK] { "INDEX_ASSIGN_ST", DIS_U8 },
    [OP_JIT_TRY]              { "JIT_TRY", DIS_RUNNER_JMP16 },
    [OP_JIT_LOOP]             { "JIT_LOOP", DIS_RUNNER_JMP16 },
    [OP_SJIT]                 { "SJIT", DIS_SJIT },
    [OP_SJIT_FUNC]            { "SJIT_FUNC", DIS_SJIT },
    [OP_SJIT_LOOP]            { "SJIT_LOOP", DIS_SJIT },
    [OP_SJIT_BLOCK]           { "SJIT_BLOCK", DIS_SJIT },
    [OP_PUSH_LIST]            { "PUSH_LIST", DIS_NAME8 },
    [OP_LIST_POP]             { "LIST_POP", DIS_NAME8 },
    [OP_LIST_FIRST]           { "LIST_FIRST", DIS_NONE },
    [OP_LIST_LAST]            { "LIST_LAST", DIS_NONE },
    [OP_LIST_SORT]            { "LIST_SORT", DIS_NAME8 },
    [OP_LIST_SLICE]           { "LIST_SLICE", DIS_NONE },
    [OP_LIST_MERGE]           { "LIST_MERGE", DIS_NONE },
    [OP_LIST_AT]              { "LIST_AT", DIS_NONE },
    [OP_LIST_TYPE]            { "LIST_TYPE", DIS_NONE },
    [OP_LIST_TYPED]           { "LIST_TYPED", DIS_NONE },
    [OP_MAP_GEN_SNAP]         { "MAP_GEN_SNAP", DIS_NONE },
    [OP_MAP_GEN_CHECK]        { "MAP_GEN_CHECK", DIS_NONE },
    [OP_MAP_GEN_SNAP_VAR]     { "MAP_GEN_SNAP_VAR", DIS_NAME8 },
    [OP_MAP_GEN_CHECK_VAR]    { "MAP_GEN_CHECK_VAR", DIS_GEN_CHECK },
    [OP_MAP_GET]              { "MAP_GET", DIS_NONE },
    [OP_MAP_HAS]              { "MAP_HAS", DIS_NONE },
    [OP_MAP_DEL]              { "MAP_DEL", DIS_NONE },
    [OP_MAP_DEL_VAR]          { "MAP_DEL_VAR", DIS_NAME8 },
    [OP_MAP_KEYS]             { "MAP_KEYS", DIS_NONE },
    [OP_MAP_VALS]             { "MAP_VALS", DIS_NONE },
    [OP_MAP_LEN]              { "MAP_LEN", DIS_NONE },
    [OP_MAP_MERGE]            { "MAP_MERGE", DIS_NONE },
    [OP_PUSH_SCOPE]           { "PUSH_SCOPE", DIS_NONE },
    [OP_POP_SCOPE]            { "POP_SCOPE", DIS_NONE },
    [OP_LEN]                  { "LEN", DIS_NONE },
    [OP_LEN_VAR]              { "LEN_VAR", DIS_NAME8 },
    [OP_STR_BYTES]            { "STR_BYTES", DIS_NONE },
    [OP_TYPE_OF_VAR]          { "TYPE_OF_VAR", DIS_NAME8 },
    [OP_STR_CONV]             { "STR_CONV", DIS_NONE },
    [OP_INT_CONV]             { "INT_CONV", DIS_NONE },
    [OP_FLOAT_CONV]           { "FLOAT_CONV", DIS_NONE },
    [OP_TYPE_OF]              { "TYPE_OF", DIS_NONE },
    [OP_IN]                   { "IN", DIS_NONE },
    [OP_PROBE]                { "PROBE", DIS_NAME8 },
    [OP_PROBE_SCOPE]          { "PROBE_SCOPE", DIS_NONE },
    [OP_STR_UPPER]            { "STR_UPPER", DIS_NONE },
    [OP_STR_LOWER]            { "STR_LOWER", DIS_NONE },
    [OP_STR_CHAR]             { "STR_CHAR", DIS_NONE },
    [OP_STR_SPLIT]            { "STR_SPLIT", DIS_NONE },
    [OP_STR_HAS]              { "STR_HAS", DIS_NONE },
    [OP_STR_TRIM]             { "STR_TRIM", DIS_NONE },
    [OP_STR_REPLACE]          { "STR_REPLACE", DIS_NONE },
    [OP_STR_STARTS_WITH]      { "STR_STARTS_WITH", DIS_NONE },
    [OP_STR_ENDS_WITH]        { "STR_ENDS_WITH", DIS_NONE },
    [OP_STR_INDEX]            { "STR_INDEX", DIS_NONE },
    [OP_STR_JOIN]             { "STR_JOIN", DIS_NONE },
    [OP_STR_REPEAT]           { "STR_REPEAT", DIS_NONE },
    [OP_STR_FMT]              { "STR_FMT", DIS_NONE },
    [OP_SQRT]                 { "SQRT", DIS_NONE },
    [OP_POW]                  { "POW", DIS_NONE },
    [OP_ABS]                  { "ABS", DIS_NONE },
    [OP_FLOOR]                { "FLOOR", DIS_NONE },
    [OP_CEIL]                 { "CEIL", DIS_NONE },
    [OP_NUM_ROUND]            { "NUM_ROUND", DIS_NONE },
    [OP_NUM_RAND]             { "NUM_RAND", DIS_NONE },
    [OP_NUM_LOG]              { "NUM_LOG", DIS_NONE },
    [OP_NUM_EXP]              { "NUM_EXP", DIS_NONE },
    [OP_NUM_SIGMOID]          { "NUM_SIGMOID", DIS_NONE },
    [OP_NUM_TANH]             { "NUM_TANH", DIS_NONE },
    [OP_NUM_RELU]             { "NUM_RELU", DIS_NONE },
    [OP_TIME]                 { "TIME", DIS_NONE },
    [OP_READ_FILE]            { "READ_FILE", DIS_NONE },
    [OP_WRITE_FILE]           { "WRITE_FILE", DIS_NONE },
    [OP_IO_EXISTS]            { "IO_EXISTS", DIS_NONE },
    [OP_IO_DELETE]            { "IO_DELETE", DIS_NONE },
    [OP_APPEND_FILE]          { "APPEND_FILE", DIS_NONE },
    [OP_SYS_MEM_FREE]         { "SYS_MEM_FREE", DIS_NONE },
    [OP_SYS_SLEEP]            { "SYS_SLEEP", DIS_NONE },
    [OP_SYS_CPU_COUNT]        { "SYS_CPU_COUNT", DIS_NONE },
    [OP_SYS_TIME_MS]          { "SYS_TIME_MS", DIS_NONE },
    [OP_SYS_ARGS]             { "SYS_ARGS", DIS_NONE },
    [OP_TRY]                  { "TRY", DIS_TRY16 },
    [OP_POP_TRY]              { "POP_TRY", DIS_NONE },
    [OP_ASSERT]               { "ASSERT", DIS_NONE },
    [OP_ASSERT_CMP]           { "ASSERT_CMP", DIS_NONE },
    [OP_NULLISH]              { "NULLISH", DIS_NONE },
    [OP_SWAP]                 { "SWAP", DIS_NONE },
    [OP_THROTTLE]             { "THROTTLE", DIS_NONE },
    [OP_IMPORT]               { "IMPORT", DIS_CONST8 },
    [OP_SELECTIVE_IMPORT]     { "SELECTIVE_IMPORT", DIS_SELECTIVE },
    [OP_HELP]                 { "HELP", DIS_NONE },
    [OP_EVAL]                 { "EVAL", DIS_NONE },
    [OP_JSON_PARSE]           { "JSON_PARSE", DIS_NONE },
    [OP_JSON_STRINGIFY]       { "JSON_STRINGIFY", DIS_NONE },
    [OP_JSON_STRINGIFY_VAR]   { "JSON_STRINGIFY_VAR", DIS_NAME8 },
    [OP_PUSH_INTO]            { "PUSH_INTO", DIS_PUSH_INTO },
    [OP_FOREIGN_FUNC]         { "FOREIGN_FUNC", DIS_FOREIGN },
    [OP_FFI_ERRNO]            { "FFI_ERRNO", DIS_NONE },
    [OP_DEFINE_SLOT]          { "DEFINE_SLOT", DIS_ORD_NAME },
    [OP_GET_INDEX_SLOT]       { "GET_INDEX_SLOT", DIS_SLOT3 },
    [OP_HALT]                 { "HALT", DIS_NONE },
    [OP_BREAK]                { "BREAK", DIS_JMP16 },
    [OP_CONTINUE]             { "CONTINUE", DIS_JMP16 },
    [OP_LIST_POP_STACK]       { "LIST_POP_STACK", DIS_NONE },
    [OP_LIST_SORT_STACK]      { "LIST_SORT_STACK", DIS_NONE },
    [OP_NET_TCP]              { "NET_TCP", DIS_NONE },
    [OP_NET_BIND]             { "NET_BIND", DIS_U8 },
    [OP_NET_LISTEN]           { "NET_LISTEN", DIS_NONE },
    [OP_NET_ACCEPT]           { "NET_ACCEPT", DIS_NONE },
    [OP_NET_CONNECT]          { "NET_CONNECT", DIS_NONE },
    [OP_NET_SEND]             { "NET_SEND", DIS_NONE },
    [OP_NET_RECV]             { "NET_RECV", DIS_NONE },
    [OP_NET_CLOSE]            { "NET_CLOSE", DIS_NONE },
    [OP_NET_SETTIMEOUT]       { "NET_SETTIMEOUT", DIS_NONE },
    [OP_NET_SETHEARTBEAT]     { "NET_SETHEARTBEAT", DIS_NONE },
    [OP_NET_FLUSH]            { "NET_FLUSH", DIS_NONE },
    [OP_NET_SEND_FILE]        { "NET_SEND_FILE", DIS_NONE },
    [OP_NET_RECV_FILE]        { "NET_RECV_FILE", DIS_NONE },
    [OP_NET_LOCAL_PORT]       { "NET_LOCAL_PORT", DIS_NONE },
    [OP_NET_CHUNK]            { "NET_CHUNK", DIS_NONE },
    [OP_NET_NEGOTIATE]        { "NET_NEGOTIATE", DIS_NONE },
    [OP_NET_TEST_DROP]        { "NET_TEST_DROP", DIS_NONE },
    [OP_NET_TEST_DUP]         { "NET_TEST_DUP", DIS_NONE },
    [OP_NET_TEST_FD]          { "NET_TEST_FD", DIS_NONE },
    [OP_NET_TEST_RAW]         { "NET_TEST_RAW", DIS_NONE },
    [OP_NET_TEST_LEGACY]      { "NET_TEST_LEGACY", DIS_NONE },
    [OP_PROC_RUN]             { "PROC_RUN", DIS_NONE },
};

/* Quote a string for one-line disassembly output (escapes, truncates). */
static void dis_quote(const char *s, char *buf, size_t cap) {
    size_t n = 0;
    int shown = 0;
    if (!cap) return;
    if (!s) s = "";
    buf[n++] = '"';
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (shown >= 24) {
            if (n + 4 < cap) { buf[n++] = '.'; buf[n++] = '.'; buf[n++] = '.'; }
            break;
        }
        unsigned char ch = *p;
        if (ch == '\n' || ch == '\t' || ch == '"' || ch == '\\') {
            if (n + 3 < cap) { buf[n++] = '\\'; buf[n++] = (ch == '\n') ? 'n' : (ch == '\t') ? 't' : (char)ch; }
        } else if (ch < 0x20 || ch >= 0x7f) {
            if (n + 6 < cap) n += (size_t)snprintf(buf + n, cap - n, "\\x%02x", ch);
        } else {
            if (n + 2 < cap) buf[n++] = (char)ch;
        }
        shown++;
    }
    if (n + 2 < cap) buf[n++] = '"';
    buf[n] = '\0';
}

static void dis_const(const Chunk *c, int idx, char *buf, size_t cap) {
    if (idx < 0 || idx >= c->const_count) {
        snprintf(buf, cap, "<bad const %d>", idx);
        return;
    }
    BloomValue v = c->consts[idx];
    switch (v.type) {
        case VAL_INT:   snprintf(buf, cap, "%lld", v.i); break;
        case VAL_FLOAT: snprintf(buf, cap, "%.14g", v.f); break;
        case VAL_BOOL:  snprintf(buf, cap, "%s", v.b ? "true" : "false"); break;
        case VAL_NONE:  snprintf(buf, cap, "none"); break;
        case VAL_STR:   dis_quote(v.s, buf, cap); break;
        case VAL_FUNC:  snprintf(buf, cap, "<func %s>", v.func.name ? v.func.name : "(anonymous)"); break;
        case VAL_LIST:  snprintf(buf, cap, "<list len=%d>", v.list.len); break;
        case VAL_MAP:   snprintf(buf, cap, "<map len=%d>", v.map.len); break;
        default:        snprintf(buf, cap, "<%s>", value_type_name(v.type)); break;
    }
}

static const char *dis_name(const Chunk *c, int idx) {
    if (idx < 0 || idx >= c->name_count || !c->names[idx]) return "?";
    return c->names[idx];
}

static void disasm_chunk_to(const Chunk *c, const char *name, int depth,
                            FILE *out, int recurse) {
    if (!c) return;
    fprintf(out, "=== %s ===\n", name ? name : "chunk");
    int i = 0;
    while (i < c->count) {
        int start = i;
        uint8_t op = c->code[i];
        int line = (i < c->count) ? c->lines[i] : 0;
        const DisOpInfo *info = (op < OP__COUNT) ? &k_dis_ops[op] : NULL;
        if (!info || !info->name) {
            fprintf(out, "%04d [L%3d] OP_%d\n", start, line, (int)op);
            i++;
            continue;
        }
        char argbuf[320];
        argbuf[0] = '\0';
        int len = 1;
        switch (info->fmt) {
            case DIS_CONST8: {
                int k = (i + 1 < c->count) ? c->code[i + 1] : 0;
                char pv[128];
                dis_const(c, k, pv, sizeof(pv));
                snprintf(argbuf, sizeof(argbuf), "K[%d] %s", k, pv);
                len = 2;
                break;
            }
            case DIS_CONST16: {
                int k = (i + 2 < c->count) ? read_u16(c->code[i + 1], c->code[i + 2]) : 0;
                char pv[128];
                dis_const(c, k, pv, sizeof(pv));
                snprintf(argbuf, sizeof(argbuf), "K[%d] %s", k, pv);
                len = 3;
                break;
            }
            case DIS_NAME8: {
                int n = (i + 1 < c->count) ? c->code[i + 1] : 0;
                snprintf(argbuf, sizeof(argbuf), "n[%d] %s", n, dis_name(c, n));
                len = 2;
                break;
            }
            case DIS_U8: {
                int v = (i + 1 < c->count) ? c->code[i + 1] : 0;
                snprintf(argbuf, sizeof(argbuf), "%d", v);
                len = 2;
                break;
            }
            case DIS_JMP16:
            case DIS_LOOP16:
            case DIS_TRY16: {
                int raw = (i + 2 < c->count) ? read_u16(c->code[i + 1], c->code[i + 2]) : 0;
                int next = i + 3;
                int target;
                if (info->fmt == DIS_LOOP16) target = next - raw;
                else if (info->fmt == DIS_TRY16) target = next + raw;
                else target = next + (int)read_i16(c->code[i + 1], c->code[i + 2]);
                if (info->fmt == DIS_LOOP16 || info->fmt == DIS_TRY16)
                    snprintf(argbuf, sizeof(argbuf), "off=%d ; -> %04d", raw, target);
                else
                    snprintf(argbuf, sizeof(argbuf), "off=%d ; -> %04d", (int)read_i16(c->code[i + 1], c->code[i + 2]), target);
                len = 3;
                break;
            }
            case DIS_SJIT: {
                int sidx = (i + 1 < c->count) ? c->code[i + 1] : 0xFF;
                int raw = (i + 3 < c->count) ? read_u16(c->code[i + 2], c->code[i + 3]) : 0;
                if (sidx == 0xFF) {
                    snprintf(argbuf, sizeof(argbuf),
                             "site=legacy fallback off=%d ; -> %04d", raw, i + 4 + raw);
                } else {
                    const char *lbl = (c->sjit_sites && sidx < c->sjit_site_count)
                                      ? sjit_site_label(c->sjit_sites[sidx])
                                      : "?";
                    const char *owner = (c->sjit_sites && sidx < c->sjit_site_count &&
                                         sjit_site_owned(c->sjit_sites[sidx]))
                                        ? "sjit" : "jit";
                    snprintf(argbuf, sizeof(argbuf),
                             "site[%d] %s owner=%s fallback off=%d ; -> %04d",
                             sidx, lbl, owner, raw, i + 4 + raw);
                }
                len = 4;
                break;
            }
            case DIS_FOREIGN: {
                int a = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int b = (i + 2 < c->count) ? c->code[i + 2] : 0;
                int d = (i + 3 < c->count) ? c->code[i + 3] : 0;
                char p1[128], p2[128], p3[128];
                dis_const(c, a, p1, sizeof(p1));
                dis_const(c, b, p2, sizeof(p2));
                dis_const(c, d, p3, sizeof(p3));
                snprintf(argbuf, sizeof(argbuf), "lib K[%d] %s fn K[%d] %s sig K[%d] %s",
                         a, p1, b, p2, d, p3);
                len = 4;
                break;
            }
            case DIS_SELECTIVE: {
                int pth = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int cnt = (i + 2 < c->count) ? c->code[i + 2] : 0;
                char pv[128];
                dis_const(c, pth, pv, sizeof(pv));
                int used = snprintf(argbuf, sizeof(argbuf), "path K[%d] %s names:", pth, pv);
                for (int k = 0; k < cnt && i + 3 + k < c->count; k++) {
                    int ci = c->code[i + 3 + k];
                    if (used < 0 || used >= (int)sizeof(argbuf)) break;
                    char nv[128];
                    dis_const(c, ci, nv, sizeof(nv));
                    used += snprintf(argbuf + used, sizeof(argbuf) - (size_t)used, " K[%d] %s", ci, nv);
                }
                len = 3 + cnt;
                break;
            }
            case DIS_PUSH_INTO: {
                int cnt = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int n = (i + 2 < c->count) ? c->code[i + 2] : 0;
                snprintf(argbuf, sizeof(argbuf), "count=%d -> n[%d] %s", cnt, n, dis_name(c, n));
                len = 3;
                break;
            }
            case DIS_GEN_CHECK: {
                int v = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int sp = (i + 2 < c->count) ? c->code[i + 2] : 0;
                snprintf(argbuf, sizeof(argbuf), "var=%s snap=%s", dis_name(c, v), dis_name(c, sp));
                len = 3;
                break;
            }
            case DIS_RUNNER_JMP16: {
                int r = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int raw = (i + 3 < c->count) ? read_u16(c->code[i + 2], c->code[i + 3]) : 0;
                snprintf(argbuf, sizeof(argbuf), "runner[%d] fallback off=%d ; -> %04d", r, raw, i + 4 + raw);
                len = 4;
                break;
            }
            case DIS_NAME8_U8: {
                int n = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int v = (i + 2 < c->count) ? c->code[i + 2] : 0;
                snprintf(argbuf, sizeof(argbuf), "n[%d] %s depth=%d", n, dis_name(c, n), v);
                len = 3;
                break;
            }
            case DIS_SLOT3: {
                int dp = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int od = (i + 2 < c->count) ? c->code[i + 2] : 0;
                int n  = (i + 3 < c->count) ? c->code[i + 3] : 0;
                snprintf(argbuf, sizeof(argbuf), "depth=%d ord=%d n[%d] %s",
                         dp, od, n, dis_name(c, n));
                len = 4;
                break;
            }
            case DIS_ORD_NAME: {
                int od = (i + 1 < c->count) ? c->code[i + 1] : 0;
                int n  = (i + 2 < c->count) ? c->code[i + 2] : 0;
                snprintf(argbuf, sizeof(argbuf), "ord=%d n[%d] %s",
                         od, n, dis_name(c, n));
                len = 3;
                break;
            }
            default:
                break;
        }
        fprintf(out, "%04d [L%3d] %-18s %s\n", start, line, info->name, argbuf);
        if (i + len > c->count) len = c->count - i;  /* truncated operand */
        i += len;
    }

    if (recurse && depth < 32) {
        for (int k = 0; k < c->const_count; k++) {
            if (c->consts[k].type == VAL_FUNC && c->consts[k].func.chunk) {
                char fname[256];
                snprintf(fname, sizeof(fname), "%s :: %s", name ? name : "chunk",
                         c->consts[k].func.name ? c->consts[k].func.name : "(anonymous)");
                disasm_chunk_to(c->consts[k].func.chunk, fname, depth + 1, out, recurse);
            }
        }
    }
}

void chunk_disasm(const Chunk *c, const char *name) {
    disasm_chunk_to(c, name, 0, stderr, 0);
}

void chunk_disasm_tree(const Chunk *c, const char *name) {
    disasm_chunk_to(c, name, 0, stderr, 1);
}

/* ── Profiler report (--profile) ─────────────────────────────────────────── */

static int prof_sort_ops(const void *pa, const void *pb) {
    int a = *(const int *)pa, b = *(const int *)pb;
    if (g_prof_ops[a] < g_prof_ops[b]) return 1;
    if (g_prof_ops[a] > g_prof_ops[b]) return -1;
    return a - b;
}

static int prof_sort_funcs(const void *pa, const void *pb) {
    const ProfFunc *a = (const ProfFunc *)pa, *b = (const ProfFunc *)pb;
    if (a->self_ns < b->self_ns) return 1;
    if (a->self_ns > b->self_ns) return -1;
    return strcmp(a->name ? a->name : "", b->name ? b->name : "");
}

void vm_profile_report(FILE *out) {
    if (!out) out = stderr;

    uint64_t total_ops = 0;
    for (int i = 0; i < OP__COUNT; i++) total_ops += g_prof_ops[i];

    fprintf(out, "\n=== profile ===\n");
    fprintf(out, "total time: %.3f ms   opcodes executed: %llu\n",
            (double)g_prof_total_ns / 1e6, (unsigned long long)total_ops);

    /* Opcode histogram, top 25 by execution count. */
    int order[OP__COUNT];
    int n = 0;
    for (int i = 0; i < OP__COUNT; i++)
        if (g_prof_ops[i]) order[n++] = i;
    if (n > 1) qsort(order, (size_t)n, sizeof(int), prof_sort_ops);
    fprintf(out, "\n  opcodes\n");
    int shown = n < 25 ? n : 25;
    uint64_t shown_sum = 0;
    for (int j = 0; j < shown; j++) {
        int oi = order[j];
        const char *nm = k_dis_ops[oi].name ? k_dis_ops[oi].name : "?";
        shown_sum += g_prof_ops[oi];
        fprintf(out, "  %-20s %12llu  %5.1f%%\n", nm,
                (unsigned long long)g_prof_ops[oi],
                total_ops ? 100.0 * (double)g_prof_ops[oi] / (double)total_ops : 0.0);
    }
    if (n > shown) {
        uint64_t rest = total_ops - shown_sum;
        fprintf(out, "  %-20s %12llu  %5.1f%%\n", "(other)",
                (unsigned long long)rest,
                total_ops ? 100.0 * (double)rest / (double)total_ops : 0.0);
    }
    if (n == 0) fprintf(out, "  (none)\n");

    /* Function timings, slowest self time first. */
    fprintf(out, "\n  functions\n");
    if (g_prof_func_count == 0) {
        fprintf(out, "  (none)\n");
    } else {
        qsort(g_prof_funcs, (size_t)g_prof_func_count, sizeof(ProfFunc), prof_sort_funcs);
        fprintf(out, "  %-28s %10s %12s %12s\n", "function", "calls", "total ms", "self ms");
        for (int i = 0; i < g_prof_func_count; i++) {
            ProfFunc *e = &g_prof_funcs[i];
            fprintf(out, "  %-28s %10llu %12.3f %12.3f\n",
                    e->name ? e->name : "(anonymous)",
                    (unsigned long long)e->calls,
                    (double)e->total_ns / 1e6,
                    (double)e->self_ns / 1e6);
        }
    }
    /* JIT declines (sites that fell back to the VM and why), if any. */
    jit_decline_report(out);
    fprintf(out, "\n");
    fflush(out);
}
