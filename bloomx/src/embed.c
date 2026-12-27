/*
 * bloomx/embed.c — embedding experiment: a small C host API on top of the VM.
 *
 * Isolation model ("enter / leave"): the VM's per-execution settings (stdlib
 * path, script dir, module cache, error state, try/catch guards, eval depth,
 * ...) are THREAD-LOCAL (bx_tls.h).  Each instance owns its copy of the
 * context in BxVmCtx, and every API call swaps that copy with the calling
 * thread's copy for the duration of the call (vm.h / vm.c).  One instance
 * therefore cannot see another instance's loaded modules or vars, and two
 * threads running two instances (or one thread alternating between two
 * instances) stay separate.  One instance must still not be used from two
 * threads at the same time: the instance's own fields and its env are not
 * locked; that is the documented contract (embed.h).
 *
 * Errors: each entry point pushes an ErrorGuard and setjmps it, suppresses
 * error printing, and copies the message/location into the instance.  The
 * script's `</>` / exit(code) is intercepted (g_bx_exit_intercept) and
 * reported as BX_ERR_EXIT with the requested status in bloomx_exit_code().
 */

#include "embed.h"
#include <ctype.h>
#include "vm.h"
#include "tls_cleanup.h"
#include "env.h"
#include "value.h"
#include "error.h"
#include "limit.h"
#include "ffi.h"
#include "jit/jit_config.h"
#include "jit/jit_runner.h"
#include "jit/jit_func_runner.h"
#include "jit/jit_site.h"
#include "sjit/sjit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>

#define BX_EMBED_MAX_ARGS 200

/* Cached call wrappers: one per (name, argc) pair used by bloomx_call().  The
   wrapper chunk is built once; a repeated call only rewrites its argument
   const slots.  P3 S1+S2: 64 entries in 64 hash buckets with chained indices
   (no entry ever moves, so a pointer held across nested calls stays valid);
   on a miss the LRU idle entry is reused, or a free slot claimed.  Entries in
   use by an outer vm_run are never rebuilt or evicted. */
#define BX_CALL_CACHE_MAX 64
#define BX_CALL_CACHE_BUCKETS 64

typedef struct {
    char      *name;        /* key part 1 (NULL: slot unused)                */
    int        argc;        /* key part 2                                    */
    BloomValue fn;          /* clone of the script function being called     */
    Chunk      chunk;       /* const fn; const arg...; call argc; halt       */
    int        in_use;      /* >0 while a vm_run is executing this wrapper   */
    unsigned long long used;/* last-use tick, for LRU eviction               */
    int        next;        /* next entry index in its bucket chain, -1 end  */
} BxCallCacheEntry;

struct BloomXInstance {
    Env    *env;                /* root env: the script's globals           */
    BxVmCtx ctx;                /* VM process globals belonging to us       */
    char    last_error[512];
    char    last_code[16];
    char    last_abort_site[40];   /* item F: guard that caught the last E901 */
    int     last_line;
    int     last_col;
    int     exit_code;
    char   *ret_str;            /* buffer for a BX_STR handed to the host   */
    size_t  ret_cap;
    int     active;             /* embed_enter depth (>0: globals already ours) */
    BxLimitBlock limit;         /* P1 time limit: stop byte + config        */
    uint64_t proc_timeout_ms;   /* D2: default proc.run timeout (0 = none)  */
    unsigned caps;              /* D1: capability mask (BX_CAP_NONE = deny all
                                   gated builtins); locked after the first
                                   load/call                            */
    BxMemAcct mem;              /* round 4: memory budget + live bytes      */
    int     started;            /* a load or call has run: limits locked    */
    int     mem_stored_unlimited; /* D9: storage was handed to this instance
                                     while it had no memory budget, so its
                                     blocks are uncharged; switching to a
                                     limited budget afterwards is refused   */
    BxCallCacheEntry call_cache[BX_CALL_CACHE_MAX];
    int call_buckets[BX_CALL_CACHE_BUCKETS]; /* hash bucket heads, -1 = empty */
    unsigned long long call_tick;
    /* Round 4, item 3: per-instance scratch table for list/map tokens.  Views
       retain a script value (read-only); host-built containers hold a
       host-side representation filled by the builders.  Everything here is
       dropped when the next entry call invalidates the scratch. */
    struct BxScratchEntry *scratch;
    int      scratch_len;
    int      scratch_cap;
    unsigned long long scratch_epoch;   /* bumped on every non-empty clear */
    struct BloomXInstance *live_next;   /* live-instance registry (see below) */
};

/* ── List/map scratch (round 4, item 3) ──────────────────────────────────── */

enum { BX_SCRATCH_VIEW = 0, BX_SCRATCH_LIST, BX_SCRATCH_MAP };

typedef struct BxScratchEntry {
    uint64_t   id;        /* token handed to the host                       */
    int        kind;      /* BX_SCRATCH_VIEW / _LIST / _MAP                 */
    BloomValue view;      /* kind == VIEW: owned reference to a script value */
    BxValue   *items;     /* LIST: items; MAP: values (host-built, owned)   */
    char     **keys;      /* MAP: converted key strings (host-built, owned) */
    int        len;
    int        cap;
} BxScratchEntry;

/* Tokens are 64-bit ids from one process-wide monotonic counter, so a token
   from another instance or an earlier scratch never matches a live entry. */
static uint64_t g_bx_token_next = 1;

static uint64_t bx_token_alloc(void) {
    uint64_t id = __atomic_fetch_add(&g_bx_token_next, 1, __ATOMIC_RELAXED);
    if (id == 0) id = __atomic_fetch_add(&g_bx_token_next, 1, __ATOMIC_RELAXED);
    return id;
}

/* A host function registered with bloomx_register().  Referenced by every
   BloomValue that holds it (func.meta.foreign); magic tells it apart from an
   FFI FfiFunc (see ffi.h).  err buffers the message of the latest failed
   call; it stays valid until the next call because the function value on the
   VM stack keeps this object alive while the error is being raised. */
typedef struct BxHostFnObj {
    uint32_t       magic;       /* BX_HOSTFN_MAGIC                          */
    int            refs;
    char          *name;
    BxHostFn       fn;
    void          *userdata;
    BloomXInstance *in;         /* instance that registered it              */
    char           err[512];
} BxHostFnObj;

/* ── Scratch table helpers ──────────────────────────────────────────────── */

static int embed_fail(BloomXInstance *in, int status, const char *code,
                      int line, int col, const char *fmt, ...);

/* Release one entry.  The caller must have g_bx_mem_acct = &in->mem so all
   frees uncharge this instance (host-built items were allocated under it;
   view values are script values charged to it). */
static void embed_entry_release(BxScratchEntry *e) {
    if (e->kind == BX_SCRATCH_VIEW) {
        value_drop(&e->view);
    } else {
        for (int i = 0; i < e->len; i++) {
            if (e->items[i].type == BX_STR && e->items[i].v.s) {
                bx_free((void *)e->items[i].v.s);
                e->items[i].v.s = NULL;
            }
            if (e->kind == BX_SCRATCH_MAP && e->keys && e->keys[i]) {
                bx_free(e->keys[i]);
                e->keys[i] = NULL;
            }
        }
        if (e->items) bx_free(e->items);
        if (e->keys)  bx_free(e->keys);
    }
    memset(e, 0, sizeof *e);
}

/* Drop every scratch entry and invalidate all outstanding tokens.  O(1) when
   nothing is outstanding (one count check, no allocation). */
static void embed_scratch_clear(BloomXInstance *in) {
    if (in->scratch_len == 0) return;
    BxMemAcct *prev = g_bx_mem_acct;
    /* Item A: an unlimited instance never charged anything, so its entries
       have nothing to uncharge (blocks are only uncharged where charged). */
    if (in->mem.has_limit) g_bx_mem_acct = &in->mem;
    for (int i = 0; i < in->scratch_len; i++)
        embed_entry_release(&in->scratch[i]);
    in->scratch_len = 0;
    in->scratch_epoch++;
    g_bx_mem_acct = prev;
}

/* Drop entries [n, len) (used by host-function calls after consuming their
   temporary argument views). */
static void embed_scratch_truncate(BloomXInstance *in, int n) {
    if (n < 0) n = 0;
    if (n >= in->scratch_len) return;
    BxMemAcct *prev = g_bx_mem_acct;
    if (in->mem.has_limit) g_bx_mem_acct = &in->mem;
    for (int i = n; i < in->scratch_len; i++)
        embed_entry_release(&in->scratch[i]);
    in->scratch_len = n;
    g_bx_mem_acct = prev;
}

static BxScratchEntry *embed_scratch_find(BloomXInstance *in, uint64_t id) {
    for (int i = 0; i < in->scratch_len; i++)
        if (in->scratch[i].id == id) return &in->scratch[i];
    return NULL;
}

/* Add an empty scratch entry.  The entry array itself is small host-side
   bookkeeping (plain realloc); the values/items stored in it are charged to
   the instance where they allocate.  Returns NULL on host OOM. */
static BxScratchEntry *embed_scratch_add(BloomXInstance *in, int kind) {
    if (in->scratch_len == in->scratch_cap) {
        int ncap = in->scratch_cap ? in->scratch_cap * 2 : 8;
        BxScratchEntry *ns = (BxScratchEntry *)realloc(
            in->scratch, (size_t)ncap * sizeof *ns);
        if (!ns) return NULL;
        in->scratch = ns;
        in->scratch_cap = ncap;
    }
    BxScratchEntry *e = &in->scratch[in->scratch_len++];
    memset(e, 0, sizeof *e);
    e->id = bx_token_alloc();
    e->kind = kind;
    return e;
}

/* Add a read-only view entry retaining script value v.  The caller must not
   hold a pointer into in->scratch across this call. */
static BxScratchEntry *embed_scratch_add_view(BloomXInstance *in, BloomValue v) {
    BxScratchEntry *e = embed_scratch_add(in, BX_SCRATCH_VIEW);
    if (!e) return NULL;
    e->view = value_clone(v);
    return e;
}

/* Validate a token for a given kind of container.  Returns the entry, or
   NULL with *status / message filled in.  want_kind is BX_SCRATCH_LIST or
   BX_SCRATCH_MAP; a VIEW is accepted when its script value has that type. */
static BxScratchEntry *embed_lookup_container(BloomXInstance *in, BxValue v,
                                              int want_kind, int *status) {
    const char *what = want_kind == BX_SCRATCH_LIST ? "list" : "map";
    BxType btype = want_kind == BX_SCRATCH_LIST ? BX_LIST : BX_MAP;
    if (v.type != btype) {
        *status = embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                             "expected a %s value (got type %d)", what, (int)v.type);
        return NULL;
    }
    BxScratchEntry *e = embed_scratch_find(in, v.v.h);
    if (!e) {
        *status = embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                             "%s token is stale or unknown (tokens are valid "
                             "until the next API call on the instance)", what);
        return NULL;
    }
    if (e->kind == BX_SCRATCH_VIEW) {
        int ok = want_kind == BX_SCRATCH_LIST ? (e->view.type == VAL_LIST)
                                              : (e->view.type == VAL_MAP);
        if (!ok) {
            *status = embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                                 "token does not refer to a %s", what);
            return NULL;
        }
    } else if (e->kind != want_kind) {
        *status = embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                             "token does not refer to a %s", what);
        return NULL;
    }
    *status = BX_OK;
    return e;
}

/* ── Errors ──────────────────────────────────────────────────────────────── */

static int embed_fail(BloomXInstance *in, int status, const char *code,
                      int line, int col, const char *fmt, ...) {
    if (in) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(in->last_error, sizeof(in->last_error), fmt, ap);
        va_end(ap);
        snprintf(in->last_code, sizeof(in->last_code), "%s", code ? code : "E000");
        in->last_line = line;
        in->last_col  = col;
    }
    return status;
}

/* D11: a successful API call must not leave the previous failure's message
   behind ("error details of the last failed call").  A dead instance keeps
   its E901 message untouched, so later calls still report the original limit
   error (D13). */
