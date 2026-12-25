/*
 * bloomx/jit/jit_mem.c — W^X code buffer and native-offset line map.
 *
 * Pages are created RW (never RWX).  jitbuf_finalize() switches them to RX
 * before generated code runs; jitbuf_set_writable() toggles protection for
 * late patching.  If mmap/mprotect is blocked the functions fail cleanly and
 * the caller can fall back to the bytecode VM.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../bx_tls.h"
#include "jit.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

struct JitBuf {
    unsigned char *base;
    size_t         capacity;
    size_t         len;
    int            executable;     /* 1 = pages are RX, 0 = RW */

    struct { size_t off; int line; } lines[JIT_LINE_MAX];
    int line_count;
};

static size_t page_size(void) {
    static BX_TLS size_t ps = 0;   /* per-thread cache (TSan-clean; see bx_tls.h) */
    if (ps == 0) {
        long v = sysconf(_SC_PAGESIZE);
        ps = (v > 0) ? (size_t)v : 4096u;
    }
    return ps;
}

static size_t align_up(size_t n, size_t a) {
    if (a == 0 || n > SIZE_MAX - (a - 1u)) return 0;   /* overflow -> caller fails */
    return ((n + a - 1u) / a) * a;
}

static void *map_pages(size_t bytes, int prot) {
    void *p = mmap(NULL, bytes, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}

JitBuf *jitbuf_new(size_t capacity) {
    size_t ps = page_size();
    if (capacity < 64u) capacity = 64u;
    capacity = align_up(capacity, ps);
    if (capacity == 0) return NULL;

    void *mem = map_pages(capacity, PROT_READ | PROT_WRITE);
    if (!mem) return NULL;

    JitBuf *b = (JitBuf *)calloc(1, sizeof(JitBuf));
    if (!b) {
        munmap(mem, capacity);
        return NULL;
    }
    b->base = (unsigned char *)mem;
    b->capacity = capacity;
    b->len = 0;
    b->executable = 0;
    b->line_count = 0;
    return b;
}

void jitbuf_free(JitBuf *b) {
    if (!b) return;
    if (b->base) munmap(b->base, b->capacity);
    free(b);
}

unsigned char *jitbuf_data(JitBuf *b)       { return b ? b->base : NULL; }
size_t         jitbuf_len(JitBuf *b)        { return b ? b->len : 0; }
size_t         jitbuf_capacity(JitBuf *b)   { return b ? b->capacity : 0; }
int            jitbuf_is_executable(const JitBuf *b) { return b ? b->executable : 0; }

/* Grow the mapping, keeping contents and the current protection state.
 *
 * WARNING: this moves the buffer (new mmap, copy, munmap old, new b->base).
 * Any in-buffer displacement or absolute address computed at emission time
 * before this call is stale afterwards.  Read docs/JIT_CODE_MEMORY_MODEL.md
 * before embedding addresses into generated code: embed movabs for targets
 * outside the buffer, or resolve in-buffer fixups at jitbuf_finalize. */

static int jitbuf_grow(JitBuf *b, size_t need) {
    size_t ps = page_size();
    size_t newcap = b->capacity ? b->capacity : ps;
    if (need > SIZE_MAX / 2) return 0;   /* unrepresentable mapping size */
    while (newcap < need) {
        if (newcap > SIZE_MAX / 2) return 0;   /* doubling would wrap to 0 */
        newcap *= 2;
    }
    newcap = align_up(newcap, ps);
    if (newcap < need) return 0;

    int was_exec = b->executable;
    if (was_exec && mprotect(b->base, b->capacity, PROT_READ | PROT_WRITE) != 0)
        return 0;

    void *mem = map_pages(newcap, PROT_READ | PROT_WRITE);
    if (!mem) {
        if (was_exec) mprotect(b->base, b->capacity, PROT_READ | PROT_EXEC);
        return 0;
    }
    if (b->len > 0) memcpy(mem, b->base, b->len);
    munmap(b->base, b->capacity);

    b->base = (unsigned char *)mem;
    b->capacity = newcap;
    b->executable = 0;

    if (was_exec) {
        if (mprotect(b->base, b->capacity, PROT_READ | PROT_EXEC) != 0)
            return 0;
        b->executable = 1;
    }
    return 1;
}

unsigned char *jitbuf_append(JitBuf *b, const void *src, size_t n) {
    if (!b) return NULL;
    if (n > SIZE_MAX - b->len) return NULL;   /* len + n would wrap */
    size_t need = b->len + n;
    if (need > b->capacity && !jitbuf_grow(b, need)) return NULL;
    if (b->executable && mprotect(b->base, b->capacity, PROT_READ | PROT_WRITE) != 0)
        return NULL;
    b->executable = 0;
    unsigned char *at = b->base + b->len;
    if (n > 0 && src) memcpy(at, src, n);
    b->len += n;
    return at;
}

int jitbuf_write(JitBuf *b, size_t off, const void *src, size_t n) {
    if (!b || !src || off > b->len || n > b->len - off) return 0;
    if (b->executable && mprotect(b->base, b->capacity, PROT_READ | PROT_WRITE) != 0)
        return 0;
    b->executable = 0;
    memcpy(b->base + off, src, n);
    return 1;
}

/* Item 9c tuning: drop bytes from the end of a still-writable buffer (used
   to cancel a jump whose target label is bound immediately afterwards).
   Line-map entries past the new end are dropped too. */
int jitbuf_truncate(JitBuf *b, size_t len) {
    if (!b || len > b->len) return 0;
    if (b->executable) return 0;
    b->len = len;
    while (b->line_count > 0 && b->lines[b->line_count - 1].off > len)
        b->line_count--;
    return 1;
}

void *jitbuf_finalize(JitBuf *b) {
    if (!b || !b->base) return NULL;
    if (mprotect(b->base, b->capacity, PROT_READ | PROT_EXEC) != 0) return NULL;
    b->executable = 1;
    __builtin___clear_cache((char *)b->base, (char *)b->base + b->len);
    return (void *)b->base;
}

int jitbuf_set_writable(JitBuf *b, int writable) {
    if (!b || !b->base) return 0;
    int prot = writable ? (PROT_READ | PROT_WRITE) : (PROT_READ | PROT_EXEC);
    if (mprotect(b->base, b->capacity, prot) != 0) return 0;
    b->executable = writable ? 0 : 1;
    return 1;
}

/* ── Line map ──────────────────────────────────────────────────────────────── */

void jitbuf_add_line(JitBuf *b, size_t native_off, int line) {
    if (!b || b->line_count >= JIT_LINE_MAX) return;
    /* Keep the table sorted by native offset; callers usually append in
       order, so the common case is a single tail insert. */
    int i = b->line_count;
    while (i > 0 && b->lines[i - 1].off > native_off) {
        b->lines[i] = b->lines[i - 1];
        i--;
    }
    b->lines[i].off = native_off;
    b->lines[i].line = line;
    b->line_count++;
}

int jitbuf_line_for(const JitBuf *b, size_t native_off) {
    if (!b || b->line_count == 0) return -1;
    int lo = 0, hi = b->line_count - 1, best = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (b->lines[mid].off <= native_off) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return (best >= 0) ? b->lines[best].line : -1;
}
