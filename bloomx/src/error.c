/*
 * bloomx/error.c
 * Rust-style error reporting with source snippets and caret indicators.
 */

#include "error.h"
#include "limit.h"
#include "lexer.h"
#include "vm.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

/* Thread-local: see bx_tls.h.  The embedding layer copies the error text
   into the instance before it leaves the call, so a host never reads another
   thread's error. */
BX_TLS jmp_buf g_bx_err_jmp;
BX_TLS jmp_buf *g_bx_try_jmps = NULL;
BX_TLS int      g_bx_try_depth = -1;
BX_TLS int      g_bx_error_print_suppress = 0;
BX_TLS char     g_bx_last_error[512] = {0};
BX_TLS int      g_bx_last_error_line = 0;
BX_TLS int      g_bx_last_error_col  = 0;
BX_TLS char     g_bx_last_error_code[16] = {0};
BX_TLS int     g_bx_had_error = 0;
BX_TLS Lexer  *g_last_lexer   = NULL;
BX_TLS int     g_bx_exit_code = 0;
/* Round 4, item F (see error.h): opcode cleanup guard that caught the last
   memory-limit abort on this thread, or NULL. */
BX_TLS const char *g_bx_abort_site = NULL;
/* Memory-accounting target of the instance entered on this thread (limit.h).
   NULL for the CLI and outside embed entries. */
BX_TLS BxMemAcct *g_bx_mem_acct = NULL;
/* Non-zero while a host-side call (bloomx_set) charges an instance without
   running its script: a memory-budget miss is then an ordinary catchable
   error for that call instead of an uncatchable execution limit. */
BX_TLS int g_bx_mem_soft = 0;

static BX_TLS ErrorGuard *g_err_guard_top = NULL;
/* Set when the pending error is an instance time limit (E901).  Such an error
   must not be caught by a script try/catch (an ErrorGuard pushed with
   error_guard_push_try): error_dispatch() skips those guards and jumps to the
   innermost cleanup / entry guard.  Cleanup guards finish their epilogue and
   call error_rethrow(), which repeats the skip until the host entry guard
   (or the top-level setjmp) receives the error. */
static BX_TLS int g_bx_error_uncatchable = 0;

static void error_dispatch(void);

void error_clear_uncatchable(void) {
    g_bx_error_uncatchable = 0;
}

int error_uncatchable_take(void) {
    int v = g_bx_error_uncatchable;
    g_bx_error_uncatchable = 0;
    return v;
}

void error_uncatchable_restore(int v) {
    g_bx_error_uncatchable = v ? 1 : 0;
}

void error_rethrow_uncatchable(void) {
    g_bx_error_uncatchable = 1;
    error_dispatch();
}

void error_guard_push(ErrorGuard *g) {
    if (!g) return;
    g->is_try = 0;
    g->prev = g_err_guard_top;
    g_err_guard_top = g;
}

void error_guard_push_try(ErrorGuard *g) {
    if (!g) return;
    g->is_try = 1;
    g->prev = g_err_guard_top;
    g_err_guard_top = g;
}

void error_guard_pop(ErrorGuard *g) {
    if (!g) return;
    if (g_err_guard_top == g) {
        g_err_guard_top = (g->prev == g) ? NULL : g->prev;
        return;
    }
    for (ErrorGuard **pp = &g_err_guard_top; *pp; pp = &(*pp)->prev) {
        if (*pp == g) {
            *pp = (g->prev == g) ? NULL : g->prev;
            return;
        }
    }
}

/* ─── Checked allocation helpers ──────────────────────────────────────────── */

/* Resolve the per-allocation-request ceiling once per process.  The default
   is BX_MAX_ALLOC_BYTES (512 MB); BLOOMX_MAX_ALLOC_MB overrides it when it is
   a plain integer in 1..65536.  Unset, malformed or out-of-range values keep
   the default.  This caps one malloc/calloc/realloc request, not the total
   memory a program may use.  str.repeat() has its own fixed 64 MB ceiling
   (BX_STR_REPEAT_MAX_BYTES). */
