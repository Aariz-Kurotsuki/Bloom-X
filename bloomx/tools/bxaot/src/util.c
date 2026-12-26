/* util.c — small shared helpers: diagnostics and checked allocation.
 *
 * All compiler allocations go through xmalloc/xcalloc/xrealloc and are
 * linked into a list that is released at process exit (atexit), so even
 * error paths that call exit() do not leak.  xfree() unlinks early when
 * the caller is done with a block.
 */
#include "bxaot.h"
#include <stdarg.h>

void die_compile(const char *file, int line, const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "bxaot: %s:%d: error: ", file ? file : "<input>", line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(BXAOT_EXIT_COMPILE);
}

typedef struct Alloc {
    struct Alloc *prev, *next;
} Alloc;
static Alloc *alloc_head;
static int alloc_atexit;

static void oom(void) {
    fprintf(stderr, "bxaot: out of memory\n");
    exit(BXAOT_EXIT_COMPILE);
}

static void free_all(void) {
    Alloc *a = alloc_head;
    while (a) {
        Alloc *next = a->next;
        free(a);
        a = next;
    }
    alloc_head = NULL;
}

static void register_atexit(void) {
    if (!alloc_atexit) {
        atexit(free_all);
        alloc_atexit = 1;
    }
}

void *xmalloc(size_t n) {
    size_t sz = n ? n : 1;
    if (sz > SIZE_MAX - sizeof(Alloc)) oom();
    Alloc *a = malloc(sizeof(Alloc) + sz);
    if (!a) oom();
    a->prev = NULL;
    a->next = alloc_head;
    if (alloc_head) alloc_head->prev = a;
    alloc_head = a;
    register_atexit();
    return a + 1;
}

void *xcalloc(size_t n, size_t sz) {
    if (n && sz > SIZE_MAX / n) oom();
    size_t total = n * sz;
    void *p = xmalloc(total);
    memset(p, 0, total);
    return p;
}

void *xrealloc(void *p, size_t n) {
    if (!p) return xmalloc(n);
    size_t sz = n ? n : 1;
    if (sz > SIZE_MAX - sizeof(Alloc)) oom();
    Alloc *a = ((Alloc *)p) - 1;
    Alloc *q = realloc(a, sizeof(Alloc) + sz);
    if (!q) oom();
    if (q != a) {
        if (q->prev) q->prev->next = q; else alloc_head = q;
        if (q->next) q->next->prev = q;
    }
    return q + 1;
}

void xfree(void *p) {
    if (!p) return;
    Alloc *a = ((Alloc *)p) - 1;
    if (a->prev) a->prev->next = a->next; else alloc_head = a->next;
    if (a->next) a->next->prev = a->prev;
    free(a);
}

char *xstrdup(const char *s) {
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

char *xstrndup(const char *s, size_t n) {
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

const char *type_name(Type t) {
    switch (t) {
        case TY_INT: return "int";
        case TY_BOOL: return "bool";
        case TY_STR: return "str";
        case TY_LIST: return "list";
        case TY_VOID: return "void";
    }
    return "?";
}