static void embed_clear_error(BloomXInstance *in) {
    if (in->limit.dead) return;
    in->last_error[0] = '\0';
    in->last_code[0]  = '\0';
    in->last_line = 0;
    in->last_col  = 0;
}

/* Early argument rejection: BX_ERR_ARGUMENT, and when there is an instance
   the message is recorded so last_error never keeps a stale message from an
   earlier failure (D11).  NULL `in` cannot record anything. */
static int embed_arg_fail(BloomXInstance *in, const char *what) {
    if (!in) return BX_ERR_ARGUMENT;
    return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "%s", what);
}

/* Copy the VM's last error into the instance and pick the status code. */
static int embed_capture(BloomXInstance *in) {
    snprintf(in->last_error, sizeof(in->last_error), "%s",
             g_bx_last_error[0] ? g_bx_last_error : "script error");
    snprintf(in->last_code, sizeof(in->last_code), "%s", g_bx_last_error_code);
    in->last_line = g_bx_last_error_line;
    in->last_col  = g_bx_last_error_col;
    if (strcmp(g_bx_last_error_code, BX_EXIT_ERROR_CODE) == 0) {
        in->exit_code = g_bx_exit_code;
        return BX_ERR_EXIT;
    }
    if (strcmp(g_bx_last_error_code, BX_LIMIT_ERROR_CODE) == 0) {
        /* P1: the instance is dead from here on.  Item F: remember which
           opcode cleanup guard caught the abort ("" when none did). */
        snprintf(in->last_abort_site, sizeof in->last_abort_site, "%s",
                 g_bx_abort_site ? g_bx_abort_site : "");
        in->limit.dead = 1;
        return BX_ERR_LIMIT;
    }
    return BX_ERR_RUNTIME;
}

/* Dead-instance rejection: keep the original limit message/line/col when the
   first failure already recorded them, otherwise fill in a generic E901. */
static int embed_dead_check(BloomXInstance *in) {
    if (strcmp(in->last_code, BX_LIMIT_ERROR_CODE) == 0) return BX_ERR_LIMIT;
    return embed_fail(in, BX_ERR_LIMIT, BX_LIMIT_ERROR_CODE, 0, 0,
                      "instance stopped by an earlier execution limit");
}

/* ── Enter / leave ───────────────────────────────────────────────────────── */

typedef struct {
    BxVmCtx outer;               /* the previous process globals            */
    BxMemAcct *prev_acct;        /* previous memory-accounting target       */
    int     prev_suppress;
    int     prev_had_error;
    int     prev_exit_intercept;
    int     prev_uncatchable;    /* pending-uncatchable flag of the caller  */
    int     swapped;             /* 0 for a nested (re-entrant) entry       */
} EmbedFrame;

/* P2 follow-up: per-thread TLS heap state (pooled VMs, intern tables, FFI
   handle table) is released when the host thread exits.  Registered lazily so
   threads that never call BloomX pay nothing; one TLS load + predicted branch
   on the call path after the first call on a thread. */
static BX_TLS int t_cleanup_registered = 0;

static void embed_thread_init(void) {
    if (__builtin_expect(!t_cleanup_registered, 0)) {
        if (bx_thread_state_register() == 0) t_cleanup_registered = 1;
    }
}

static void embed_enter(BloomXInstance *in, EmbedFrame *f) {
    embed_thread_init();
    memset(&f->outer, 0, sizeof f->outer);
    /* Round 4: allocations made while this instance runs are charged to its
       memory budget (one TLS pointer store; nothing else on the hot path).
       Nested entries save/restore the previous target, so a host function
       calling another instance never charges the wrong counter.
       Item A: only an instance with a budget (has_limit) is ever the
       accounting target.  An unlimited instance leaves g_bx_mem_acct NULL
       (parking any enclosing limited instance), so its allocations and frees
       do not touch a counter at all (zero-cost opt-out). */
    f->prev_acct = g_bx_mem_acct;
    g_bx_mem_acct = in->mem.has_limit ? &in->mem : NULL;
    if (in->active == 0) {
        /* Outermost entry: the process globals belong to somebody else.
           One pass: globals -> outer, instance -> globals, in->ctx zeroed. */
        /* D11: this call starts with a fresh error slate; a success leaves
           last_error empty instead of showing an older failure. */
        embed_clear_error(in);
        in->ctx.limit_flag = (in->limit.has_limit && !in->limit.dead)
                                 ? &in->limit.stop : NULL;
        in->ctx.proc_timeout_ms = in->proc_timeout_ms;
        in->ctx.caps = &in->caps;
        bx_vm_ctx_enter(&in->ctx, &f->outer);
        f->swapped = 1;
        /* P1: start this outermost call's budget after the enter, so the
           watchdog sees the entered instance's stop byte.  Unlimited
           instances never touch the watchdog or its mutex. */
        if (in->limit.has_limit) bx_limit_arm(&in->limit);
    } else {
        /* Nested entry (a host function calling bloomx_call on its own
           instance): the globals are already this instance's — never swap
           twice or the outer call would resume with the wrong context. */
        f->swapped = 0;
    }
    f->prev_suppress       = g_bx_error_print_suppress;
    f->prev_had_error      = g_bx_had_error;
    f->prev_exit_intercept = g_bx_exit_intercept;
    g_bx_error_print_suppress = f->prev_suppress + 1;   /* keep stderr quiet */
    g_bx_exit_intercept = 1;
    g_bx_had_error = 0;
    /* Fresh operation: nothing pending.  The caller's flag is saved and put
       back by embed_leave(), so an uncatchable limit error captured by a
       nested entry (instance B called from a host function of instance A)
       never leaks into A's outer execution. */
    f->prev_uncatchable = error_uncatchable_take();
    g_bx_last_error[0] = '\0';
    g_bx_last_error_code[0] = '\0';
    g_bx_last_error_line = 0;
    g_bx_last_error_col = 0;
    g_bx_exit_code = 0;
    g_bx_abort_site = NULL;          /* item F: fresh abort-site tag */
    in->last_abort_site[0] = '\0';
    in->active++;
}

static void embed_leave(BloomXInstance *in, EmbedFrame *f) {
    in->active--;
    g_bx_error_print_suppress = f->prev_suppress;
    g_bx_had_error            = f->prev_had_error;
    g_bx_exit_intercept       = f->prev_exit_intercept;
    if (f->swapped) {
        if (in->limit.has_limit) bx_limit_disarm(&in->limit);
        /* globals -> instance, outer -> globals, outer zeroed */
        bx_vm_ctx_leave(&in->ctx, &f->outer);
    }
    g_bx_mem_acct = f->prev_acct;
    error_uncatchable_restore(f->prev_uncatchable);
}

/* ── Value translation (same rules as FFI: copy scalars, copy strings) ───── */

/* Deep copy of a host-built container graph into fresh script values.

   Each host-built token maps to one fresh script container (one memo entry
   per token, so a shared child stays shared).  Script containers are values
   (list.push and map assignment copy; a script cannot build a cycle), so a
   cycle in the host-built graph has no script equivalent: it is rejected
   with BX_ERR_ARGUMENT instead of being copied (a cyclic script value would
   leak under refcounting and recurse forever if the script formatted it).
   Graphs nested deeper than EMBED_COPY_MAX_DEPTH are rejected the same way
   (keeps this recursion and the recursive value_drop bounded).  Lists are
   preallocated to their final length and maps are built with all keys up
   front, so filling values never COW-resizes shared storage.  Views nested
   inside a host-built container are cloned (value semantics / COW keep the
   copies independent). */

#define EMBED_COPY_MAX_DEPTH 1000
/* to_bloom() failure status (beyond the BX_ERR_* codes): the host-built
   container graph is cyclic or nested too deeply; reported as BX_ERR_ARGUMENT. */
#define EMBED_CONV_GRAPH 100
/* D12: a BX_STR whose pointer is NULL.  Reported as BX_ERR_ARGUMENT (a NULL
   pointer argument), consistently with the builders, not BX_ERR_TYPE. */
#define EMBED_CONV_STRNULL 101

typedef struct {
    uint64_t   tok;
    BloomValue val;      /* owned reference to the fresh script container */
    int        busy;     /* 1 while this token's children are being copied */
} BxCopyMemoEnt;

typedef struct {
    BxCopyMemoEnt *e;
    int len, cap;
} BxCopyMemo;

static void embed_memo_free(BloomXInstance *in, BxCopyMemo *m) {
    if (!m->e) return;
    BxMemAcct *prev = g_bx_mem_acct;
    if (in->mem.has_limit) g_bx_mem_acct = &in->mem;
    for (int i = 0; i < m->len; i++) value_drop(&m->e[i].val);
    g_bx_mem_acct = prev;
    free(m->e);
    m->e = NULL;
    m->len = m->cap = 0;
}

static BxCopyMemoEnt *embed_memo_find(BxCopyMemo *m, uint64_t tok) {
    for (int i = 0; i < m->len; i++)
        if (m->e[i].tok == tok) return &m->e[i];
    return NULL;
}

/* Append a new memo entry; takes ownership of val.  Returns the entry index
   (the array may move later, so callers keep the index, not the pointer), or
   -1 on host OOM. */
static int embed_memo_add(BxCopyMemo *m, uint64_t tok, BloomValue val) {
    if (m->len == m->cap) {
        int ncap = m->cap ? m->cap * 2 : 8;
        BxCopyMemoEnt *ne = (BxCopyMemoEnt *)realloc(
            m->e, (size_t)ncap * sizeof *ne);
        if (!ne) return -1;
        m->e = ne;
        m->cap = ncap;
    }
    int idx = m->len++;
    m->e[idx].tok = tok;
    m->e[idx].val = val;
    return idx;
}

static int embed_copy_token(BloomXInstance *in, uint64_t tok,
                            BxCopyMemo *memo, int depth, int *why,
                            BloomValue *out);

/* Convert a host-stored item (scalar, bx_strdup'd string, or nested token)
   into a fresh script value.  *why is set to 1 when the graph is cyclic or
   nested too deeply. */
static int embed_copy_host_item(BloomXInstance *in, const BxValue *it,
                                BxCopyMemo *memo, int depth, int *why,
                                BloomValue *out) {
    switch (it->type) {
        case BX_NONE:   *out = val_none(); return 1;
        case BX_INT:    *out = val_int((long long)it->v.i); return 1;
        case BX_FLOAT:  *out = val_float(it->v.f); return 1;
        case BX_BOOL:   *out = val_bool(it->v.i ? 1 : 0); return 1;
        case BX_HANDLE: *out = val_handle(it->v.h); return 1;
        case BX_STR:    *out = val_str(it->v.s ? it->v.s : ""); return 1;
        case BX_LIST:
        case BX_MAP:
            return embed_copy_token(in, it->v.h, memo, depth, why, out);
        default:
            return 0;
    }
}