static BX_TLS size_t g_max_alloc_bytes = 0;   /* per-thread lazy resolve (TSan-clean; env is process-wide) */
size_t bx_max_alloc_bytes(void) {
    if (g_max_alloc_bytes == 0) {
        size_t v = (size_t)BX_MAX_ALLOC_BYTES;
        const char *s = getenv("BLOOMX_MAX_ALLOC_MB");
        if (s && *s) {
            char *end = NULL;
            errno = 0;
            long mb = strtol(s, &end, 10);
            if (errno == 0 && end && *end == '\0' && mb >= 1 && mb <= 65536)
                v = (size_t)mb * 1024u * 1024u;
        }
        g_max_alloc_bytes = v;
    }
    return g_max_alloc_bytes;
}

static BX_NORETURN void bx_alloc_fail(size_t n, const char *what) {
    size_t limit = bx_max_alloc_bytes();
    if (n > limit) {
        error_runtime(NULL, 0, 0,
            "memory request too large in %s(): %zu bytes (limit is %zu MB)",
            what, n, limit / (1024u * 1024u));
    }
    error_runtime(NULL, 0, 0,
        "out of memory in %s(): could not allocate %zu bytes", what, n);
}

/* ─── Per-instance memory accounting (round 4, item 2) ──────────────────────
 *
 * Every block handed out by bx_malloc/bx_calloc/bx_realloc/bx_strdup starts
 * with a 16-byte BxAllocHdr (size + magic + flags) right before the pointer
 * the caller sees.  bx_free() reads it back, subtracts the block's size from
 * the entered instance's counter (when it was charged there), and frees the
 * real base.  The block must therefore always be released with bx_free(),
 * never with plain free().
 *
 * Charging rule: a block is charged only when an embedded instance is
 * entered on this thread when it is allocated (g_bx_mem_acct != NULL).  The
 * CLI and host-side setup never enter an instance, so they pay only the
 * header, never a check.  A block is uncharged only if it was charged and
 * the accounting pointer is non-NULL at free time; bx_realloc keeps the
 * charged flag across the move and adjusts by the size delta.  A block that
 * was never charged (created before any entry) is not charged later when it
 * is resized: the new block is charged at its full size.
 *
 * When the budget would be crossed the uncatchable E901 error is raised
 * BEFORE the allocation happens (the old block, if any, is still intact and
 * still accounted), and the embed layer marks the instance dead exactly as
 * for the time limit.
 */

#define BX_ALLOC_MAGIC   0xB10A11C5u
#define BX_ALLOC_CHARGED 1u

typedef union BxAllocHdr {
    struct {
        size_t   size;      /* requested bytes (the amount charged)       */
        uint32_t magic;     /* BX_ALLOC_MAGIC                             */
        uint32_t flags;     /* BX_ALLOC_CHARGED when charged to an inst.  */
    } h;
    long double _align;     /* 16-byte alignment for the payload          */
} BxAllocHdr;

static void error_dispatch(void);

/* Would charging `add` (after uncharging `sub`) cross the entered instance's
   budget?  `sub` is clamped so a stale counter can never underflow. */
static int bx_mem_over(const BxMemAcct *a, size_t sub, size_t add) {
    uint64_t base = a->used;
    if (sub && base >= (uint64_t)sub) base -= (uint64_t)sub;
    else if (sub) base = 0;
    return a->has_limit && ((uint64_t)add > a->limit ||
                            base > a->limit - (uint64_t)add);
}

static BX_NORETURN void bx_mem_limit_hit(const BxMemAcct *a) {
    char msg[128];
    snprintf(msg, sizeof msg, "memory limit exceeded (%llu bytes)",
             (unsigned long long)a->limit);
    g_bx_had_error = 1;
    snprintf(g_bx_last_error, sizeof(g_bx_last_error), "%s", msg);
    g_bx_last_error_line = 0;
    g_bx_last_error_col  = 0;
    snprintf(g_bx_last_error_code, sizeof(g_bx_last_error_code), "%s",
             BX_LIMIT_ERROR_CODE);
    /* Same contract as error_limit(): uncatchable, unwinds to the nearest
       cleanup/entry guard (script try/catch frames are skipped).  Only in
       "soft" mode (host-side bloomx_set outside any script of that instance)
       is the error catchable by the API call that caused it; the instance is
       not marked dead in that case. */
    g_bx_error_uncatchable = g_bx_mem_soft ? 0 : 1;
    error_dispatch();
}

/* Shared allocator core: `zero` uses calloc so large list/map arrays still
   come from fresh zero pages.  The memory-limit check runs before anything is
   allocated, so a limit error leaves no half-built block behind. */
static void *bx_alloc_block(size_t n, int zero, const char *what) {
    size_t limit = bx_max_alloc_bytes();
    if (n > limit) bx_alloc_fail(n, what);
    BxMemAcct *a = g_bx_mem_acct;
    if (a && bx_mem_over(a, 0, n)) bx_mem_limit_hit(a);
    BxAllocHdr *h = zero
        ? (BxAllocHdr *)calloc(1, sizeof *h + (n ? n : 1))
        : (BxAllocHdr *)malloc(sizeof *h + (n ? n : 1));
    if (!h) bx_alloc_fail(n, what);
    h->h.size = n;
    h->h.magic = BX_ALLOC_MAGIC;
    if (a) {
        h->h.flags = BX_ALLOC_CHARGED;
        a->used = (a->used > UINT64_MAX - n) ? UINT64_MAX : a->used + n;
    } else {
        h->h.flags = 0;
    }
    return (void *)(h + 1);
}

void *bx_malloc(size_t n) {
    return bx_alloc_block(n, 0, "malloc");
}

void *bx_calloc(size_t n, size_t size) {
    size_t limit = bx_max_alloc_bytes();
    if (n != 0 && size > limit / n)
        bx_alloc_fail(limit + 1u, "calloc");
    size_t total = n * size;
    if (total > limit) bx_alloc_fail(total, "calloc");
    return bx_alloc_block(total, 1, "calloc");
}

void *bx_realloc(void *ptr, size_t n) {
    if (n > bx_max_alloc_bytes()) bx_alloc_fail(n, "realloc");
    BxMemAcct *a = g_bx_mem_acct;
    BxAllocHdr *oh = ptr ? (((BxAllocHdr *)ptr) - 1) : NULL;
    size_t old = 0;
    int was_charged = 0;
    if (oh) {
        if (oh->h.magic != BX_ALLOC_MAGIC)
            error_runtime(NULL, 0, 0,
                "internal error: bx_realloc of a block not allocated by BloomX");
        old = oh->h.size;
        was_charged = (oh->h.flags & BX_ALLOC_CHARGED) != 0;
    }
    /* Limit check first: if it fires, the old block is still intact and its
       charge is unchanged (the instance is dead either way). */
    if (a && bx_mem_over(a, was_charged ? old : 0, n)) bx_mem_limit_hit(a);
    BxAllocHdr *nh = (BxAllocHdr *)realloc(oh, sizeof *nh + (n ? n : 1));
    if (!nh) bx_alloc_fail(n, "realloc");   /* old block and charge intact */
    nh->h.size = n;
    nh->h.magic = BX_ALLOC_MAGIC;
    if (a) {
        uint64_t base = a->used;
        if (was_charged) base = base >= (uint64_t)old ? base - (uint64_t)old : 0;
        nh->h.flags = BX_ALLOC_CHARGED;
        a->used = (base > UINT64_MAX - n) ? UINT64_MAX : base + n;
    } else {
        nh->h.flags = 0;
    }
    return (void *)(nh + 1);
}

char *bx_strdup(const char *s) {
    size_t len = strlen(s);
    char *p = (char *)bx_malloc(len + 1);
    memcpy(p, s, len + 1);
    return p;
}