static int embed_copy_token(BloomXInstance *in, uint64_t tok,
                            BxCopyMemo *memo, int depth, int *why,
                            BloomValue *out) {
    if (depth > EMBED_COPY_MAX_DEPTH) { *why = 1; return 0; }
    BxScratchEntry *se = embed_scratch_find(in, tok);
    if (!se) return 0;
    if (se->kind == BX_SCRATCH_VIEW) {
        /* Script value: value semantics + COW make a clone an independent
           copy; no recursion, so a self-containing script value cannot hang. */
        *out = value_clone(se->view);
        return 1;
    }
    BxCopyMemoEnt *me = embed_memo_find(memo, tok);
    if (me) {
        if (me->busy) { *why = 1; return 0; }   /* cycle: token is its own ancestor */
        *out = value_clone(me->val);
        return 1;
    }

    int want_list = (se->kind == BX_SCRATCH_LIST);
    int mi;
    if (want_list) {
        int n = se->len;
        BloomValue nv;
        memset(&nv, 0, sizeof nv);
        nv.type = VAL_LIST;
        if (n > 0) {
            nv.list.items = bx_list_alloc(n);
            nv.list.len = n;
        }
        mi = embed_memo_add(memo, tok, nv);
        if (mi < 0) { value_drop(&nv); return 0; }
        memo->e[mi].busy = 1;
        for (int i = 0; i < n; i++) {
            BxValue it = se->items[i];
            BloomValue cv;
            if (!embed_copy_host_item(in, &it, memo, depth + 1, why, &cv))
                return 0;
            /* se may be stale if memo_add moved other memory only; scratch
               never moves during a copy, but reacquire anyway for safety. */
            memo->e[mi].val.list.items[i] = cv;
        }
        memo->e[mi].busy = 0;
    } else {
        int n = se->len;
        BloomValue nv;
        if (n > 0) {
            const char **keys = (const char **)malloc((size_t)n * sizeof *keys);
            uint32_t *hashes = (uint32_t *)malloc((size_t)n * sizeof *hashes);
            BloomValue *vals = (BloomValue *)malloc((size_t)n * sizeof *vals);
            if (!keys || !hashes || !vals) {
                free(keys); free(hashes); free(vals);
                return 0;
            }
            for (int i = 0; i < n; i++) {
                keys[i] = se->keys[i];
                hashes[i] = map_key_hash(se->keys[i]);
                vals[i] = val_none();
            }
            nv = val_map_from_fields(n, keys, hashes, vals);
            free(keys); free(hashes); free(vals);
        } else {
            nv = val_map_empty();
        }
        mi = embed_memo_add(memo, tok, nv);
        if (mi < 0) { value_drop(&nv); return 0; }
        memo->e[mi].busy = 1;
        for (int i = 0; i < n; i++) {
            BxValue it = se->items[i];
            const char *key = se->keys[i];
            BloomValue cv;
            if (!embed_copy_host_item(in, &it, memo, depth + 1, why, &cv))
                return 0;
            BloomValue *slot = map_get_ptr(&memo->e[mi].val, key);
            if (!slot) { value_drop(&cv); return 0; }
            value_drop(slot);
            *slot = cv;
        }
        memo->e[mi].busy = 0;
    }
    *out = value_clone(memo->e[mi].val);
    return 1;
}

/* Deep copy of a host-built container token with memory-limit cleanup.
   Returns 1 on success; on a validation/oom failure returns 0 with *err.
   A memory-limit longjmp (uncatchable or soft) is cleaned up under the
   instance's account and rethrown so the outer contract holds. */
static int embed_copy_container(BloomXInstance *in, uint64_t tok,
                                BloomValue *out, int *err) {
    BxCopyMemo memo_storage;
    BxCopyMemo *volatile memo = &memo_storage;
    memset(&memo_storage, 0, sizeof memo_storage);

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        int unc = error_uncatchable_take();
        embed_memo_free(in, memo);
        error_guard_pop(&guard);
        error_uncatchable_restore(unc);
        error_rethrow();
    }
    int why = 0;
    int ok = embed_copy_token(in, tok, memo, 0, &why, out);
    error_guard_pop(&guard);
    /* why: cyclic or nested too deeply; otherwise the container vanished
       (stale token). */
    if (!ok) *err = why ? EMBED_CONV_GRAPH : BX_ERR_ARGUMENT;
    embed_memo_free(in, memo);
    return ok;
}

/* Convert one host BxValue into a script BloomValue.  Returns 1 on success,
   or 0 with *err_status set (BX_ERR_TYPE: unsupported / wrong type;
   BX_ERR_ARGUMENT: stale or foreign-instance token; EMBED_CONV_STRNULL:
   BX_STR with a NULL pointer, D12).  May longjmp on a memory-budget miss
   while copying strings/containers. */
static int to_bloom(BloomXInstance *in, const BxValue *v, BloomValue *out,
                    int *err_status) {
    *err_status = BX_ERR_TYPE;
    if (!v || !out) return 0;
    switch (v->type) {
        case BX_NONE:   *out = val_none(); return 1;
        case BX_INT:    *out = val_int((long long)v->v.i); return 1;
        case BX_FLOAT:  *out = val_float(v->v.f); return 1;
        case BX_BOOL:   *out = val_bool(v->v.i ? 1 : 0); return 1;
        case BX_STR:
            if (!v->v.s) { *err_status = EMBED_CONV_STRNULL; return 0; }
            *out = val_str(v->v.s);
            return 1;
        case BX_HANDLE: *out = val_handle((unsigned long long)v->v.h); return 1;
        case BX_LIST:
        case BX_MAP: {
            int want_list = (v->type == BX_LIST);
            BxScratchEntry *e = embed_scratch_find(in, v->v.h);
            if (!e) { *err_status = BX_ERR_ARGUMENT; return 0; }
            if (e->kind == BX_SCRATCH_VIEW) {
                int is_list = (e->view.type == VAL_LIST);
                if (is_list != want_list) { *err_status = BX_ERR_TYPE; return 0; }
                *out = value_clone(e->view);
                return 1;
            }
            if ((e->kind == BX_SCRATCH_LIST) != want_list) {
                *err_status = BX_ERR_TYPE;
                return 0;
            }
            return embed_copy_container(in, v->v.h, out, err_status);
        }
    }
    return 0;
}

/* P3 S3: convert one host argument directly into a cached call's const slot.
   Same results and error statuses as to_bloom(), but a string overwrites a
   uniquely-referenced buffer already in the slot in place (val_str_set), so
   a repeated call with the same string values allocates and frees nothing.
   Only used when the instance has no call in progress (see bloomx_call). */
static int to_bloom_slot(BloomXInstance *in, const BxValue *v, BloomValue *slot,
                         int *err_status) {
    *err_status = BX_ERR_TYPE;
    if (!v || !slot) return 0;
    if (v->type == BX_STR) {
        if (!v->v.s) { *err_status = EMBED_CONV_STRNULL; return 0; }
        val_str_set(slot, v->v.s);
        return 1;
    }
    BloomValue nv;
    if (!to_bloom(in, v, &nv, err_status)) return 0;
    value_drop(slot);
    *slot = nv;
    return 1;
}

/* Copy a script string into the instance's return buffer (valid until the
   next API call on the instance). */
static const char *embed_ret_str(BloomXInstance *in, const char *s) {
    size_t n = strlen(s);
    if (n + 1 > in->ret_cap) {
        char *nb = (char *)realloc(in->ret_str, n + 1);
        if (!nb) return NULL;
        in->ret_str = nb;
        in->ret_cap = n + 1;
    }
    memcpy(in->ret_str, s, n + 1);
    return in->ret_str;
}

static int embed_out_value(BloomXInstance *in, BloomValue v, BxValue *out) {
    if (!out) return BX_OK;
    memset(out, 0, sizeof *out);
    switch (v.type) {
        case VAL_NONE:   out->type = BX_NONE;   return BX_OK;
        case VAL_INT:    out->type = BX_INT;    out->v.i = (int64_t)v.i; return BX_OK;
        case VAL_FLOAT:  out->type = BX_FLOAT;  out->v.f = v.f;         return BX_OK;
        case VAL_BOOL:   out->type = BX_BOOL;   out->v.i = v.b ? 1 : 0; return BX_OK;
        case VAL_HANDLE: out->type = BX_HANDLE; out->v.h = (uint64_t)v.h; return BX_OK;
        case VAL_STR: {
            const char *p = embed_ret_str(in, v.s ? v.s : "");
            if (!p) return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                                      "out of memory returning a string");
            out->type = BX_STR;
            out->v.s = p;
            return BX_OK;
        }
        case VAL_LIST:
        case VAL_MAP: {
            BxScratchEntry *e = embed_scratch_add_view(in, v);
            if (!e)
                return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                                  "out of memory returning a %s view",
                                  value_type_name(v.type));
            out->type = (v.type == VAL_LIST) ? BX_LIST : BX_MAP;
            out->v.h = e->id;
            return BX_OK;
        }
        default:
            return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                "cannot return a %s to the host (supported: none, int, float, bool, str, handle, list, map)",
                value_type_name(v.type));
    }
}

/* ── Host functions ──────────────────────────────────────────────────────────
   The VM (vm.c OP_CALL) and value code (value.c, ffi.c, help.c) only know the
   opaque bx_hostfn_* entry points; everything about a host function lives
   here.  Same value rules as the rest of the boundary: copy in, copy out. */

int bx_hostfn_is(const BloomValue *v) {
    if (!v || v->type != VAL_FUNC || v->func.chunk != NULL || !v->func.meta.foreign)
        return 0;
    uint32_t magic;
    memcpy(&magic, v->func.meta.foreign, sizeof magic);
    return magic == BX_HOSTFN_MAGIC;
}

void bx_hostfn_retain(void *p) {
    BxHostFnObj *h = (BxHostFnObj *)p;
    if (h) h->refs++;
}

void bx_hostfn_release(void *p) {
    BxHostFnObj *h = (BxHostFnObj *)p;
    if (!h || --h->refs > 0) return;
    free(h->name);
    h->name = NULL;
    h->magic = 0;
    free(h);
}

const char *bx_hostfn_call(void *p, int argc, BloomValue *args, BloomValue *out) {
    BxHostFnObj *h = (BxHostFnObj *)p;
    BloomXInstance *in = h->in;

    if (argc > BX_EMBED_MAX_ARGS) {
        snprintf(h->err, sizeof h->err, "host function '%s': too many arguments (max %d)",
                 h->name, BX_EMBED_MAX_ARGS);
        return h->err;
    }

    /* Argument views and any container the callback builds live in the
       instance scratch only for the duration of this call; entries added
       from `mark` on are dropped once the return value has been copied. */
    int mark = in->scratch_len;
    unsigned long long epoch = in->scratch_epoch;

    BxValue cargs[BX_EMBED_MAX_ARGS];
    for (int i = 0; i < argc; i++) {
        BloomValue a = args[i];
        switch (a.type) {
            case VAL_NONE:   cargs[i] = bxv_none();                      break;
            case VAL_INT:    cargs[i] = bxv_int((int64_t)a.i);           break;
            case VAL_FLOAT:  cargs[i] = bxv_float(a.f);                  break;
            case VAL_BOOL:   cargs[i] = bxv_bool(a.b);                   break;
            case VAL_STR:    cargs[i] = bxv_str(a.s ? a.s : "");         break;
            case VAL_HANDLE: cargs[i] = bxv_handle((uint64_t)a.h);       break;
            case VAL_LIST:
            case VAL_MAP: {
                BxScratchEntry *e = embed_scratch_add_view(in, a);
                if (!e) {
                    embed_scratch_truncate(in, in->scratch_epoch == epoch ? mark : 0);
                    snprintf(h->err, sizeof h->err,
                             "host function '%s': out of memory passing argument %d",
                             h->name, i + 1);
                    return h->err;
                }
                cargs[i].type = (a.type == VAL_LIST) ? BX_LIST : BX_MAP;
                cargs[i].v.i = 0;
                cargs[i].v.h = e->id;
                break;
            }
            default:
                embed_scratch_truncate(in, in->scratch_epoch == epoch ? mark : 0);
                snprintf(h->err, sizeof h->err,
                         "host function '%s': argument %d is a %s (only none, int, float, bool, str, handle, list and map cross into C)",
                         h->name, i + 1, value_type_name(a.type));
                return h->err;
        }
    }

    /* Fresh error slate for the callback: a failed nested bloomx_call sets
       the instance's error fields, and bloomx_error() writes them for a
       callback failure.  D11: the caller's error fields are saved and put
       back once the callback outcome has been copied into h->err, so a
       callback that succeeds after a failing nested API call (or a script
       that catches a host-function error) cannot leave a stale message on a
       successful outer call. */
    char saved_error[sizeof in->last_error];
    char saved_code[sizeof in->last_code];
    int  saved_line = in->last_line;
    int  saved_col  = in->last_col;
    memcpy(saved_error, in->last_error, sizeof saved_error);
    memcpy(saved_code,  in->last_code,  sizeof saved_code);
    in->last_error[0] = '\0';
    in->last_code[0]  = '\0';
    in->last_line = 0;
    in->last_col  = 0;

    BxValue ret = bxv_none();
    int rc = h->fn(in, h->userdata, argc, cargs, &ret);
    if (rc != 0) {
        embed_scratch_truncate(in, in->scratch_epoch == epoch ? mark : 0);
        snprintf(h->err, sizeof h->err, "%s",
                 in->last_error[0] ? in->last_error : "host function failed");
        memcpy(in->last_error, saved_error, sizeof saved_error);
        memcpy(in->last_code,  saved_code,  sizeof saved_code);
        in->last_line = saved_line;
        in->last_col  = saved_col;
        return h->err;
    }

    BloomValue bv;
    int ok = 0, errst = BX_ERR_TYPE;
    {
        ErrorGuard guard;
        error_guard_push(&guard);
        if (setjmp(guard.jmp) != 0) {
            int unc = error_uncatchable_take();
            embed_scratch_truncate(in, in->scratch_epoch == epoch ? mark : 0);
            error_guard_pop(&guard);
            error_uncatchable_restore(unc);
            error_rethrow();
        }
        ok = to_bloom(in, &ret, &bv, &errst);
        error_guard_pop(&guard);
    }
    embed_scratch_truncate(in, in->scratch_epoch == epoch ? mark : 0);
    memcpy(in->last_error, saved_error, sizeof saved_error);
    memcpy(in->last_code,  saved_code,  sizeof saved_code);
    in->last_line = saved_line;
    in->last_col  = saved_col;
    if (!ok) {
        if (errst == EMBED_CONV_STRNULL)
            snprintf(h->err, sizeof h->err,
                     "host function '%s': returned a string whose pointer is NULL",
                     h->name);
        else if (errst == EMBED_CONV_GRAPH)
            snprintf(h->err, sizeof h->err,
                     "host function '%s': returned a cyclic list/map, or one "
                     "nested too deeply (containers are copied by value)",
                     h->name);
        else if (errst == BX_ERR_ARGUMENT)
            snprintf(h->err, sizeof h->err,
                     "host function '%s': returned a stale or unknown list/map token",
                     h->name);
        else
            snprintf(h->err, sizeof h->err,
                     "host function '%s': returned a value C cannot produce (type %d)",
                     h->name, (int)ret.type);
        return h->err;
    }
    *out = bv;
    return NULL;
}

/* ── Load ────────────────────────────────────────────────────────────────── */

static int embed_load_source(BloomXInstance *in, const char *source,
                             const char *script_dir) {
    in->started = 1;             /* limits are locked from the first load on */
    Lexer   *volatile l = NULL;
    Parser  *volatile p = NULL;
    ASTNode *volatile ast = NULL;
    int      volatile parsed = 0;
    char  **volatile lines = NULL;
    int      volatile nlines = 0;

    EmbedFrame ef;
    embed_enter(in, &ef);

    /* D8: the chunk lives on the heap behind a volatile pointer.  A stack
       Chunk filled in after setjmp has an indeterminate value if compile or
       run longjmps back (C11 7.13.2.1p3); a volatile pointer is always
       re-read from memory, so the abort handler frees the real chunk. */
    Chunk *volatile chunk = (Chunk *)calloc(1, sizeof *chunk);
    if (!chunk) {
        embed_leave(in, &ef);
        return embed_fail(in, BX_ERR_RUNTIME, "E000", 0, 0, "out of memory");
    }
    chunk_init(chunk);

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        if (parsed) {
            if (ast) ast_free((ASTNode *)ast);
            if (p) parser_free((Parser *)p);
        } else if (p) {
            parser_free((Parser *)p);
        }
        if (l) lexer_free((Lexer *)l);
        g_last_lexer = NULL;
        chunk_free(chunk);
        free(chunk);
        if (lines) {
            for (int i = 0; i < nlines; i++) free(lines[i]);
            bx_free((void *)lines);
        }
        error_guard_pop(&guard);
        int st = embed_capture(in);
        embed_leave(in, &ef);
        return st;
    }

    if (script_dir) vm_set_script_dir(script_dir);

    l = lexer_new(source);
    g_last_lexer = l;
    p = parser_new(l);
    ast = parser_parse(p);
    parsed = 1;

    if (p->had_error) {
        ast_free((ASTNode *)ast);
        parser_free((Parser *)p);
        lexer_free((Lexer *)l);
        g_last_lexer = NULL;
        chunk_free(chunk);
        free(chunk);
        error_guard_pop(&guard);
        int st = embed_fail(in, BX_ERR_RUNTIME, "E100",
                            g_bx_last_error_line, g_bx_last_error_col, "%s",
                            g_bx_last_error[0] ? g_bx_last_error : "parse error");
        embed_leave(in, &ef);
        return st;
    }

    /* Seed the compile-time scope with what the instance already defines
       (same rule as the REPL): earlier loads and host bloomx_set() calls. */
    compile_ast_seeded((ASTNode *)ast, chunk, in->env);

    nlines = l->line_count;
    lines = (char **)bx_calloc((size_t)nlines, sizeof(char *));
    for (int i = 0; i < nlines; i++)
        lines[i] = lexer_get_line((Lexer *)l, i + 1);

    ast_free((ASTNode *)ast); ast = NULL;
    parser_free((Parser *)p); p = NULL;
    lexer_free((Lexer *)l);   l = NULL;
    g_last_lexer = NULL;

    BloomValue result = vm_run(chunk, in->env, (char **)lines, nlines);
    value_drop(&result);
    chunk_free(chunk);
    free(chunk);
    for (int i = 0; i < nlines; i++) free(lines[i]);
    bx_free((void *)lines);

    error_guard_pop(&guard);
    embed_leave(in, &ef);
    return BX_OK;
}

int bloomx_load_source(BloomXInstance *in, const char *source, const char *name) {
    /* D16: `name` is reserved and ignored; diagnostics come from the line
       table and carry no file name (documented in embed.h). */
    (void)name;
    if (!in) return BX_ERR_ARGUMENT;
    if (!source) return embed_arg_fail(in, "source is NULL");
    if (in->limit.dead) return embed_dead_check(in);
    embed_scratch_clear(in);            /* entry call: stale tokens from here on */
    /* D3: re-entrancy means "this instance already has an entry in progress",
       not "the accounting pointer happens to be this instance" (which is
       NULL for a BX_MEM_UNLIMITED instance).  Computed before the entry. */
    int nested = in->active > 0;
    int st = embed_load_source(in, source, NULL);
    if (nested && st == BX_ERR_LIMIT) error_rethrow_uncatchable();
    return st;
}

int bloomx_load_file(BloomXInstance *in, const char *path) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!path) return embed_arg_fail(in, "script path is NULL");
    if (in->limit.dead) return embed_dead_check(in);

    FILE *f = fopen(path, "rb");
    if (!f) return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "cannot open script '%s'", path);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz < 0) {
        fclose(f);
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "cannot read script '%s'", path);
    }
    char *src = (char *)malloc((size_t)sz + 1);
    if (!src) {
        fclose(f);
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "out of memory");
    }
    size_t n = fread(src, 1, (size_t)sz, f);
    fclose(f);
    src[n] = '\0';

    /* directory of the script, for relative `resonate "lib.bx"` paths */
    char dir[1024];
    const char *slash = strrchr(path, '/');
    if (slash) {
        size_t dl = (size_t)(slash - path);
        if (dl == 0) dl = 1;                 /* "/file.bx" -> "/" */
        if (dl >= sizeof(dir)) dl = sizeof(dir) - 1;
        memcpy(dir, path, dl);
        dir[dl] = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }

    /* D10: the scratch is cleared only once the file has been read.  A failed
       open (or read) is rejected before the load runs and leaves the old
       tokens valid, as embed.h says. */
    embed_scratch_clear(in);            /* entry call: stale tokens from here on */
    /* D3: see bloomx_load_source. */
    int nested = in->active > 0;
    int st = embed_load_source(in, src, dir);
    free(src);
    if (nested && st == BX_ERR_LIMIT) error_rethrow_uncatchable();
    return st;
}

/* ── Call ────────────────────────────────────────────────────────────────── */

/* Same script function?  Identity = chunk + body + closure env (the same rule
   the VM uses for re-imported bindings).  The entry keeps a clone of the
   function, so its chunk stays alive at that address for as long as the entry
   exists: pointer equality cannot be fooled by a freed-and-reused chunk. */
static int embed_same_script_fn(const BloomValue *a, const BloomValue *b) {
    return a->type == VAL_FUNC && b->type == VAL_FUNC &&
           a->func.chunk == b->func.chunk &&
           a->func.body == b->func.body &&
           a->func.closure_env == b->func.closure_env;
}

static void embed_cache_clear(BxCallCacheEntry *e) {
    if (!e->name) return;
    chunk_free(&e->chunk);
    value_drop(&e->fn);
    free(e->name);
    memset(e, 0, sizeof *e);
}

/* (Re)build the wrapper chunk for one cached call:
     const fn; const arg0; ...; const argN-1; call argc; halt
   consts[1..argc] are placeholders that bloomx_call() fills per call.  The
   pool is filled directly (no chunk_add_const), so there is no dedupe hash
   that could fall out of sync with the updated slots. */
static int embed_cache_build(BxCallCacheEntry *e, const char *name,
                             BloomValue *slot, int argc) {
    int next = e->next;             /* chain link survives the rebuild */
    embed_cache_clear(e);
    e->next = next;
    size_t nlen = strlen(name);
    char *nm = (char *)malloc(nlen + 1);
    if (!nm) return 0;
    memcpy(nm, name, nlen + 1);
    e->name = nm;
    e->argc = argc;
    e->fn = value_clone(*slot);

    Chunk *c = &e->chunk;
    chunk_init(c);
    int nconst = argc + 1;
    c->consts = (BloomValue *)bx_calloc((size_t)nconst, sizeof(BloomValue));
    if (!c->consts) { embed_cache_clear(e); return 0; }
    c->const_cap = nconst;
    c->const_count = nconst;
    for (int i = 0; i < nconst; i++) c->consts[i] = val_none();
    c->consts[0] = value_clone(*slot);

    chunk_emit(c, OP_CONST, 1);
    chunk_emit(c, 0, 1);
    for (int i = 0; i < argc; i++) {
        chunk_emit(c, OP_CONST, 1);
        chunk_emit(c, (uint8_t)(1 + i), 1);
    }
    chunk_emit(c, OP_CALL, 1);
    chunk_emit(c, (uint8_t)argc, 1);
    chunk_emit(c, OP_HALT, 1);
    return 1;
}

/* Hash the (name, argc) key to a bucket (FNV-1a on the name, mixed argc). */
static unsigned embed_cache_hash(const char *name, int argc) {
    unsigned h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    h ^= (unsigned)argc * 2654435761u;
    h ^= h >> 16;
    return h & (unsigned)(BX_CALL_CACHE_BUCKETS - 1);
}

/* Unlink entry index `idx` from whichever bucket chain holds it.  (The entry's
   own name may already be cleared by a failed in-place rebuild, so the chain
   is searched rather than recomputed from the key; this only runs on a cache
   miss.) */
static void embed_cache_unlink(BloomXInstance *in, int idx) {
    for (int b = 0; b < BX_CALL_CACHE_BUCKETS; b++) {
        int *link = &in->call_buckets[b];
        while (*link >= 0) {
            if (*link == idx) {
                *link = in->call_cache[idx].next;
                return;
            }
            link = &in->call_cache[*link].next;
        }
    }
}

/* Look up (name, argc) in the call cache, rebuilding its wrapper if the
   global now holds a different script function, or claim a free / least
   recently used idle slot for a new entry.  Returns NULL when every slot is
   busy (deeply nested calls through many distinct functions) or on OOM. */