void bx_free(void *ptr) {
    if (!ptr) return;
    BxAllocHdr *h = ((BxAllocHdr *)ptr) - 1;
    if (h->h.magic != BX_ALLOC_MAGIC)
        error_runtime(NULL, 0, 0,
            "internal error: bx_free of a block not allocated by BloomX");
    BxMemAcct *a = g_bx_mem_acct;
    if (a && (h->h.flags & BX_ALLOC_CHARGED)) {
        size_t sz = h->h.size;
        a->used = a->used >= (uint64_t)sz ? a->used - (uint64_t)sz : 0;
    }
    h->h.magic = 0;         /* catch double frees in debuggers / ASan */
    free(h);
}

static BX_NORETURN void error_dispatch(void) {
    if (g_bx_error_uncatchable) {
        /* Uncatchable (instance time limit): unlink script try/catch guards
           above the innermost cleanup/entry guard and jump there directly.
           The abandoned try guards are never resumed; vm_run's guard releases
           the frames/environments/stack they were protecting. */
        while (g_err_guard_top && g_err_guard_top->is_try) {
            ErrorGuard *t = g_err_guard_top;
            g_err_guard_top = (t->prev == t) ? NULL : t->prev;
        }
        if (g_err_guard_top)
            longjmp(g_err_guard_top->jmp, 1);
        longjmp(g_bx_err_jmp, 1);
    }
    if (g_err_guard_top)
        longjmp(g_err_guard_top->jmp, 1);
    if (g_bx_try_depth >= 0 && g_bx_try_jmps)
        longjmp(g_bx_try_jmps[g_bx_try_depth], 1);
    longjmp(g_bx_err_jmp, 1);
}

void error_rethrow(void) {
    error_dispatch();
}

/* ANSI colour codes */
#define RED    "\033[1;31m"
#define YELLOW "\033[1;33m"
#define BOLD   "\033[1m"
#define DIM    "\033[2m"
#define RESET  "\033[0m"

static void print_source_line(VM *vm, int line, int col) {
    /* Try VM source lines first (for runtime errors) */
    if (vm && vm->source_lines && line >= 1 && line <= vm->source_line_count) {
        const char *src_line = vm->source_lines[line - 1];
        if (src_line) {
            fprintf(stderr, DIM " %4d | " RESET "%s\n", line, src_line);
            fprintf(stderr, DIM "      | " RESET );

            int pad = (col > 1) ? col - 1 : 0;
            for (int i = 0; i < pad; i++)
                fprintf(stderr, "%c", (src_line[i] == '\t') ? '\t' : ' ');
            fprintf(stderr, RED "^" RESET "\n");
            return;
        }
    }

    /* Fallback to lexer (for compile-time errors) */
    if (!g_last_lexer || line < 1) return;
    char *src_line = lexer_get_line(g_last_lexer, line);
    if (!src_line) return;

    fprintf(stderr, DIM " %4d | " RESET "%s\n", line, src_line);
    fprintf(stderr, DIM "      | " RESET );

    int pad = (col > 1) ? col - 1 : 0;
    for (int i = 0; i < pad; i++)
        fprintf(stderr, "%c", (src_line[i] == '\t') ? '\t' : ' ');
    fprintf(stderr, RED "^" RESET "\n");

    free(src_line);
}