static BxCallCacheEntry *embed_cache_get(BloomXInstance *in, const char *name,
                                         BloomValue *slot, int argc) {
    /* volatile: this is inlined into bloomx_call() around a setjmp, and the
       compiler otherwise warns that loop locals may be clobbered by longjmp */
    BxCallCacheEntry *volatile ent = NULL;
    int bucket = (int)embed_cache_hash(name, argc);
    for (int idx = in->call_buckets[bucket]; idx >= 0; ) {
        BxCallCacheEntry *volatile c = &in->call_cache[idx];
        int next = c->next;
        if (c->name && c->argc == argc && strcmp(c->name, name) == 0) {
            ent = c;
            break;
        }
        idx = next;
    }
    if (ent && !embed_same_script_fn(&ent->fn, slot)) {
        /* The function was replaced (redefinition, another load, ...). */
        if (ent->in_use == 0 && embed_cache_build(ent, name, slot, argc))
            return ent;                         /* rebuilt in place */
        ent = NULL;                             /* busy or OOM: other slot */
    }
    if (ent) return ent;

    int victim_idx = -1;
    for (int i = 0; i < BX_CALL_CACHE_MAX; i++) {
        BxCallCacheEntry *volatile c = &in->call_cache[i];
        if (c->in_use) continue;                /* wrapper still on a VM stack */
        if (!c->name) { victim_idx = i; break; }
        if (victim_idx < 0 || c->used < in->call_cache[victim_idx].used)
            victim_idx = i;
    }
    if (victim_idx < 0) return NULL;            /* every slot is busy */
    BxCallCacheEntry *volatile victim = &in->call_cache[victim_idx];
    embed_cache_unlink(in, victim_idx);
    victim->next = -1;
    if (!embed_cache_build(victim, name, slot, argc))
        return NULL;
    victim->next = in->call_buckets[bucket];
    in->call_buckets[bucket] = victim_idx;
    return victim;
}

/* P3: direct native entry.  Try the function-body JIT runner for the callee
   straight from bloomx_call, skipping the wrapper bytecode and vm_run.  The
   guards mirror the OP_CALL hook in vm_run exactly (fast path on, exact
   arity, SJIT precedence), and the recursion budget is the wrapper chunk's
   frame_count (1).  Returns 1 when the call ran natively (*out holds the
   returned value).  On a native runtime error / limit this raises through
   error_runtime / bx_limit_exceeded (longjmp to the caller's ErrorGuard) with
   the same line/col fallbacks as the wrapper (OP_CALL site: line 1, col 0).
   Any decline returns 0 with nothing committed, and the caller runs the
   ordinary wrapper path, so VM/SJIT behaviour is unchanged. */
static int embed_direct_jit(const BloomValue *fn, int argc,
                            const BloomValue *args, Env *caller_env,
                            BloomValue *out) {
#if BLOOMX_JIT_FASTPATH
    if (!g_bx_jit_fastpath || argc != fn->func.pcount ||
        argc > JIT_MAX_PARAMS)
        return 0;
    Chunk *cc = fn->func.chunk;
    int sjit_skip_jit = 0;
    int osi = cc->sjit_func_site;
    if (osi >= 0 && osi < cc->sjit_site_count &&
        cc->sjit_sites && cc->sjit_sites[osi] &&
        sjit_site_owned(cc->sjit_sites[osi]))
        sjit_skip_jit = 1;
    if (sjit_enabled() && cc->func_jit_declined)
        sjit_skip_jit = 1;
    if (sjit_skip_jit)
        return 0;
    JitFuncRunner *fr = (JitFuncRunner *)cc->func_runner;
    if (!fr) {
        fr = jit_func_runner_new(cc);
        if (!fr) return 0;
        cc->func_runner = fr;
    }
    BloomValue jout;
    int jrc = jit_func_runner_eval(fr, 1, fn->func.closure_env, caller_env,
                                   args, argc, &jout);
    if (jrc == JIT_RUN_OK) {
        *out = jout;
        return 1;
    }
    if (jrc == JIT_RUN_LIMIT)
        bx_limit_exceeded(NULL, 1, 0);          /* does not return */
    if (jrc == JIT_RUN_ERROR) {
        int jl = jit_func_runner_error_line(fr);
        int jc = jit_func_runner_error_col(fr);
        error_runtime(NULL, jl > 0 ? jl : 1, jc > 0 ? jc : 0, "%s",
                      jit_func_runner_error(fr)); /* does not return */
    }
    return 0;                                   /* JIT_RUN_FALLBACK */
#else
    (void)fn; (void)argc; (void)args; (void)caller_env; (void)out;
    return 0;
#endif
}

int bloomx_call(BloomXInstance *in, const char *name, int argc,
                const BxValue *argv, BxValue *ret) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!name) return embed_arg_fail(in, "function name is NULL");
    if (argc < 0) return embed_arg_fail(in, "argument count is negative");
    if (argc > 0 && !argv) return embed_arg_fail(in, "argument array is NULL");
    if (in->limit.dead) return embed_dead_check(in);
    if (argc > BX_EMBED_MAX_ARGS)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "too many arguments (max %d)", BX_EMBED_MAX_ARGS);

    BloomValue *slot = env_get_ptr(in->env, name);
    if (!slot) {
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "no script function named '%s'", name);
    }
    if (slot->type != VAL_FUNC || ffi_is_foreign(slot) || !slot->func.chunk) {
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "'%s' is not a script function", name);
    }
    if (argc < slot->func.min_args || argc > slot->func.pcount) {
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "function '%s' takes %d to %d arguments, got %d",
                          name, slot->func.min_args, slot->func.pcount, argc);
    }

    /* Round 4: enter the instance BEFORE converting arguments or building a
       wrapper chunk, so those allocations are charged to (and released by)
       this instance even when a host function of another instance calls it. */
    /* D3: re-entrancy means "this instance already has an entry in progress"
       (computed before the entry), not "the accounting pointer happens to be
       this instance" — that pointer is NULL for BX_MEM_UNLIMITED, which made
       a dead instance's outer call return BX_OK. */
    int nested = in->active > 0;
    in->started = 1;             /* limits are locked from the first call on */
    EmbedFrame ef;
    embed_enter(in, &ef);

    /* P3 S3: when a top-level call (no call of this instance in progress)
       has a string argument, look the cached wrapper up first and convert
       that argument straight into its const slot: val_str_set() overwrites a
       uniquely-referenced buffer already there instead of allocating and
       freeing a copy on every call.  Calls without string arguments keep the
       original order (convert into bargs_storage first, then move into the
       const pool).

       Nested calls (a host callback into a running instance) never touch the
       shared cache: the outer top-level call may still be running natively
       with its argument slots borrowed from that entry's const pool, so a
       nested call that reused the same entry would drop strings out from
       under it.  They take the throwaway-wrapper path below instead, exactly
       like the cache-full fallback. */
    int has_str = 0;
    for (int i = 0; i < argc; i++)
        if (argv[i].type == BX_STR) { has_str = 1; break; }
    BxCallCacheEntry *volatile ent = NULL;
    if (has_str && !nested)
        ent = embed_cache_get(in, name, slot, argc);
    int slot_mode = ent != NULL;

    BloomValue bargs_storage[BX_EMBED_MAX_ARGS];
    BloomValue *volatile bargs = bargs_storage;
    volatile int nconv = 0;
    int conv_status = BX_OK;
    {
        ErrorGuard cg;
        error_guard_push(&cg);
        if (setjmp(cg.jmp) == 0) {
            for (int i = 0; i < argc; i++) {
                int est = BX_ERR_TYPE;
                int ok;
                if (slot_mode && argv[i].type == BX_STR) {
                    /* P3 S3: string argument straight into the cached slot,
                       overwriting a uniquely-referenced buffer in place. */
                    ok = to_bloom_slot(in, &argv[i],
                                       &ent->chunk.consts[1 + i], &est);
                } else {
                    ok = to_bloom(in, &argv[i], &bargs[i], &est);
                    if (ok && slot_mode) {
                        /* scalar (or container copy): move into the slot */
                        value_drop(&ent->chunk.consts[1 + i]);
                        ent->chunk.consts[1 + i] = bargs[i];
                    }
                }
                if (!ok) {
                    conv_status = est;
                    break;
                }
                nconv = i + 1;
            }
            error_guard_pop(&cg);
        } else {
            /* Memory-budget miss while copying an argument (string or
               host-built container): drop what was converted, report.
               Cached slots are owned by the entry and simply keep the
               values converted so far. */
            if (!slot_mode)
                for (int j = 0; j < nconv; j++) value_drop(&bargs[j]);
            embed_scratch_clear(in);
            error_guard_pop(&cg);
            conv_status = embed_capture(in);
            embed_leave(in, &ef);
            if (nested && conv_status == BX_ERR_LIMIT) error_rethrow_uncatchable();
            return conv_status;
        }
    }
    if (conv_status != BX_OK) {
        if (!slot_mode)
            for (int j = 0; j < nconv; j++) value_drop(&bargs[j]);
        embed_scratch_clear(in);
        embed_leave(in, &ef);
        /* nconv is the number of successfully converted arguments, i.e. the
           zero-based index of the argument whose conversion failed. */
        if (conv_status == EMBED_CONV_STRNULL)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "argument %d is a string whose pointer is NULL",
                              (int)nconv + 1);
        if (conv_status == EMBED_CONV_GRAPH)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "argument %d is a cyclic list/map, or nested too "
                              "deeply (containers are copied by value and cannot "
                              "contain themselves)", (int)nconv + 1);
        if (conv_status == BX_ERR_ARGUMENT)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "argument %d is a stale or unknown list/map token",
                              (int)nconv + 1);
        return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                          "argument %d has an unsupported type", (int)nconv + 1);
    }
    /* Arguments are converted (host-built containers deep-copied), so the
       previous scratch can be dropped now; a list/map result will be a fresh
       view in the new scratch. */
    embed_scratch_clear(in);

    if (!ent && !nested)
        ent = embed_cache_get(in, name, slot, argc);
    slot_mode = ent != NULL;     /* no-str calls looked the entry up just now */
    if (ent) {
        if (!has_str) {
            /* No string arguments: move the freshly converted values into
               the const pool (with strings they were written there during
               conversion). */
            for (int i = 0; i < argc; i++) {
                value_drop(&ent->chunk.consts[1 + i]);
                ent->chunk.consts[1 + i] = bargs[i];
            }
        }
        ent->in_use++;
        ent->used = ++in->call_tick;
    }

    /* Uncached fallback (all slots busy or allocation failure): throwaway
       wrapper chunk, same shape as the FFI callback wrapper.  D8: a heap
       chunk behind a volatile pointer, so it is still valid (and freed
       exactly once) after a longjmp out of the run. */
    Chunk *volatile wc = NULL;
    if (!ent) {
        wc = (Chunk *)calloc(1, sizeof *wc);
        if (!wc) {
            for (int i = 0; i < argc; i++) value_drop(&bargs[i]);
            embed_leave(in, &ef);
            return embed_fail(in, BX_ERR_RUNTIME, "E000", 0, 0, "out of memory");
        }
        chunk_init(wc);
        int fi = chunk_add_const(wc, value_clone(*slot));
        for (int i = 0; i < argc; i++)
            chunk_add_const(wc, bargs[i]);
        chunk_emit(wc, OP_CONST, 1);
        chunk_emit(wc, (uint8_t)fi, 1);
        for (int i = 0; i < argc; i++) {
            chunk_emit(wc, OP_CONST, 1);
            chunk_emit(wc, (uint8_t)(1 + i), 1);
        }
        chunk_emit(wc, OP_CALL, 1);
        chunk_emit(wc, (uint8_t)argc, 1);
        chunk_emit(wc, OP_HALT, 1);
    }

    BloomValue result = val_none();
    int status = BX_OK;

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) == 0) {
        /* P3: native bodies run straight from here; everything else (and any
           JIT decline) goes through the wrapper chunk + vm_run as before. */
        const BloomValue *call_args =
            slot_mode ? &ent->chunk.consts[1] : bargs;
        if (!embed_direct_jit(slot, argc, call_args, in->env, &result))
            result = vm_run(ent ? &ent->chunk : wc, in->env, NULL, 0);
        error_guard_pop(&guard);
    } else {
        error_guard_pop(&guard);
        status = embed_capture(in);
        result = val_none();
    }

    if (status == BX_OK)
        status = embed_out_value(in, result, ret);

    value_drop(&result);
    if (ent) ent->in_use--;
    else {
        chunk_free(wc);
        free(wc);
    }
    embed_leave(in, &ef);
    /* A host function that called back into the SAME instance and ignored a
       limit error must not let the dead instance keep running: re-raise the
       uncatchable error so the outer call ends with BX_ERR_LIMIT too. */
    if (nested && status == BX_ERR_LIMIT) error_rethrow_uncatchable();
    return status;
}

/* ── Variables ───────────────────────────────────────────────────────────── */

int bloomx_get(BloomXInstance *in, const char *name, BxValue *out) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!name) return embed_arg_fail(in, "variable name is NULL");
    if (!out) return embed_arg_fail(in, "output pointer is NULL");
    /* D10: look the variable up before clearing the scratch.  A missing name
       is rejected before the call runs and leaves the old tokens valid, as
       embed.h says. */
    BloomValue *vp = env_get_ptr(in->env, name);
    if (!vp) {
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "no script variable named '%s'", name);
    }
    embed_scratch_clear(in);            /* entry call: then create the view */
    embed_clear_error(in);              /* D11: a successful call clears the error */
    return embed_out_value(in, *vp, out);
}

int bloomx_set(BloomXInstance *in, const char *name, const BxValue *val) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!name) return embed_arg_fail(in, "variable name is NULL");
    if (!val) return embed_arg_fail(in, "value pointer is NULL");
    /* D11: fresh error slate for this call. */
    embed_clear_error(in);
    /* Round 4: the value is stored in this instance's env, so charge the
       copy made here (and its later free) to this instance even though no
       script code runs here: the conversion below runs with this instance as
       the accounting target, so the stored string/list is its block.
       Two ways a memory-budget miss can happen:
       - nested == 1: a host function called bloomx_set() on the instance
         whose script is running.  The miss is the script's own uncatchable
         execution-limit error: the instance dies and the error is re-raised
         uncatchable, carrying E901 on to the running call (try/catch cannot
         stop it).
       - nested == 0: no script of this instance is running (incl. a host
         function of instance A storing into a different instance B).  The
         miss is a failure of this call only ("soft" mode): BX_ERR_LIMIT with
         code E901 and "memory limit exceeded (...)" is returned to the host,
         nothing was changed and the instance is NOT marked dead. */
    BxMemAcct *prev_acct = g_bx_mem_acct;
    if (!in->mem.has_limit &&
        val->type != BX_LIST && val->type != BX_MAP) {
        /* Item A fast path: an instance with no memory budget can never
           raise a memory-limit error while storing a scalar or string, so
           none of the limit machinery runs here (no uncatchable save/restore,
           no setjmp guard, no counter switch; an enclosing limited instance's
           account is parked so the copy is not charged to it).  Container
           tokens take the guarded path below (their deep copy can exceed the
           per-allocation ceiling). */
        if (val->type == BX_STR && val->v.s) {
            size_t n = strlen(val->v.s);
            if (n > bx_max_alloc_bytes() - 1) {
                return embed_fail(in, BX_ERR_RUNTIME, "E000", 0, 0,
                                  "memory request too large storing a string (%zu bytes)", n);
            }
        }
        if (prev_acct) g_bx_mem_acct = NULL;
        BloomValue bv_storage;
        int est = BX_ERR_TYPE;
        int ok = to_bloom(in, val, &bv_storage, &est);
        if (ok) {
            embed_scratch_clear(in);
            env_set_local(in->env, name, bv_storage);  /* takes a ref */
            value_drop(&bv_storage);
        }
        g_bx_mem_acct = prev_acct;
        if (!ok) {
            /* D10: a bloomx_set that fails while converting its value does
               invalidate the scratch, as embed.h says. */
            embed_scratch_clear(in);
            if (est == EMBED_CONV_STRNULL)
                return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                                  "value is a string whose pointer is NULL");
            if (est == EMBED_CONV_GRAPH)
                return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                                  "value is a cyclic list/map, or nested too deeply "
                                  "(containers are copied by value and cannot "
                                  "contain themselves)");
            if (est == BX_ERR_ARGUMENT)
                return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                                  "list/map token is stale or unknown (tokens are "
                                  "valid until the next API call on the instance)");
            return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                              "value type %d cannot cross the boundary", (int)val->type);
        }
        /* D9: this value was stored while the instance had no memory budget,
           so its blocks are uncharged; a later switch to a limited budget is
           refused by bloomx_set_limits. */
        in->mem_stored_unlimited = 1;
        return BX_OK;
    }
    /* D3: a host function may be calling bloomx_set on the instance whose
       script is running; that is in->active > 0 (not the accounting pointer,
       which is NULL for a BX_MEM_UNLIMITED instance). */
    int nested = in->active > 0;
    int prev_soft = g_bx_mem_soft;
    int prev_unc = error_uncatchable_take();
    int was_dead = in->limit.dead;
    g_bx_mem_acct = in->mem.has_limit ? &in->mem : NULL;
    g_bx_mem_soft = nested ? 0 : 1;
    g_bx_abort_site = NULL;          /* item F: fresh abort-site tag */
    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        int st = embed_capture(in);
        error_guard_pop(&guard);          /* before any rethrow: no self-catch */
        g_bx_mem_acct = prev_acct;
        g_bx_mem_soft = prev_soft;
        error_uncatchable_restore(prev_unc);
        if (st == BX_ERR_LIMIT && nested) error_rethrow_uncatchable();
        if (st == BX_ERR_LIMIT)
            in->limit.dead = was_dead;    /* soft miss: instance state unchanged */
        return st;
    }
    BloomValue bv_storage;
    BloomValue *volatile bv = &bv_storage;
    int est = BX_ERR_TYPE;
    if (!to_bloom(in, val, bv, &est)) {
        error_guard_pop(&guard);
        g_bx_mem_acct = prev_acct;
        g_bx_mem_soft = prev_soft;
        error_uncatchable_restore(prev_unc);
        embed_scratch_clear(in);        /* D10: conversion failure invalidates */
        if (est == EMBED_CONV_STRNULL)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "value is a string whose pointer is NULL");
        if (est == EMBED_CONV_GRAPH)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "value is a cyclic list/map, or nested too deeply "
                              "(containers are copied by value and cannot "
                              "contain themselves)");
        if (est == BX_ERR_ARGUMENT)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "list/map token is stale or unknown (tokens are "
                              "valid until the next API call on the instance)");
        return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                          "value type %d cannot cross the boundary", (int)val->type);
    }
    /* The copy is independent of the scratch: the old tokens can go before
       the value is stored. */
    embed_scratch_clear(in);
    env_set_local(in->env, name, *bv);    /* takes a ref; defines or replaces */
    value_drop(bv);
    error_guard_pop(&guard);
    g_bx_mem_acct = prev_acct;
    g_bx_mem_soft = prev_soft;
    error_uncatchable_restore(prev_unc);
    /* D9: containers stored while the instance has no memory budget are
       uncharged; a later switch to a limited budget is refused. */
    if (!in->mem.has_limit) in->mem_stored_unlimited = 1;
    return BX_OK;
}

/* ── Lists and maps across the boundary (round 4, item 3) ────────────────── */

/* String form of a scalar host map key, using the script's display rules
   (the same text value_to_str() produces for int/float/bool/none).  For
   BX_STR the caller's string is returned as-is.  buf must hold >= 64 bytes.
   Returns NULL for types that cannot be keys (containers, handle, ...). */
static const char *embed_key_cstr(const BxValue *k, char *buf, size_t bufsz) {
    switch (k->type) {
        case BX_STR:   return k->v.s;
        case BX_INT:   snprintf(buf, bufsz, "%lld", (long long)k->v.i); return buf;
        case BX_FLOAT: {
            snprintf(buf, bufsz, "%.17g", k->v.f);
            /* keep the int/float distinction visible: 10.0, not 10 */
            if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E') &&
                !strchr(buf, 'n') && !strchr(buf, 'i')) {
                size_t bl = strlen(buf);
                if (bl + 2 < bufsz) { buf[bl] = '.'; buf[bl + 1] = '0'; buf[bl + 2] = '\0'; }
            }
            return buf;
        }
        case BX_BOOL:  return k->v.i ? "true" : "false";
        case BX_NONE:  return "none";
        default:       return NULL;
    }
}

/* Validate a map key (scalar only) and produce its string form. */
static int embed_map_key(BloomXInstance *in, const BxValue *key, char *buf,
                         size_t bufsz, const char **out) {
    if (!key)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "map key is NULL");
    if (key->type == BX_STR && !key->v.s)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "map key string is NULL");
    const char *s = embed_key_cstr(key, buf, bufsz);
    if (!s)
        return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                          "map key must be none, int, float, bool or str (got type %d)",
                          (int)key->type);
    *out = s;
    return BX_OK;
}

/* Convert one script value read from inside a container into a host value.
   Strings point directly at the script string's characters (the view being
   read keeps the script value alive); nested containers become new read-only
   views in the same scratch.  Functions/refs are rejected. */
static int embed_out_element(BloomXInstance *in, BloomValue v, BxValue *out) {
    switch (v.type) {
        case VAL_NONE:   *out = bxv_none();                        return BX_OK;
        case VAL_INT:    *out = bxv_int((int64_t)v.i);             return BX_OK;
        case VAL_FLOAT:  *out = bxv_float(v.f);                    return BX_OK;
        case VAL_BOOL:   *out = bxv_bool(v.b);                     return BX_OK;
        case VAL_HANDLE: *out = bxv_handle((uint64_t)v.h);         return BX_OK;
        case VAL_STR:
            out->type = BX_STR;
            out->v.i  = 0;
            out->v.s  = v.s ? v.s : "";
            return BX_OK;
        case VAL_LIST:
        case VAL_MAP: {
            BxScratchEntry *e = embed_scratch_add_view(in, v);
            if (!e)
                return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                                  "out of memory returning a nested %s view",
                                  value_type_name(v.type));
            out->type = (v.type == VAL_LIST) ? BX_LIST : BX_MAP;
            out->v.i  = 0;
            out->v.h  = e->id;
            return BX_OK;
        }
        default:
            return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                              "cannot read a %s from a container (supported: none, "
                              "int, float, bool, str, handle, list, map)",
                              value_type_name(v.type));
    }
}

/* Return a host-built item stored in a scratch entry (scalars by value,
   string pointing at the scratch copy, nested container token as stored). */
static void embed_out_host_item(const BxValue *it, BxValue *out) {
    if (it->type == BX_STR) {
        out->type = BX_STR;
        out->v.i  = 0;
        out->v.s  = it->v.s ? it->v.s : "";
        return;
    }
    *out = *it;
}

int bloomx_list_len(BloomXInstance *in, BxValue list, int64_t *out_len) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out_len) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, list, BX_SCRATCH_LIST, &st);
    if (!e) return st;
    *out_len = (e->kind == BX_SCRATCH_VIEW) ? (int64_t)e->view.list.len
                                            : (int64_t)e->len;
    return BX_OK;
}

int bloomx_list_get(BloomXInstance *in, BxValue list, int64_t index, BxValue *out) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, list, BX_SCRATCH_LIST, &st);
    if (!e) return st;
    if (e->kind == BX_SCRATCH_VIEW) {
        int n = e->view.list.len;
        if (index < 0 || index >= (int64_t)n)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "list index %lld is out of range (length %d)",
                              (long long)index, n);
        /* copy before embed_out_element, which may grow the scratch array */
        BloomValue v = e->view.list.items[index];
        return embed_out_element(in, v, out);
    }
    if (index < 0 || index >= (int64_t)e->len)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "list index %lld is out of range (length %d)",
                          (long long)index, e->len);
    embed_out_host_item(&e->items[index], out);
    return BX_OK;
}