static BX_NORETURN void do_error_msg(VM *vm, const char *stage, const char *code,
                         int line, int col,
                         const char *hint, const char *msg) {
    g_bx_had_error = 1;
    strncpy(g_bx_last_error, msg, sizeof(g_bx_last_error) - 1);
    g_bx_last_error[sizeof(g_bx_last_error) - 1] = '\0';
    g_bx_last_error_line = line;
    g_bx_last_error_col  = col;
    strncpy(g_bx_last_error_code, code, sizeof(g_bx_last_error_code) - 1);
    g_bx_last_error_code[sizeof(g_bx_last_error_code) - 1] = '\0';

    /* If inside a try frame, skip printing — the error will be caught and
       made available to the catch block as a value. */
    if (!g_bx_error_print_suppress && !(g_bx_try_depth >= 0 && g_bx_try_jmps)) {
        fprintf(stderr, RED BOLD "error[%s]" RESET BOLD " %s" RESET "\n", code, msg);
        fprintf(stderr, DIM "  --> " RESET "%s:%d:%d\n", stage, line, col > 0 ? col : 1);
        fprintf(stderr, DIM "      |\n" RESET);
        print_source_line(vm, line, col);
        fprintf(stderr, DIM "      |\n" RESET);
        if (hint)
            fprintf(stderr, YELLOW "      = hint: " RESET "%s\n", hint);
        fprintf(stderr, "\n");
    }
    error_dispatch();
}

static BX_NORETURN void do_error(VM *vm, const char *stage, const char *code,
                     int line, int col,
                     const char *hint,
                     const char *fmt, va_list ap) {
    char msg[512];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    do_error_msg(vm, stage, code, line, col, hint, msg);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void error_lexer(int line, int col, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    do_error(NULL, "lexer", "E001", line, col, NULL, fmt, ap);
    va_end(ap);
}

void error_parser(int line, int col, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    do_error(NULL, "parser", "E100", line, col, NULL, fmt, ap);
    va_end(ap);
}

void error_compile(int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    do_error_msg(NULL, "compiler", "E200", line, col, NULL, msg);
}

void error_compile_note(int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (g_bx_error_print_suppress || (g_bx_try_depth >= 0 && g_bx_try_jmps))
        return;
    fprintf(stderr, RED BOLD "error[E200]" RESET BOLD " %s" RESET "\n", msg);
    fprintf(stderr, DIM "  --> " RESET "compiler:%d:%d\n", line, col > 0 ? col : 1);
    fprintf(stderr, DIM "      |\n" RESET);
    print_source_line(NULL, line, col);
    fprintf(stderr, DIM "      |\n" RESET);
    fprintf(stderr, "\n");
}

void error_exit_signal(VM *vm, int line, int col, int code) {
    g_bx_exit_code = code;
    do_error_msg(vm, "runtime", BX_EXIT_ERROR_CODE, line, col, NULL,
                 "script requested exit");
}

void error_limit(VM *vm, int line, int col, uint64_t time_ms) {
    char msg[128];
    snprintf(msg, sizeof msg, "execution time limit exceeded (%llu ms)",
             (unsigned long long)time_ms);
    g_bx_had_error = 1;
    snprintf(g_bx_last_error, sizeof(g_bx_last_error), "%s", msg);
    g_bx_last_error_line = line;
    g_bx_last_error_col  = col;
    snprintf(g_bx_last_error_code, sizeof(g_bx_last_error_code), "%s",
             BX_LIMIT_ERROR_CODE);
    (void)vm;
    /* Uncatchable: error_dispatch() skips script try/catch guards (marked with
       error_guard_push_try) and unwinds to the nearest cleanup/entry guard.
       The embedding entry points always push one; the CLI never raises this
       error (it has no limits). */
    g_bx_error_uncatchable = 1;
    error_dispatch();
}

void bx_limit_exceeded(VM *vm, int line, int col) {
    const BxLimitBlock *b = (const BxLimitBlock *)(uintptr_t)g_bx_limit_flag;
    error_limit(vm, line, col, b ? b->time_ms : 0);
}

void error_runtime(VM *vm, int line, int col, const char *fmt, ...) {
    char msg[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    const char *hint = NULL;
    if (strstr(msg, "undefined variable"))
        hint = "check spelling, or define the variable before this line";
    if (strstr(msg, "not a function"))
        hint = "only values defined with 'func' can be called";
    if (strstr(msg, "index out of range"))
        hint = "list indices start at 0 — check list.len() first";
    if (strstr(msg, "type"))
        hint = "use type(x) to inspect a value before operating on it";

    do_error_msg(vm, "runtime", "E300", line, col, hint, msg);
}