int bloomx_map_len(BloomXInstance *in, BxValue map, int64_t *out_len) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out_len) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, map, BX_SCRATCH_MAP, &st);
    if (!e) return st;
    *out_len = (e->kind == BX_SCRATCH_VIEW) ? (int64_t)e->view.map.len
                                            : (int64_t)e->len;
    return BX_OK;
}

int bloomx_map_get(BloomXInstance *in, BxValue map, BxValue key, BxValue *out) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, map, BX_SCRATCH_MAP, &st);
    if (!e) return st;
    char kbuf[64];
    const char *ks = NULL;
    st = embed_map_key(in, &key, kbuf, sizeof kbuf, &ks);
    if (st != BX_OK) return st;

    if (e->kind == BX_SCRATCH_VIEW) {
        BloomValue *slot = map_get_ptr(&e->view, ks);
        if (!slot)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "no such key in map: '%s'", ks);
        BloomValue v = *slot;             /* copy before scratch may grow */
        return embed_out_element(in, v, out);
    }
    for (int i = 0; i < e->len; i++) {
        if (strcmp(e->keys[i], ks) == 0) {
            embed_out_host_item(&e->items[i], out);
            return BX_OK;
        }
    }
    return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                      "no such key in map: '%s'", ks);
}

int bloomx_map_key_at(BloomXInstance *in, BxValue map, int64_t index, BxValue *out) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, map, BX_SCRATCH_MAP, &st);
    if (!e) return st;
    const char *k;
    int n;
    if (e->kind == BX_SCRATCH_VIEW) {
        n = e->view.map.order_len;
        if (index < 0 || index >= (int64_t)n)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "map key index %lld is out of range (length %d)",
                              (long long)index, n);
        k = e->view.map.keys[e->view.map.order[index]];
    } else {
        n = e->len;
        if (index < 0 || index >= (int64_t)n)
            return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                              "map key index %lld is out of range (length %d)",
                              (long long)index, n);
        k = e->keys[index];
    }
    out->type = BX_STR;
    out->v.i  = 0;
    out->v.s  = k ? k : "";
    return BX_OK;
}

/* ── Host builders ───────────────────────────────────────────────────────── */

int bloomx_list_new(BloomXInstance *in, BxValue *out_list) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out_list) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    BxScratchEntry *e = embed_scratch_add(in, BX_SCRATCH_LIST);
    if (!e)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "out of memory");
    out_list->type = BX_LIST;
    out_list->v.i  = 0;
    out_list->v.h  = e->id;
    return BX_OK;
}

int bloomx_map_new(BloomXInstance *in, BxValue *out_map) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!out_map) return embed_arg_fail(in, "output pointer is NULL");
    embed_clear_error(in);
    BxScratchEntry *e = embed_scratch_add(in, BX_SCRATCH_MAP);
    if (!e)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "out of memory");
    out_map->type = BX_MAP;
    out_map->v.i  = 0;
    out_map->v.h  = e->id;
    return BX_OK;
}

/* State shared with the builder cleanup path (reached by longjmp, so it is
   only ever touched through a volatile pointer). */
typedef struct {
    BxScratchEntry *e;
    BxValue   item;        /* stored item (string owned when have_item)   */
    char     *keystr;      /* duplicated map key (owned when have_key)     */
    int       have_item;
    int       have_key;
} BxBuild;

static void embed_build_cleanup(BxBuild *b) {
    if (b->have_item) {
        if (b->item.type == BX_STR && b->item.v.s) bx_free((void *)b->item.v.s);
        b->have_item = 0;
    }
    if (b->have_key && b->keystr) {
        bx_free(b->keystr);
        b->keystr = NULL;
    }
    b->have_key = 0;
}

/* Validate one item for a host-built container and store an owned host copy
   in *out: scalars by value, strings duplicated (charged to the current
   account), nested containers as their token.  May longjmp on a budget miss
   while duplicating a string. */
static int embed_host_item_store(BloomXInstance *in, const BxValue *item, BxValue *out) {
    if (!item)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "item is NULL");
    switch (item->type) {
        case BX_NONE: case BX_INT: case BX_FLOAT: case BX_BOOL: case BX_HANDLE:
            *out = *item;
            return BX_OK;
        case BX_STR: {
            if (!item->v.s)
                return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                                  "string item is NULL");
            const char *copy = bx_strdup(item->v.s);
            out->type = BX_STR;
            out->v.i  = 0;
            out->v.s  = copy;
            return BX_OK;
        }
        case BX_LIST: case BX_MAP: {
            int want_list = (item->type == BX_LIST);
            const char *what = want_list ? "list" : "map";
            BxScratchEntry *e = embed_scratch_find(in, item->v.h);
            if (!e)
                return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                                  "nested %s token is stale or unknown (tokens are "
                                  "valid until the next API call on the instance)", what);
            int matches = (e->kind == BX_SCRATCH_VIEW)
                              ? ((e->view.type == VAL_LIST) == want_list)
                              : ((e->kind == BX_SCRATCH_LIST) == want_list);
            if (!matches)
                return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                                  "nested %s token does not refer to a %s", what, what);
            *out = *item;
            return BX_OK;
        }
        default:
            return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                              "cannot store a value of type %d in a host-built container",
                              (int)item->type);
    }
}

int bloomx_list_push(BloomXInstance *in, BxValue list, BxValue item) {
    if (!in) return BX_ERR_ARGUMENT;
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, list, BX_SCRATCH_LIST, &st);
    if (!e) return st;
    if (e->kind == BX_SCRATCH_VIEW)
        return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                          "list view is read-only (create a host list with bloomx_list_new)");

    BxBuild bs;
    memset(&bs, 0, sizeof bs);
    BxBuild *volatile b = &bs;
    b->e = e;

    /* Same "soft" accounting pattern as bloomx_set: a budget miss outside
       this instance's own running script fails just this call and leaves the
       instance alive and the container unchanged. */
    BxMemAcct *prev_acct = g_bx_mem_acct;
    int nested = in->active > 0;   /* D3: an entry of this instance is already running */
    int prev_soft = g_bx_mem_soft;
    int prev_unc = error_uncatchable_take();
    int was_dead = in->limit.dead;
    g_bx_mem_acct = in->mem.has_limit ? &in->mem : NULL;   /* item A: unlimited = uncharged */
    g_bx_mem_soft = nested ? 0 : 1;
    g_bx_abort_site = NULL;          /* item F: fresh abort-site tag */
    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        embed_build_cleanup(b);
        int st2 = embed_capture(in);
        error_guard_pop(&guard);
        g_bx_mem_acct = prev_acct;
        g_bx_mem_soft = prev_soft;
        error_uncatchable_restore(prev_unc);
        if (st2 == BX_ERR_LIMIT && nested) error_rethrow_uncatchable();
        if (st2 == BX_ERR_LIMIT) in->limit.dead = was_dead;
        return st2;
    }
    int est = embed_host_item_store(in, &item, &b->item);
    if (est != BX_OK) {                  /* message already set by embed_fail */
        error_guard_pop(&guard);
        g_bx_mem_acct = prev_acct;
        g_bx_mem_soft = prev_soft;
        error_uncatchable_restore(prev_unc);
        return est;
    }
    b->have_item = 1;
    if (b->e->len == b->e->cap) {
        int ncap = b->e->cap ? b->e->cap * 2 : 8;
        b->e->items = (BxValue *)bx_realloc(b->e->items,
                                            (size_t)ncap * sizeof(BxValue));
        b->e->cap = ncap;
    }
    b->e->items[b->e->len++] = b->item;
    b->have_item = 0;                    /* ownership moved into the entry */
    error_guard_pop(&guard);
    g_bx_mem_acct = prev_acct;
    g_bx_mem_soft = prev_soft;
    error_uncatchable_restore(prev_unc);
    /* D9: items stored while the instance has no memory budget are uncharged. */
    if (!in->mem.has_limit) in->mem_stored_unlimited = 1;
    return BX_OK;
}

int bloomx_map_set(BloomXInstance *in, BxValue map, BxValue key, BxValue item) {
    if (!in) return BX_ERR_ARGUMENT;
    embed_clear_error(in);
    int st = BX_OK;
    BxScratchEntry *e = embed_lookup_container(in, map, BX_SCRATCH_MAP, &st);
    if (!e) return st;
    if (e->kind == BX_SCRATCH_VIEW)
        return embed_fail(in, BX_ERR_TYPE, "E000", 0, 0,
                          "map view is read-only (create a host map with bloomx_map_new)");
    char kbuf[64];
    const char *ks = NULL;
    st = embed_map_key(in, &key, kbuf, sizeof kbuf, &ks);
    if (st != BX_OK) return st;

    BxBuild bs;
    memset(&bs, 0, sizeof bs);
    BxBuild *volatile b = &bs;
    b->e = e;
    volatile const char *vks = ks;

    BxMemAcct *prev_acct = g_bx_mem_acct;
    int nested = in->active > 0;   /* D3: an entry of this instance is already running */
    int prev_soft = g_bx_mem_soft;
    int prev_unc = error_uncatchable_take();
    int was_dead = in->limit.dead;
    g_bx_mem_acct = in->mem.has_limit ? &in->mem : NULL;   /* item A: unlimited = uncharged */
    g_bx_mem_soft = nested ? 0 : 1;
    g_bx_abort_site = NULL;          /* item F: fresh abort-site tag */
    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        embed_build_cleanup(b);
        int st2 = embed_capture(in);
        error_guard_pop(&guard);
        g_bx_mem_acct = prev_acct;
        g_bx_mem_soft = prev_soft;
        error_uncatchable_restore(prev_unc);
        if (st2 == BX_ERR_LIMIT && nested) error_rethrow_uncatchable();
        if (st2 == BX_ERR_LIMIT) in->limit.dead = was_dead;
        return st2;
    }
    b->keystr = bx_strdup((const char *)vks);
    b->have_key = 1;
    int est = embed_host_item_store(in, &item, &b->item);
    if (est != BX_OK) {
        embed_build_cleanup(b);
        error_guard_pop(&guard);
        g_bx_mem_acct = prev_acct;
        g_bx_mem_soft = prev_soft;
        error_uncatchable_restore(prev_unc);
        return est;
    }
    b->have_item = 1;

    /* Replace an existing key in place (insertion order is kept), else
       append.  Both arrays are grown before either new item is committed. */
    int at = -1;
    for (int i = 0; i < b->e->len; i++) {
        if (strcmp(b->e->keys[i], b->keystr) == 0) { at = i; break; }
    }
    if (at < 0) {
        if (b->e->len == b->e->cap) {
            int ncap = b->e->cap ? b->e->cap * 2 : 8;
            b->e->items = (BxValue *)bx_realloc(b->e->items,
                                                (size_t)ncap * sizeof(BxValue));
            b->e->keys = (char **)bx_realloc(b->e->keys,
                                             (size_t)ncap * sizeof(char *));
            b->e->cap = ncap;
        }
        at = b->e->len;
        b->e->keys[at] = NULL;
        b->e->items[at] = bxv_none();
        b->e->len++;
    } else {
        if (b->e->items[at].type == BX_STR && b->e->items[at].v.s)
            bx_free((void *)b->e->items[at].v.s);
        bx_free(b->e->keys[at]);
    }
    b->e->keys[at]  = b->keystr;
    b->e->items[at] = b->item;
    b->have_key = 0;
    b->have_item = 0;
    error_guard_pop(&guard);
    g_bx_mem_acct = prev_acct;
    g_bx_mem_soft = prev_soft;
    error_uncatchable_restore(prev_unc);
    /* D9: items stored while the instance has no memory budget are uncharged. */
    if (!in->mem.has_limit) in->mem_stored_unlimited = 1;
    return BX_OK;
}

/* ── Execution limits (P1 sandbox) ───────────────────────────────────────── */

int bloomx_set_limits(BloomXInstance *in, const BxLimits *lim) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!lim)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "limits pointer is NULL");
    if (in->active > 0 || in->started)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "bloomx_set_limits must be called before the first load or call");
    /* D20: deadline = now + time_ms * 1e6 ns must fit in uint64_t.  The
       check uses the current monotonic clock, so a budget large enough to
       wrap the deadline (near 584 years) is rejected here instead of
       turning into an immediate deadline.  bx_limit_arm() also saturates,
       since the clock has moved on by the time the call is armed. */
    if (lim->time_ms > (UINT64_MAX - bx_limit_mono_ns()) / 1000000ULL)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "time limit is too large");
    /* D9: values stored while the instance had no memory budget are
       uncharged blocks; a budget cannot be applied retroactively, so refuse
       the switch instead of silently under-counting them.  Rejected before
       the call runs: the scratch (and its tokens) is untouched. */
    if (lim->mem_bytes != BX_MEM_UNLIMITED && !in->mem.has_limit &&
        in->mem_stored_unlimited)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "cannot set a memory limit after values were stored "
                          "while the instance was unlimited (create a fresh "
                          "instance and set the limit before bloomx_set / "
                          "builders)");
    embed_scratch_clear(in);            /* entry call: stale tokens from here on */
    embed_clear_error(in);              /* D11: a successful call clears the error */
    if (in->limit.has_limit) bx_limit_disarm(&in->limit);
    in->limit.time_ms = lim->time_ms;
    in->limit.has_limit = lim->time_ms != 0 ? 1 : 0;
    in->limit.dead = 0;
    in->limit.deadline_ns = 0;
    __atomic_store_n(&in->limit.stop, 0, __ATOMIC_RELEASE);
    /* Round 4: memory budget.  0 = automatic default, BX_MEM_UNLIMITED =
       opt out, anything else is a manual byte budget.  The live counter is
       untouched here: set_limits is only allowed before the first load/call,
       and storage handed over while the instance was unlimited is refused
       above, so the counter is still 0 (D9). */
    if (lim->mem_bytes == BX_MEM_UNLIMITED) {
        in->mem.has_limit = 0;
        in->mem.limit = 0;
    } else {
        in->mem.has_limit = 1;
        in->mem.limit = lim->mem_bytes ? lim->mem_bytes : BX_MEM_DEFAULT_BYTES;
    }
    return BX_OK;
}

/* D2: host-configurable default timeout for proc.run() on this instance
   (milliseconds, 0 = no default timeout).  Used when no time limit is active
   or when it is shorter than the remaining time budget; a child that exceeds
   it is killed with its process group and proc.run() raises a catchable
   runtime error.  When the script's own time budget runs out first the
   uncatchable E901 limit error is raised instead.  May be changed between
   calls; refused while the instance is executing on this thread. */
int bloomx_set_proc_timeout(BloomXInstance *in, uint64_t timeout_ms) {
    if (!in) return BX_ERR_ARGUMENT;
    if (in->active > 0)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "bloomx_set_proc_timeout cannot be called while the instance is running");
    in->proc_timeout_ms = timeout_ms;
    return BX_OK;
}

uint64_t bloomx_proc_timeout(const BloomXInstance *in) {
    return in ? in->proc_timeout_ms : 0;
}

/* D1: capability mask.  Must be set before the first load/call and while the
   instance is not running, so the mask the entered instance points at
   (in->caps) can never change under a running script.  Unlike
   bloomx_set_limits this does not touch the scratch table or the error
   slate: nothing has been loaded or called yet. */
int bloomx_set_capabilities(BloomXInstance *in, unsigned caps) {
    if (!in) return BX_ERR_ARGUMENT;
    if (in->active > 0 || in->started)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "bloomx_set_capabilities must be called before the first load or call");
    if (caps & ~(unsigned)BX_CAP_ALL)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0,
                          "unknown capability bit");
    in->caps = caps;
    return BX_OK;
}

unsigned bloomx_capabilities(const BloomXInstance *in) {
    return in ? in->caps : 0;
}

void bloomx_after_fork(void) {
    bx_limit_after_fork();
}

/* ── Host functions: registration and failure ────────────────────────────── */

/* D19: a host function name must be a BloomX identifier ([A-Za-z_][A-Za-z0-9_]*)
   so the script can actually reference it.  Names with spaces, dots, control
   characters or a leading digit are rejected instead of being registered
   under a name no script can write. */
static int embed_host_name_ok(const char *name) {
    unsigned char c = (unsigned char)name[0];
    if (!(isalpha(c) || c == '_')) return 0;
    for (const char *p = name + 1; *p; p++) {
        c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_')) return 0;
    }
    return 1;
}

int bloomx_register(BloomXInstance *in, const char *name, BxHostFn fn, void *userdata) {
    if (!in) return BX_ERR_ARGUMENT;
    if (!name || !name[0]) return embed_arg_fail(in, "function name is NULL or empty");
    if (!embed_host_name_ok(name))
        return embed_arg_fail(in, "function name is not a valid identifier "
                                  "([A-Za-z_][A-Za-z0-9_]*)");
    if (!fn) return embed_arg_fail(in, "host function pointer is NULL");
    embed_clear_error(in);              /* D11: a successful call clears the error */
    embed_scratch_clear(in);            /* entry call: stale tokens from here on */
    BxHostFnObj *h = (BxHostFnObj *)calloc(1, sizeof *h);
    if (!h)
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "out of memory");
    h->name = (char *)malloc(strlen(name) + 1);
    if (!h->name) {
        free(h);
        return embed_fail(in, BX_ERR_ARGUMENT, "E000", 0, 0, "out of memory");
    }
    memcpy(h->name, name, strlen(name) + 1);
    h->magic = BX_HOSTFN_MAGIC;
    h->refs = 1;
    h->fn = fn;
    h->userdata = userdata;
    h->in = in;

    BloomValue fv;
    memset(&fv, 0, sizeof fv);
    fv.type             = VAL_FUNC;
    fv.func.chunk       = NULL;          /* not bytecode: host callback */
    fv.func.body        = NULL;
    fv.func.name        = h->name;       /* lives in the refcounted BxHostFn */
    fv.func.pcount      = 0;             /* no declared arity: the callback */
    fv.func.min_args    = 0;             /* receives whatever the script passes */
    fv.func.param_names = NULL;
    fv.func.closure_env = NULL;
    fv.func.closure_weak = 0;
    fv.func.meta.foreign = h;

    env_set_local(in->env, name, fv);    /* clones → refs 2 (or drops an old one) */
    bx_hostfn_release(h);                /* the env's clone owns it now (refs 1)  */
    /* D9: the env entry was allocated while the instance had no memory
       budget; switching to a limited budget afterwards is refused. */
    if (!in->mem.has_limit) in->mem_stored_unlimited = 1;
    return BX_OK;
}

int bloomx_error(BloomXInstance *in, const char *message) {
    /* D13: a dead instance keeps its recorded limit error (E901 + original
       message); writing an ordinary error here would replace it.  The
       callback's own failure still reaches the script as a normal error
       through the return value of the host function. */
    if (in && !in->limit.dead)
        embed_fail(in, BX_ERR_RUNTIME, "E300", 0, 0, "%s",
                   message ? message : "host error");
    return 1;
}

/* ── Lifecycle and diagnostics ───────────────────────────────────────────── */

/* Live-instance registry.  bloomx_destroy() unlinks the instance under this
   mutex before freeing anything, so destroying the same pointer twice (or a
   pointer that is not a live instance) is a safe no-op instead of a
   use-after-free.  The lock is only taken in create/destroy, never on the
   call path.  Destroying an instance another thread is still using remains a
   host bug, as with any C object. */
static pthread_mutex_t g_live_lock = PTHREAD_MUTEX_INITIALIZER;
static BloomXInstance *g_live_instances = NULL;

BloomXInstance *bloomx_create(const char *stdlib_dir) {
    embed_thread_init();
    BloomXInstance *in = (BloomXInstance *)calloc(1, sizeof *in);
    if (!in) return NULL;
    /* Round 4: every instance starts with the automatic 64 MiB memory
       budget; bloomx_set_limits() can replace it before the first load/call. */
    in->mem.used = 0;
    in->mem.limit = BX_MEM_DEFAULT_BYTES;
    in->mem.has_limit = 1;
    /* D2: proc.run() waits at most BX_PROC_DEFAULT_TIMEOUT_MS by default;
       the host can change it with bloomx_set_proc_timeout(). */
    in->proc_timeout_ms = BX_PROC_DEFAULT_TIMEOUT_MS;
    /* D1: a new instance starts with no capabilities (BX_CAP_NONE); the host
       grants what the script needs with bloomx_set_capabilities() before the
       first load/call. */
    in->caps = BX_CAP_NONE;
    /* P3 S1+S2: empty call-cache hash chains (calloc zeroed them to 0). */
    for (int i = 0; i < BX_CALL_CACHE_BUCKETS; i++) in->call_buckets[i] = -1;
    for (int i = 0; i < BX_CALL_CACHE_MAX; i++) in->call_cache[i].next = -1;
    /* D6: string literals and interned identifier names are owned by the
       instance; enter/leave swap its tables in, destroy frees them. */
    in->ctx.lits.owned  = 1;
    in->ctx.names.owned = 1;
    in->env = env_new(NULL);
    if (!in->env) { free(in); return NULL; }
    env_mark_root(in->env);               /* lives until bloomx_destroy */

    const char *sp = stdlib_dir ? stdlib_dir : getenv("BLOOMX_STDLIB");
    if (sp && *sp) in->ctx.stdlib_path = bx_strdup(sp);

    pthread_mutex_lock(&g_live_lock);
    in->live_next = g_live_instances;
    g_live_instances = in;
    pthread_mutex_unlock(&g_live_lock);
    return in;
}

void bloomx_destroy(BloomXInstance *in) {
    if (!in) return;
    /* Unlink from the live registry first: only the first destroy of a live
       instance proceeds; a repeated destroy is a no-op. */
    pthread_mutex_lock(&g_live_lock);
    BloomXInstance **pp = &g_live_instances;
    while (*pp && *pp != in) pp = &(*pp)->live_next;
    if (!*pp) {
        pthread_mutex_unlock(&g_live_lock);
        return;
    }
    *pp = in->live_next;
    in->live_next = NULL;
    pthread_mutex_unlock(&g_live_lock);

    /* Round 4: free this instance's blocks against its own counter (never a
       caller's), then discard the counter with the instance. */
    BxMemAcct *prev_acct = g_bx_mem_acct;
    g_bx_mem_acct = &in->mem;
    /* Outstanding list/map views and host-built containers die with the
       instance (their blocks are uncharged from this instance's counter). */
    embed_scratch_clear(in);
    free(in->scratch);
    in->scratch = NULL;
    in->scratch_cap = 0;
    /* Cached wrappers hold references to script chunks and argument values. */
    for (int i = 0; i < BX_CALL_CACHE_MAX; i++)
        embed_cache_clear(&in->call_cache[i]);
    /* The FFI callback registry retains cloned callback functions and wrapper
       chunks whose closure env is this instance's root env.  Release it while
       the root env is still alive: bx_vm_ctx_free cannot do it after
       env_force_free without dropping values that point at a freed env. */
    if (in->ctx.ffi_cb) {
        bx_ffi_cb_registry_free(in->ctx.ffi_cb);
        in->ctx.ffi_cb = NULL;
    }
    /* Root env first: it may hold functions that reference modules. */
    if (in->env) env_force_free(in->env);
    bx_vm_ctx_free(&in->ctx);
    free(in->ret_str);
    g_bx_mem_acct = prev_acct;
    free(in);
}

const char *bloomx_last_error(const BloomXInstance *in, int *line, int *col) {
    if (!in) return "";
    if (line) *line = in->last_line;
    if (col)  *col  = in->last_col;
    return in->last_error;
}

const char *bloomx_error_code(const BloomXInstance *in) {
    return in ? in->last_code : "";
}

int bloomx_exit_code(const BloomXInstance *in) {
    return in ? in->exit_code : 0;
}

const char *bloomx_last_abort_site(const BloomXInstance *in) {
    return in ? in->last_abort_site : NULL;
}
