/* ffi.c — BloomX FFI Stage 1 (libm proof of concept).
 *
 * Model: typed declarations, copy-in / copy-out, no pointers in either
 * direction.  See ffi.h and docs/FFI_STAGE1.md.
 *
 * Loading happens when the declaration block executes (i.e. when a bridge
 * file is resonated), so a missing library or symbol is an ordinary catchable
 * BloomX runtime error at that point.  Calls go through OP_CALL's normal
 * arity check first; argument types are checked here at the FFI boundary
 * (BloomX's own function calls are dynamically typed and do not check the
 * declared parameter types).  A mismatched C library call lies outside what
 * BloomX can protect against in this stage.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bx_tls.h"
#include "tls_cleanup.h"   /* bx_immortal_add: callback tombstones */
#include "ffi.h"
#include "error.h"
#include "value.h"
#include "vm.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/mman.h>
#include <pthread.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

typedef struct FfiStructField {
    char       name[24];
    const char *key_interned; /* immortal copy for map keys (str_intern) */
    uint8_t    type;        /* scalar FfiType: int32/int64/float32/float64/bool */
    uint16_t   offset;      /* natural C layout offset inside the struct */
    uint32_t   name_hash;   /* map_key_hash(name), computed once at bind */
} FfiStructField;

typedef struct FfiStruct {
    char            name[32];
    int             nfields;
    FfiStructField  fields[FFI_MAX_FIELDS];
    int             size;
    int             align;
    int             neight;        /* eightbytes needed (1..2 for by-value) */
    uint8_t         eight[2];      /* 0 = INTEGER, 1 = SSE per eightbyte */
} FfiStruct;

typedef struct FfiCallback {
    char    name[32];
    int     argc;
    uint8_t arg_types[FFI_MAX_ARGS];
    uint8_t ret_type;
    /* Last resolved callback function for this declared callback type.
       Callback slots are never freed, and a slot's fn clone keeps its chunk
       and closure env alive, so (chunk, env) identifies a stable stub. */
    void   *last_stub;
    void   *last_chunk;
    void   *last_env;
} FfiCallback;

typedef struct FfiFunc {
    int       refs;
    void     *handle;       /* dlopen handle */
    void     *sym;          /* dlsym address */
    int    *(*errno_loc)(void); /* __errno_location resolved through handle,
                                   NULL if the library exposes none */
    int    *errno_cell;      /* main-thread errno cell (errno_loc() or &errno),
                                resolved once at bind time; BloomX is
                                single-threaded so the address is stable */
    char     *name;         /* declared function name (also func.name) */
    char     *lib;          /* library path as declared */
    char    **param_names;  /* owned "arg1".."argN" names (also func.param_names) */
    int       argc;
    uint8_t   arg_types[FFI_MAX_ARGS];
    uint8_t   arg_flags[FFI_MAX_ARGS];  /* Gate 3a: FFI_ARG_OUT / FFI_ARG_CONSUMES / FFI_ARG_IN */
    uint8_t   ret_type;
    int         nstructs;
    FfiStruct   structs[FFI_MAX_STRUCTS];
    int         ncallbacks;
    FfiCallback callbacks[FFI_MAX_CALLBACKS];
} FfiFunc;

/* Forward declarations for the callback runtime (defined later in this file). */
static void *ffi_callback_resolve(FfiFunc *f, int cb_type, BloomValue *fn,
                                  VM *vm, int line, int col);
static void  ffi_callback_clear_error(void);
static int   ffi_callback_take_error(char *buf, size_t cap, int *fatal);
/* F5: message captured by ffi_jit_call (status 3) for the JIT cold block. */
static BX_TLS char ffi_jit_cb_err[512];
__attribute__((used, noinline))
void bx_ffi_callback_dispatch(void *slot_hdr, const uint64_t *gpr,
                              const double *xmm, uint64_t *out_rax,
                              double *out_xmm0);

/* Indexed by FfiType: keep this order in sync with the enum in ffi.h. */
static const char *const FFI_TYPE_NAMES[] = {
    "int32", "int64", "float32", "float64", "bool", "str", "handle", "none"
};

static int ffi_type_lookup(const char *name, size_t len) {
    for (int i = 0; i < (int)(sizeof(FFI_TYPE_NAMES) / sizeof(FFI_TYPE_NAMES[0])); i++) {
        size_t n = strlen(FFI_TYPE_NAMES[i]);
        if (n == len && memcmp(FFI_TYPE_NAMES[i], name, len) == 0) return i;
    }
    return -1;
}

int ffi_type_allowed(const char *name, int is_return) {
    if (!name) return 0;
    int t = ffi_type_lookup(name, strlen(name));
    if (t < 0) return 0;
    /* none is a return type (C void) only; str and handle are allowed both ways. */
    if (t == FFI_NONE && !is_return) return 0;
    return 1;
}

/* Gate 3a: parameter type text -> base type + flags.  See ffi.h. */
int ffi_param_parse(const char *text, int *type_out, int *flags_out) {
    if (type_out) *type_out = -1;
    if (flags_out) *flags_out = 0;
    if (!text) return 3;
    char words[3][24];
    int nw = 0;
    const char *p = text;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);
        if (len == 0 || len >= sizeof(words[0]) || nw >= 3) return 3;
        memcpy(words[nw], start, len);
        words[nw][len] = '\0';
        nw++;
    }
    if (nw == 0) return 3;
    int flags = 0;
    const char *base = NULL;
    if (nw == 1) {
        base = words[0];
    } else if (nw == 2) {
        if (strcmp(words[0], "out") == 0) { flags = FFI_ARG_OUT; base = words[1]; }
        else if (strcmp(words[0], "in") == 0) { flags = FFI_ARG_IN; base = words[1]; }
        else if (strcmp(words[1], "consumes") == 0) { flags = FFI_ARG_CONSUMES; base = words[0]; }
        else return 3;
    } else if (nw == 3 && strcmp(words[0], "out") == 0 &&
               strcmp(words[2], "consumes") == 0) {
        flags = FFI_ARG_OUT | FFI_ARG_CONSUMES;
        base = words[1];
    } else if (nw == 3 && strcmp(words[0], "in") == 0) {
        /* `in T consumes` is not a valid mode combination. */
        return 4;
    } else {
        return 3;
    }
    int t = -1;
    for (int i = 0; i < (int)(sizeof(FFI_TYPE_NAMES) / sizeof(FFI_TYPE_NAMES[0])); i++) {
        if (strcmp(FFI_TYPE_NAMES[i], base) == 0) { t = i; break; }
    }
    if (t < 0 || t == FFI_NONE) return 3;
    if ((flags & FFI_ARG_CONSUMES) && (t != FFI_HANDLE || (flags & FFI_ARG_OUT))) return 2;
    if ((flags & FFI_ARG_OUT) && t == FFI_STR) return 1;
    if (flags & FFI_ARG_IN) {
        if (t != FFI_INT32 && t != FFI_INT64 && t != FFI_FLOAT32 && t != FFI_FLOAT64)
            return 4;
        if (flags & (FFI_ARG_OUT | FFI_ARG_CONSUMES)) return 4;
    }
    if (type_out) *type_out = t;
    if (flags_out) *flags_out = flags;
    return 0;
}

/* ─── x86-64 SysV call trampoline ───────────────────────────────────────────
 *
 * void bx_ffi_call_x64(void *fn, const uint64_t *gpr, const uint64_t *xmm,
 *                      uint32_t single_mask, uint64_t *out_rax,
 *                      double *out_xmm0);
 *
 * fn goes in r10; gpr holds the next six integer-class slots (rdi, rsi, rdx,
 * rcx, r8, r9); xmm holds eight slots loaded into xmm0..xmm7 (movss when the
 * matching single_mask bit is set, else movsd).  The FfiCallResult* (r8) is
 * saved in r12; after the call rax/rdx/xmm0/xmm1 are stored there.
 * Stack alignment: push rbp/r12/r13 from an entry rsp%16==8 gives rsp%16==0
 * right before the call.  Gate 3b uses rdx and xmm1 for two-eightbyte struct
 * returns; scalar callers simply ignore those fields.
 */
#if defined(__x86_64__) && !defined(_WIN32)
__asm__(
    ".text\n"
    ".globl bx_ffi_call_x64\n"
    ".type bx_ffi_call_x64, @function\n"
    "bx_ffi_call_x64:\n"
    "  pushq %rbp\n"
    "  movq %rsp, %rbp\n"
    "  pushq %r12\n"
    "  pushq %r13\n"
    "  movq %r8, %r12\n"
    "  movq %rdi, %r10\n"
    "  movq %rsi, %r11\n"
    /* rdx = xmm array, rcx = single mask (bit 31 = any XMM arg live) */
    "  testl $0x80000000, %ecx\n  jnz 5f\n  jmp 90f\n5:\n"
    "  testl $1, %ecx\n  jz 10f\n  movss 0(%rdx), %xmm0\n  jmp 11f\n10:\n  movsd 0(%rdx), %xmm0\n11:\n"
    "  testl $2, %ecx\n  jz 20f\n  movss 8(%rdx), %xmm1\n  jmp 21f\n20:\n  movsd 8(%rdx), %xmm1\n21:\n"
    "  testl $4, %ecx\n  jz 30f\n  movss 16(%rdx), %xmm2\n  jmp 31f\n30:\n  movsd 16(%rdx), %xmm2\n31:\n"
    "  testl $8, %ecx\n  jz 40f\n  movss 24(%rdx), %xmm3\n  jmp 41f\n40:\n  movsd 24(%rdx), %xmm3\n41:\n"
    "  testl $16, %ecx\n  jz 50f\n  movss 32(%rdx), %xmm4\n  jmp 51f\n50:\n  movsd 32(%rdx), %xmm4\n51:\n"
    "  testl $32, %ecx\n  jz 60f\n  movss 40(%rdx), %xmm5\n  jmp 61f\n60:\n  movsd 40(%rdx), %xmm5\n61:\n"
    "  testl $64, %ecx\n  jz 70f\n  movss 48(%rdx), %xmm6\n  jmp 71f\n70:\n  movsd 48(%rdx), %xmm6\n71:\n"
    "  testl $128, %ecx\n  jz 80f\n  movss 56(%rdx), %xmm7\n  jmp 81f\n80:\n  movsd 56(%rdx), %xmm7\n81:\n"
    "90:\n"
    "  movq 0(%r11), %rdi\n"
    "  movq 8(%r11), %rsi\n"
    "  movq 16(%r11), %rdx\n"
    "  movq 24(%r11), %rcx\n"
    "  movq 32(%r11), %r8\n"
    "  movq 40(%r11), %r9\n"
    "  call *%r10\n"
    "  movq %rax, 0(%r12)\n"
    "  movq %rdx, 8(%r12)\n"
    "  movsd %xmm0, 16(%r12)\n"
    "  movsd %xmm1, 24(%r12)\n"
    "  popq %r13\n"
    "  popq %r12\n"
    "  popq %rbp\n"
    "  ret\n"
    ".size bx_ffi_call_x64, .-bx_ffi_call_x64\n"
);
#else
void bx_ffi_call_x64(void *fn, const uint64_t *gpr, const uint64_t *xmm,
                     uint32_t single_mask, FfiCallResult *out) {
    (void)fn; (void)gpr; (void)xmm; (void)single_mask;
    if (out) memset(out, 0, sizeof(*out));
}
#endif

static char *ffi_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ─── Gate 3a: opaque handle table ─────────────────────────────────────────
 *
 * A BloomX `handle` value is a token, never a C pointer: token = (generation
 * << 32) | slot.  The one place a C pointer returned by a library is stored
 * is a slot of this process-global table, and every lookup validates the
 * slot index, the live flag and the generation.  Slot 0 is never used.
 * A slot retired by a `consumes` call bumps its generation, so the old token
 * can never resolve again (even after the slot is reused for a new handle).
 *
 * What this CAN and CANNOT catch (Gate 3a §5): it catches use of a handle
 * after a declared consuming destroy function was called on it.  It cannot
 * know about objects freed by other C paths (SDL_Quit, borrowed handles, a
 * wrong declaration); those remain C-side lifetime errors.
 *
 * Handles belong to the instance: each BxVmCtx owns its handle table
 * (ffi_handles/ffi_handle_cap), and bx_vm_ctx_enter/leave swap it into the
 * thread's active pair below (like the other ctx fields).  The thread's own
 * table stays the outer value outside any instance (the CLI) and is freed at
 * thread exit by bx_ffi_thread_cleanup; an instance's table is freed by
 * bx_vm_ctx_free in bloomx_destroy.  A handle from instance A is therefore
 * unknown in instance B ("no longer valid") but stays valid when A is handed
 * to another thread between calls.
 */
/* BxFfiHandleSlot is declared in ffi.h (the JIT inline resolve fast path
   mirrors its layout: ptr@0, gen@8, live@12, sizeof 24).  The table is the
   currently active table on this thread (instance or thread-owned). */
typedef char bx_fh_size_check[(sizeof(BxFfiHandleSlot) == 24) ? 1 : -1];
typedef char bx_fh_gen_check[(offsetof(BxFfiHandleSlot, gen) == 8) ? 1 : -1];
typedef char bx_fh_live_check[(offsetof(BxFfiHandleSlot, live) == 12) ? 1 : -1];

/* Active handle table on this thread (bx_tls.h): bx_vm_ctx_enter/leave swap
   the entered instance's table in and the thread's own table back out. */
BX_TLS BxFfiHandleSlot *bx_ffi_handles = NULL;   /* index 0 is never a handle */
BX_TLS uint32_t         bx_ffi_handle_cap = 0;
/* Next slot to try in ffi_handle_register (wraps 1..cap-1).  A pure hint:
   a stale value only costs one wrap, never a wrong result.  Reset to 1 by
   bx_ffi_handle_hint_reset() whenever the active table is swapped. */
static BX_TLS uint32_t  ffi_handle_hint = 1;

void bx_ffi_handle_hint_reset(void) { ffi_handle_hint = 1; }

/* D7: hard per-instance cap on the handle table.  The table is host memory
   outside the script memory budget, so its growth is bounded here: at most
   BX_FFI_MAX_HANDLES live slots (16384 x 24 bytes = 384 KiB) per instance.
   A script that keeps creating handles past the cap gets an ordinary runtime
   error instead of unbounded host memory. */
#define BX_FFI_MAX_HANDLES 16384u

/* Make sure at least `extra` free slots exist without calling C.  Returns 0
   on success, -1 on allocation failure or when growth would pass
   BX_FFI_MAX_HANDLES. */
static int ffi_handle_reserve(size_t extra) {
    size_t free_slots = 0;
    for (uint32_t i = 1; i < bx_ffi_handle_cap && free_slots < extra; i++)
        if (!bx_ffi_handles[i].live) free_slots++;
    if (free_slots >= extra) return 0;
    size_t need = extra - free_slots;
    uint64_t newcap = bx_ffi_handle_cap ? (uint64_t)bx_ffi_handle_cap : 64u;
    while ((uint64_t)newcap - bx_ffi_handle_cap < need) newcap *= 2;
    if (newcap > BX_FFI_MAX_HANDLES) return -1;
    BxFfiHandleSlot *nh = (BxFfiHandleSlot *)realloc(bx_ffi_handles,
                                                 (size_t)newcap * sizeof(*nh));
    if (!nh) return -1;
    memset(nh + bx_ffi_handle_cap, 0,
           (size_t)((uint32_t)newcap - bx_ffi_handle_cap) * sizeof(*nh));
    bx_ffi_handles = nh;
    bx_ffi_handle_cap = (uint32_t)newcap;
    return 0;
}

/* Thread exit (tls_cleanup.c): drop this thread's OWN handle table (the
   outer value outside any entered instance).  An entered instance's table is
   swapped out by bx_vm_ctx_leave and freed by bx_vm_ctx_free, so it is never
   freed here.  Foreign libraries stay loaded (see the note on dlclose in
   ffi_invoke); only the slot array and the owned destroyed_by names are
   freed. */
void bx_ffi_thread_cleanup(void) {
    for (uint32_t i = 1; i < bx_ffi_handle_cap; i++)
        free(bx_ffi_handles[i].destroyed_by);
    free(bx_ffi_handles);
    bx_ffi_handles = NULL;
    bx_ffi_handle_cap = 0;
    bx_ffi_handle_hint_reset();
}

/* Register a non-NULL C pointer.  Capacity must have been reserved with
   ffi_handle_reserve(); returns the new token.  The scan starts at a
   rotating hint (pure optimisation: token slot order is not part of the
   contract), so creating N live handles in a row is O(N) instead of O(N^2). */
static unsigned long long ffi_handle_register(void *ptr) {
    uint32_t cap = bx_ffi_handle_cap;
    if (cap < 2) return 0;
    uint32_t start = ffi_handle_hint;
    if (start < 1 || start >= cap) start = 1;
    for (uint32_t k = 0; k < cap - 1; k++) {
        uint32_t i = start + k;
        if (i >= cap) i -= cap - 1;     /* wrap back into 1..cap-1 */
        BxFfiHandleSlot *s = &bx_ffi_handles[i];
        if (s->live) continue;
        s->ptr = ptr;
        s->gen++;
        if (s->gen == 0) s->gen = 1;   /* generation 0 is never valid */
        s->live = 1;
        free(s->destroyed_by);
        s->destroyed_by = NULL;
        ffi_handle_hint = (i + 1 < cap) ? i + 1 : 1;
        return ((unsigned long long)s->gen << 32) | (unsigned long long)i;
    }
    return 0;   /* unreachable when capacity was reserved */
}

static BxFfiHandleSlot *ffi_handle_slot(unsigned long long token) {
    uint32_t idx = (uint32_t)(token & 0xFFFFFFFFu);
    uint32_t gen = (uint32_t)(token >> 32);
    if (!bx_ffi_handles || idx == 0 || idx >= bx_ffi_handle_cap) return NULL;
    BxFfiHandleSlot *s = &bx_ffi_handles[idx];
    if (!s->live || s->gen != gen) return NULL;
    return s;
}

static const char *ffi_handle_destroyer(unsigned long long token) {
    uint32_t idx = (uint32_t)(token & 0xFFFFFFFFu);
    if (!bx_ffi_handles || idx == 0 || idx >= bx_ffi_handle_cap) return "?";
    BxFfiHandleSlot *s = &bx_ffi_handles[idx];
    return s->destroyed_by ? s->destroyed_by : "?";
}

/* Retire a live token (consuming call).  No-op if the token is already dead
   (e.g. the same handle passed twice in one call). */
static void ffi_handle_retire(unsigned long long token, const char *destroyer) {
    BxFfiHandleSlot *s = ffi_handle_slot(token);
    if (!s) return;
    s->live = 0;
    s->ptr = NULL;
    s->gen++;
    if (s->gen == 0) s->gen = 1;
    free(s->destroyed_by);
    s->destroyed_by = ffi_strdup(destroyer ? destroyer : "?");
}

int ffi_is_foreign(const BloomValue *v) {
    return v && v->type == VAL_FUNC && v->func.chunk == NULL && v->func.meta.foreign != NULL &&
           !bx_hostfn_is(v);
}

void *ffi_foreign_ptr(const BloomValue *v) {
    return ffi_is_foreign(v) ? v->func.meta.foreign : NULL;
}

void ffi_func_retain(void *p) {
    FfiFunc *f = (FfiFunc *)p;
    if (f) f->refs++;
}

void ffi_func_release(void *p) {
    FfiFunc *f = (FfiFunc *)p;
    if (!f) return;
    if (--f->refs > 0) return;
    /* Deliberately do NOT dlclose(f->handle).  Foreign libraries may keep
       process-wide state (SDL initialises video/audio drivers, event
       subsystems, etc.), and unloading them when the script scope ends
       makes that state disappear from under the runtime and from leak
       checkers.  Handles are process-lifetime, like most FFI runtimes. */
    for (int i = 0; i < f->argc; i++) free(f->param_names ? f->param_names[i] : NULL);
    free(f->param_names);
    free(f->name);
    free(f->lib);
    free(f);
}

/* dlopen with a small, explicit fallback for bare versioned system libraries.
   On Debian/Ubuntu `libm.so` is a linker script (not an ELF object), so
   dlopen("libm.so") fails with "invalid ELF header"; the real shared object
   is libm.so.6.  The same applies to other bare *.so names (libc.so,
   libz.so, ...).  Only used when the declared path has no '/' and ends in
   ".so"; the error reported on total failure is the original dlopen error. */
static void *ffi_dlopen(const char *path, char *errbuf, size_t errcap) {
    dlerror();
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    const char *first_err = dlerror();
    if (h) return h;
    /* dlerror()'s buffer is reused by later calls, so copy it now (before
       any fallback attempt) if we end up reporting the original error. */
    if (first_err)
        snprintf(errbuf, errcap, "%s", first_err);
    else
        snprintf(errbuf, errcap, "unknown dlopen error");

    size_t plen = strlen(path);
    int bare_so = path[0] && !strchr(path, '/') && plen > 3 &&
                  strcmp(path + plen - 3, ".so") == 0;
    if (bare_so) {
        static const char *const suffixes[] = { ".6", ".1", ".0" };
        for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
            char cand[512];
            if (plen + strlen(suffixes[i]) >= sizeof(cand)) continue;
            snprintf(cand, sizeof(cand), "%s%s", path, suffixes[i]);
            dlerror();
            h = dlopen(cand, RTLD_NOW | RTLD_LOCAL);
            if (h) return h;
            (void)dlerror();
        }
    }
    return NULL;
}

/* ─── Gate 3b/3c: declaration table + type resolution ─────────────────────── */

static int ffi_find_struct(const FfiFunc *ff, const char *name, size_t len) {
    for (int i = 0; i < ff->nstructs; i++) {
        if (strlen(ff->structs[i].name) == len &&
            memcmp(ff->structs[i].name, name, len) == 0) return i;
    }
    return -1;
}

static int ffi_find_callback(const FfiFunc *ff, const char *name, size_t len) {
    for (int i = 0; i < ff->ncallbacks; i++) {
        if (strlen(ff->callbacks[i].name) == len &&
            memcmp(ff->callbacks[i].name, name, len) == 0) return i;
    }
    return -1;
}

static int ffi_field_size(uint8_t t) {
    switch (t) {
        case FFI_INT32: case FFI_FLOAT32: return 4;
        case FFI_INT64: case FFI_FLOAT64: return 8;
        case FFI_BOOL: return 1;
        default: return 0;
    }
}

/* Compute natural C layout (x86-64 SysV) and per-eightbyte passing class.
   A struct with any INTEGER-class field in an eightbyte is INTEGER-class
   for that eightbyte; otherwise SSE.  Structs larger than 16 bytes are
   rejected when used by value (layout is still computed for in/out). */
static int ffi_struct_layout(FfiStruct *st) {
    int off = 0, maxa = 1;
    for (int i = 0; i < st->nfields; i++) {
        int sz = ffi_field_size(st->fields[i].type);
        if (sz <= 0) return -1;
        off = (off + sz - 1) & ~(sz - 1);
        if (off + sz > 64) return -1;
        st->fields[i].offset = (uint16_t)off;
        off += sz;
        if (sz > maxa) maxa = sz;
    }
    int total = (off + maxa - 1) & ~(maxa - 1);
    if (total <= 0 || total > 64) return -1;
    st->size = total;
    st->align = maxa;
    int ne = (total + 7) / 8;
    if (ne < 1) ne = 1;
    if (ne > 8) return -1;
    st->neight = ne;
    for (int e = 0; e < ne && e < 2; e++) {
        int cls = -1;
        for (int i = 0; i < st->nfields; i++) {
            int fs = ffi_field_size(st->fields[i].type);
            int fo = st->fields[i].offset;
            if (fo >= (e + 1) * 8 || fo + fs <= e * 8) continue;
            int is_sse = (st->fields[i].type == FFI_FLOAT32 ||
                          st->fields[i].type == FFI_FLOAT64);
            int c = is_sse ? 1 : 0;
            if (cls < 0 || c == 0) cls = c;   /* INTEGER wins over SSE */
        }
        st->eight[e] = (uint8_t)(cls < 0 ? 1 : cls);
    }
    return 0;
}

/* Parse one declaration prefix: "S,name,f:type,...;C,name,a,b->r"
   (without the trailing '|'+signature).  Returns 0 or -1 (malformed). */
static int ffi_parse_decl_table(FfiFunc *ff, const char *p, const char *end) {
    while (p < end) {
        while (p < end && (*p == ';' || *p == ' ')) p++;
        if (p >= end) break;
        const char *semi = (const char *)memchr(p, ';', (size_t)(end - p));
        const char *ee = semi ? semi : end;
        if (ee - p >= 2 && p[0] == 'S' && p[1] == ',') {
            const char *q = p + 2;
            const char *comma = (const char *)memchr(q, ',', (size_t)(ee - q));
            if (!comma) return -1;
            size_t nl = (size_t)(comma - q);
            if (nl == 0 || nl >= sizeof(ff->structs[0].name)) return -1;
            if (ff->nstructs >= FFI_MAX_STRUCTS) return -1;
            FfiStruct *st = &ff->structs[ff->nstructs];
            memset(st, 0, sizeof(*st));
            memcpy(st->name, q, nl); st->name[nl] = '\0';
            q = comma + 1;
            while (q < ee) {
                const char *fc = (const char *)memchr(q, ',', (size_t)(ee - q));
                const char *fe = fc ? fc : ee;
                const char *colon = (const char *)memchr(q, ':', (size_t)(fe - q));
                if (!colon) return -1;
                size_t fl = (size_t)(colon - q);
                size_t tl = (size_t)(fe - colon - 1);
                if (fl == 0 || fl >= sizeof(st->fields[0].name) || tl == 0 || tl >= 16)
                    return -1;
                if (st->nfields >= FFI_MAX_FIELDS) return -1;
                char tbuf[16];
                memcpy(tbuf, colon + 1, tl); tbuf[tl] = '\0';
                int ft = ffi_type_lookup(tbuf, tl);
                if (ft < 0 || ft > FFI_BOOL) return -1;
                FfiStructField *fld = &st->fields[st->nfields++];
                memcpy(fld->name, q, fl); fld->name[fl] = '\0';
                fld->type = (uint8_t)ft;
                fld->name_hash = map_key_hash(fld->name);
                fld->key_interned = str_intern(fld->name);
                if (fc) q = fc + 1; else break;
            }
            if (st->nfields == 0 || ffi_struct_layout(st) != 0) return -1;
            ff->nstructs++;
        } else if (ee - p >= 2 && p[0] == 'C' && p[1] == ',') {
            const char *q = p + 2;
            const char *comma = (const char *)memchr(q, ',', (size_t)(ee - q));
            if (!comma) return -1;
            size_t nl = (size_t)(comma - q);
            if (nl == 0 || nl >= sizeof(ff->callbacks[0].name)) return -1;
            if (ff->ncallbacks >= FFI_MAX_CALLBACKS) return -1;
            FfiCallback *cb = &ff->callbacks[ff->ncallbacks];
            memset(cb, 0, sizeof(*cb));
            memcpy(cb->name, q, nl); cb->name[nl] = '\0';
            q = comma + 1;
            const char *arrow = strstr(q, "->");
            if (!arrow || arrow + 2 > ee) return -1;
            const char *ap = q, *ae = arrow;
            if (ap < ae) {
                while (ap < ae) {
                    const char *ac = (const char *)memchr(ap, ',', (size_t)(ae - ap));
                    const char *afe = ac ? ac : ae;
                    size_t tl = (size_t)(afe - ap);
                    if (tl == 0 || tl >= 16 || cb->argc >= FFI_MAX_ARGS) return -1;
                    char tbuf[16];
                    memcpy(tbuf, ap, tl); tbuf[tl] = '\0';
                    int at = ffi_type_lookup(tbuf, tl);
                    if (at < 0 || at > FFI_BOOL) return -1;
                    cb->arg_types[cb->argc++] = (uint8_t)at;
                    if (ac) ap = ac + 1; else break;
                }
            }
            const char *rp = arrow + 2;
            while (rp < ee && *rp == ' ') rp++;
            size_t rl = (size_t)(ee - rp);
            if (rl == 0 || rl >= 16) return -1;
            char rbuf[16];
            memcpy(rbuf, rp, rl); rbuf[rl] = '\0';
            int rt = ffi_type_lookup(rbuf, rl);
            if (rt < 0 || rt > FFI_NONE) return -1;
            if (rt != FFI_NONE && rt > FFI_BOOL) return -1;
            cb->ret_type = (uint8_t)rt;
            ff->ncallbacks++;
        } else {
            return -1;
        }
        p = semi ? semi + 1 : end;
    }
    return 0;
}

/* Resolve a signature type item (builtin, struct or callback) against the
   function's declaration table.  Return codes follow ffi_param_parse; 5 is
   an unknown name. */
static int ffi_param_resolve(const FfiFunc *ff, const char *text,
                             int *type_out, int *flags_out) {
    if (type_out) *type_out = -1;
    if (flags_out) *flags_out = 0;
    if (!text) return 3;
    char words[3][32];
    int nw = 0;
    const char *p = text;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *st = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - st);
        if (len == 0 || len >= sizeof(words[0]) || nw >= 3) return 3;
        memcpy(words[nw], st, len); words[nw][len] = '\0';
        nw++;
    }
    if (nw == 0) return 3;
    int flags = 0;
    const char *base = NULL;
    if (nw == 1) base = words[0];
    else if (nw == 2) {
        if (strcmp(words[0], "out") == 0) { flags = FFI_ARG_OUT; base = words[1]; }
        else if (strcmp(words[0], "in") == 0) { flags = FFI_ARG_IN; base = words[1]; }
        else if (strcmp(words[1], "consumes") == 0) { flags = FFI_ARG_CONSUMES; base = words[0]; }
        else return 3;
    } else if (nw == 3 && strcmp(words[0], "out") == 0 &&
               strcmp(words[2], "consumes") == 0) {
        flags = FFI_ARG_OUT | FFI_ARG_CONSUMES; base = words[1];
    } else {
        return 3;
    }
    size_t bl = strlen(base);
    int t = ffi_type_lookup(base, bl);
    if (t >= 0) {
        if (t == FFI_NONE) return 3;
        if ((flags & FFI_ARG_CONSUMES) && (t != FFI_HANDLE || (flags & FFI_ARG_OUT))) return 2;
        if ((flags & FFI_ARG_OUT) && t == FFI_STR) return 1;
        if (flags & FFI_ARG_IN) {
            if (t != FFI_INT32 && t != FFI_INT64 && t != FFI_FLOAT32 && t != FFI_FLOAT64)
                return 4;
            if (flags & (FFI_ARG_OUT | FFI_ARG_CONSUMES)) return 4;
        }
        if (type_out) *type_out = t;
        if (flags_out) *flags_out = flags;
        return 0;
    }
    int si = ffi_find_struct(ff, base, bl);
    if (si >= 0) {
        if (flags == FFI_ARG_IN || flags == FFI_ARG_OUT) {
            if (type_out) *type_out = FFI_STRUCT_TYPE(si);
            if (flags_out) *flags_out = flags;
            return 0;
        }
        if (flags & FFI_ARG_CONSUMES) return 2;
        if (flags != 0) return 4;
        if (type_out) *type_out = FFI_STRUCT_TYPE(si);
        return 0;
    }
    int ci = ffi_find_callback(ff, base, bl);
    if (ci >= 0) {
        if (flags != 0) return 4;
        if (type_out) *type_out = FFI_CALLBACK_TYPE(ci);
        return 0;
    }
    return 5;
}

static int ffi_param_resolve_slice(const FfiFunc *ff, const char *p, size_t len,
                                   int *type_out, int *flags_out) {
    if (len == 0 || len >= 64) return 3;
    char buf[64];
    memcpy(buf, p, len); buf[len] = '\0';
    return ffi_param_resolve(ff, buf, type_out, flags_out);
}

void ffi_bind(VM *vm, const char *lib, const char *name, const char *sig,
              int line, int col, BloomValue *out) {
    /* Gate 3b/3c: the signature string is
         "<decl table>|<t1,t2->ret>"
       where the decl table is a ';'-separated list of
         S,name,field:type,...   (struct)
         C,name,argtypes->ret    (callback)
       entries.  Older/simple signatures without '|' keep the original
       "t1,t2->ret" form. */
    uint8_t arg_types[FFI_MAX_ARGS];
    uint8_t arg_flags[FFI_MAX_ARGS];
    int argc = 0;
    memset(arg_flags, 0, sizeof(arg_flags));
    FfiFunc *ff_pre = (FfiFunc *)calloc(1, sizeof(FfiFunc));
    if (!ff_pre) error_runtime(vm, line, col, "foreign '%s': out of memory", name);
    const char *sigbody = sig;
    if (sig) {
        const char *bar = strchr(sig, '|');
        if (bar) {
            if (ffi_parse_decl_table(ff_pre, sig, bar) != 0) {
                free(ff_pre);
                error_runtime(vm, line, col,
                              "foreign '%s': malformed declaration table in signature", name);
            }
            sigbody = bar + 1;
        }
    }
    const char *arrow = sigbody ? strstr(sigbody, "->") : NULL;
    if (!arrow) {
        free(ff_pre);
        error_runtime(vm, line, col, "foreign '%s': malformed signature", name);
    }
    const char *p = sigbody;
    while (p < arrow) {
        const char *comma = (const char *)memchr(p, ',', (size_t)(arrow - p));
        const char *end = comma ? comma : arrow;
        /* Gate 3a/3b/3c: a signature item is "type", "out type", "in type",
           "handle consumes", or a struct/callback name. */
        int t = -1, fl = 0;
        int prc = ffi_param_resolve_slice(ff_pre, p, (size_t)(end - p), &t, &fl);
        if (prc != 0 || t < 0 || t == FFI_NONE) {
            free(ff_pre);
            error_runtime(vm, line, col,
                          "foreign '%s': unsupported signature type in '%s'", name, sigbody);
        }
        if (argc >= FFI_MAX_ARGS) {
            free(ff_pre);
            error_runtime(vm, line, col,
                          "foreign '%s': at most %d parameters are supported",
                          name, FFI_MAX_ARGS);
        }
        arg_types[argc] = (uint8_t)t;
        arg_flags[argc] = (uint8_t)fl;
        argc++;
        if (!comma) break;
        p = comma + 1;
    }
    int ret = ffi_type_lookup(arrow + 2, strlen(arrow + 2));
    if (ret < 0) {
        int si = ffi_find_struct(ff_pre, arrow + 2, strlen(arrow + 2));
        int ci = si < 0 ? ffi_find_callback(ff_pre, arrow + 2, strlen(arrow + 2)) : -1;
        if (si >= 0) ret = FFI_STRUCT_TYPE(si);
        else if (ci >= 0) ret = FFI_CALLBACK_TYPE(ci);
    }
    if (ret < 0) {
        free(ff_pre);
        error_runtime(vm, line, col,
                      "foreign '%s': unsupported return type in signature '%s'", name, sigbody);
    }
    /* Gate 3b/3c: validate struct/callback shapes and the register budget
       (x86-64 SysV passes all of these in registers; needing more than 6
       integer / 8 SSE registers would need stack args, which the trampoline
       does not implement). */
    {
        int gp = 0, xm = 0;
        for (int i = 0; i < argc; i++) {
            int t = arg_types[i], fl = arg_flags[i];
            if (ffi_type_is_struct(t)) {
                int si = t - FFI_STRUCT_BASE;
                if (si < 0 || si >= ff_pre->nstructs) {
                    free(ff_pre);
                    error_runtime(vm, line, col,
                                  "foreign '%s': unknown struct type in signature", name);
                }
                FfiStruct *st = &ff_pre->structs[si];
                if (fl == 0) {
                    if (st->size > 16 || st->neight > 2) {
                        /* st points into ff_pre: copy the message fields before
                           freeing the declaration table (error_runtime longjmps
                           into a catch handler, so the table must be freed). */
                        char sname[32];
                        int ssize = st->size;
                        memcpy(sname, st->name, sizeof(sname));
                        sname[sizeof(sname) - 1] = '\0';
                        free(ff_pre);
                        error_runtime(vm, line, col,
                            "foreign '%s': struct '%s' is %d bytes; by-value structs are limited to 16 bytes (use in/out struct)",
                            name, sname, ssize);
                    }
                    for (int e = 0; e < st->neight; e++) {
                        if (st->eight[e] == 0) gp++; else xm++;
                    }
                } else if (fl == FFI_ARG_IN || fl == FFI_ARG_OUT) {
                    gp++;
                } else {
                    free(ff_pre);
                    error_runtime(vm, line, col,
                                  "foreign '%s': unsupported struct parameter mode", name);
                }
            } else if (ffi_type_is_callback(t)) {
                int ci = t - FFI_CALLBACK_BASE;
                if (ci < 0 || ci >= ff_pre->ncallbacks) {
                    free(ff_pre);
                    error_runtime(vm, line, col,
                                  "foreign '%s': unknown callback type in signature", name);
                }
                if (fl != 0) {
                    free(ff_pre);
                    error_runtime(vm, line, col,
                                  "foreign '%s': callback parameters cannot have a mode", name);
                }
                gp++;
            } else if (t == FFI_FLOAT32 || t == FFI_FLOAT64) {
                if (fl & (FFI_ARG_OUT | FFI_ARG_IN)) gp++; else xm++;
            } else {
                gp++;
            }
        }
        if (gp > 6 || xm > 8) {
            free(ff_pre);
            error_runtime(vm, line, col,
                "foreign '%s': signature needs more argument registers than the x86-64 ABI provides (max 6 integer, 8 float)", name);
        }
        if (ffi_type_is_struct(ret)) {
            int si = ret - FFI_STRUCT_BASE;
            if (si < 0 || si >= ff_pre->nstructs) {
                free(ff_pre);
                error_runtime(vm, line, col,
                              "foreign '%s': unknown struct return type in signature", name);
            }
            FfiStruct *st = &ff_pre->structs[si];
            if (st->size > 16 || st->neight > 2) {
                char sname[32];
                int ssize = st->size;
                memcpy(sname, st->name, sizeof(sname));
                sname[sizeof(sname) - 1] = '\0';
                free(ff_pre);
                error_runtime(vm, line, col,
                    "foreign '%s': struct '%s' is %d bytes; by-value struct returns are limited to 16 bytes", name, sname, ssize);
            }
        } else if (ffi_type_is_callback(ret)) {
            free(ff_pre);
            error_runtime(vm, line, col,
                          "foreign '%s': returning a callback is not supported", name);
        }
    }
    char errbuf[512];
    void *handle = ffi_dlopen(lib, errbuf, sizeof(errbuf));
    if (!handle) {
        free(ff_pre);
        error_runtime(vm, line, col,
                      "foreign: cannot load library '%s': %s", lib, errbuf);
    }
    dlerror();
    void *sym = dlsym(handle, name);
    const char *serr = dlerror();
    if (!sym) {
        /* Copy the dlerror() text before dlclose: the pointer belongs to
           dlerror's internal buffer, which dlclose can reuse/free. */
        char sym_err[256];
        snprintf(sym_err, sizeof(sym_err), "%s", (serr && *serr) ? serr : "");
        dlclose(handle);
        free(ff_pre);
        if (sym_err[0])
            error_runtime(vm, line, col,
                          "foreign: function '%s' not found in library '%s': %s",
                          name, lib, sym_err);
        error_runtime(vm, line, col,
                      "foreign: function '%s' not found in library '%s'", name, lib);
    }

    /* bloomx is often linked statically while the foreign library is a
       shared object linked against the system libc, so the C function can
       write a different errno than the one compiled into this binary.
       Resolve __errno_location through the library's own handle (its
       dependency chain) so ffi.errno() reads the errno the C code saw.
       A lookup that fails leaves errno_loc NULL (use our own errno). */
    dlerror();
    int *(*errno_loc)(void) = (int *(*)(void))dlsym(handle, "__errno_location");
    if (!errno_loc) dlerror();

    FfiFunc *ff = (FfiFunc *)calloc(1, sizeof(FfiFunc));
    char *fname = ffi_strdup(name);
    char *flib = ffi_strdup(lib);
    char **pnames = NULL;
    if (ff && fname && flib) {
        if (argc > 0) {
            pnames = (char **)calloc((size_t)argc, sizeof(char *));
            if (pnames) {
                for (int i = 0; i < argc; i++) {
                    char buf[16];
                    snprintf(buf, sizeof(buf), "arg%d", i + 1);
                    pnames[i] = ffi_strdup(buf);
                    if (!pnames[i]) break;
                }
            }
        }
    }
    int alloc_ok = ff && fname && flib && (argc == 0 || (pnames && pnames[argc - 1]));
    if (!alloc_ok) {
        if (pnames) {
            for (int i = 0; i < argc; i++) free(pnames[i]);
            free(pnames);
        }
        free(ff); free(fname); free(flib);
        dlclose(handle);
        free(ff_pre);
        error_runtime(vm, line, col, "foreign '%s': out of memory", name);
    }

    ff->refs      = 1;
    ff->handle    = handle;
    ff->sym       = sym;
    ff->errno_loc = errno_loc;
    ff->errno_cell = errno_loc ? errno_loc() : &errno;
    ff->name        = fname;
    ff->lib         = flib;
    ff->param_names = pnames;
    ff->argc        = argc;
    ff->ret_type    = (uint8_t)ret;
    for (int i = 0; i < argc; i++) {
        ff->arg_types[i] = arg_types[i];
        ff->arg_flags[i] = arg_flags[i];
    }
    ff->nstructs = ff_pre->nstructs;
    for (int i = 0; i < ff_pre->nstructs; i++) ff->structs[i] = ff_pre->structs[i];
    ff->ncallbacks = ff_pre->ncallbacks;
    for (int i = 0; i < ff_pre->ncallbacks; i++) ff->callbacks[i] = ff_pre->callbacks[i];
    free(ff_pre);
    ff_pre = NULL;

    BloomValue fn;
    memset(&fn, 0, sizeof(fn));
    fn.type              = VAL_FUNC;
    fn.func.pcount       = argc;
    fn.func.min_args     = argc;
    fn.func.body         = NULL;
    fn.func.chunk        = NULL;
    fn.func.name         = ff->name;    /* owned by FfiFunc, shared by clones */
    fn.func.meta.foreign = ff;          /* explicit union arm (ffi_is_foreign) */
    fn.func.param_names  = ff->param_names;
    fn.func.closure_env  = NULL;
    fn.func.closure_weak = 0;
    *out = fn;
}

/* Snapshot of errno right after the most recent foreign call. */
static BX_TLS int g_last_ffi_errno = 0;

/* ─── Gate 3b: struct map conversion helpers ─────────────────────────────── */

static const char *ffi_struct_field_type_name(uint8_t t) {
    return (t <= FFI_NONE) ? FFI_TYPE_NAMES[t] : "?";
}

static void ffi_struct_check_map(VM *vm, int line, int col, const FfiFunc *f,
                                 int argidx, const char *pname,
                                 const FfiStruct *st, BloomValue *m,
                                 unsigned char *pack) {
    if (!m || m->type != VAL_MAP) {
        error_runtime(vm, line, col,
            "foreign '%s': argument %d ('%s') expects struct %s, got %s",
            f->name, argidx, pname, st->name,
            m ? value_type_name(m->type) : "none");
    }
    BloomValue *fvals[FFI_MAX_FIELDS];
    for (int fi = 0; fi < st->nfields; fi++) {
        fvals[fi] = map_get_ptr(m, st->fields[fi].name);
        if (!fvals[fi]) {
            error_runtime(vm, line, col,
                "foreign '%s': argument %d ('%s') struct %s is missing field '%s'",
                f->name, argidx, pname, st->name, st->fields[fi].name);
        }
    }
    if (m->map.len != st->nfields) {
        for (int idx = 0; idx < m->map.cap; idx++) {
            if (m->map.states[idx] != 1) continue;
            const char *key = m->map.keys[idx];
            int known = 0;
            for (int fi = 0; fi < st->nfields; fi++)
                if (strcmp(key, st->fields[fi].name) == 0) { known = 1; break; }
            if (!known) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') struct %s has unexpected field '%s'",
                    f->name, argidx, pname, st->name, key);
            }
        }
        error_runtime(vm, line, col,
            "foreign '%s': argument %d ('%s') struct %s has the wrong number of fields",
            f->name, argidx, pname, st->name);
    }
    if (pack) memset(pack, 0, (size_t)st->size);
    for (int fi = 0; fi < st->nfields; fi++) {
        const FfiStructField *fld = &st->fields[fi];
        BloomValue *fv = fvals[fi];
        int ok = 0;
        switch (fld->type) {
            case FFI_INT32:
                if (fv->type == VAL_INT) {
                    if (fv->i < INT32_MIN || fv->i > INT32_MAX) {
                        error_runtime(vm, line, col,
                            "foreign '%s': argument %d ('%s') field '%s' value %lld is out of range for int32",
                            f->name, argidx, pname, fld->name, fv->i);
                    }
                    ok = 1;
                }
                break;
            case FFI_INT64: ok = (fv->type == VAL_INT); break;
            case FFI_FLOAT32:
            case FFI_FLOAT64: ok = (fv->type == VAL_FLOAT); break;
            case FFI_BOOL: ok = (fv->type == VAL_BOOL); break;
            default: break;
        }
        if (!ok) {
            error_runtime(vm, line, col,
                "foreign '%s': argument %d ('%s') field '%s' expects %s, got %s",
                f->name, argidx, pname, fld->name,
                ffi_struct_field_type_name(fld->type),
                value_type_name(fv->type));
        }
        if (pack) {
            unsigned char *dst = pack + fld->offset;
            switch (fld->type) {
                case FFI_INT32: { int32_t v = (int32_t)fv->i; memcpy(dst, &v, 4); break; }
                case FFI_INT64: { int64_t v = (int64_t)fv->i; memcpy(dst, &v, 8); break; }
                case FFI_FLOAT32: { float v = (float)fv->f; memcpy(dst, &v, 4); break; }
                case FFI_FLOAT64: { double v = fv->f; memcpy(dst, &v, 8); break; }
                case FFI_BOOL: { uint8_t v = fv->b ? 1 : 0; memcpy(dst, &v, 1); break; }
                default: break;
            }
        }
    }
}

static BloomValue ffi_struct_to_map(const FfiStruct *st, const unsigned char *buf) {
    const char *keys[FFI_MAX_FIELDS];
    uint32_t hashes[FFI_MAX_FIELDS];
    BloomValue vals[FFI_MAX_FIELDS];
    int n = st->nfields;
    for (int fi = 0; fi < n; fi++) {
        const FfiStructField *fld = &st->fields[fi];
        const unsigned char *src = buf + fld->offset;
        BloomValue fv;
        switch (fld->type) {
            case FFI_INT32: { int32_t v = 0; memcpy(&v, src, 4); fv = val_int((long long)v); break; }
            case FFI_INT64: { int64_t v = 0; memcpy(&v, src, 8); fv = val_int((long long)v); break; }
            case FFI_FLOAT32: { float v = 0.0f; memcpy(&v, src, 4); fv = val_float((double)v); break; }
            case FFI_FLOAT64: { double v = 0.0; memcpy(&v, src, 8); fv = val_float(v); break; }
            case FFI_BOOL: { uint8_t v = 0; memcpy(&v, src, 1); fv = val_bool(v != 0); break; }
            default: fv = val_none(); break;
        }
        keys[fi] = fld->key_interned ? fld->key_interned : fld->name;
        hashes[fi] = fld->name_hash;
        vals[fi] = fv;
    }
    return val_map_from_fields_interned(n, keys, hashes, vals);
}

/* Store `buf`'s fields back into the variable's map.  When the variable owns
   its map uniquely and the keys are already the struct's fields in order,
   update the values in place (no allocation, same insertion order); otherwise
   replace it with a fresh map built from the struct. */
static void ffi_struct_store_map(const FfiStruct *st, const unsigned char *buf,
                                 BloomValue *slot) {
    BloomValue *m = slot;
    if (m->type == VAL_MAP && m->map.rc && *m->map.rc == 1 &&
        m->map.len == st->nfields && m->map.order_len == st->nfields &&
        m->map.cap > 0 && m->map.keys && m->map.vals && m->map.states &&
        m->map.order) {
        int in_place = 1;
        for (int fi = 0; fi < st->nfields; fi++) {
            int hs = m->map.order[fi];
            if (hs < 0 || hs >= m->map.cap || m->map.states[hs] != 1 ||
                !m->map.keys[hs] ||
                strcmp(m->map.keys[hs], st->fields[fi].name) != 0) {
                in_place = 0;
                break;
            }
        }
        if (in_place) {
            for (int fi = 0; fi < st->nfields; fi++) {
                const FfiStructField *fld = &st->fields[fi];
                const unsigned char *src = buf + fld->offset;
                BloomValue nv;
                switch (fld->type) {
                    case FFI_INT32: { int32_t v = 0; memcpy(&v, src, 4); nv = val_int((long long)v); break; }
                    case FFI_INT64: { int64_t v = 0; memcpy(&v, src, 8); nv = val_int((long long)v); break; }
                    case FFI_FLOAT32: { float v = 0.0f; memcpy(&v, src, 4); nv = val_float((double)v); break; }
                    case FFI_FLOAT64: { double v = 0.0; memcpy(&v, src, 8); nv = val_float(v); break; }
                    case FFI_BOOL: { uint8_t v = 0; memcpy(&v, src, 1); nv = val_bool(v != 0); break; }
                    default: nv = val_none(); break;
                }
                int hs = m->map.order[fi];
                value_drop(&m->map.vals[hs]);
                m->map.vals[hs] = nv;
            }
            m->map.gen++;
            return;
        }
    }
    BloomValue nm = ffi_struct_to_map(st, buf);
    value_drop(slot);
    *slot = nm;
}

/* Only the temporaries that may live on the heap: out-string copies and
   copy-in list arrays over the stack-buffer threshold. */
/* F3: copy-in buffers are allocated with bx_malloc so they are charged to the
   entered instance's memory budget (and uncharged by bx_free).  The helper is
   idempotent (each slot is NULLed after release), so it is safe to call both
   on an explicit error path and again from an ErrorGuard unwind. */
static void ffi_free_temps(char **copies, unsigned char **in_bufs, int argc) {
    for (int i = 0; i < argc; i++) {
        if (copies && copies[i]) {
            bx_free(copies[i]);
            copies[i] = NULL;
        }
        if (in_bufs && in_bufs[i]) {
            bx_free(in_bufs[i]);
            in_bufs[i] = NULL;
        }
    }
}

/* Same for ffi_jit_call's string copy-in buffers (charged via bx_malloc). */
static void ffi_free_jit_copies(char **copies, int argc) {
    for (int i = 0; i < argc; i++) {
        if (copies[i]) {
            bx_free(copies[i]);
            copies[i] = NULL;
        }
    }
}

/* ═── Gate 3c: BloomX callbacks called from C ───────────────────────────────
 *
 * A callback parameter is a plain BloomX function value passed to C as a
 * pointer to a tiny x86-64 stub:
 *      movabs r11, <slot header address>
 *      movabs r10, bx_ffi_cb_trampoline
 *      jmp r10
 * The header identifies the slot in the owning instance's registry (see
 * FfiCbHeader below).  The common trampoline saves the six integer and eight
 * SSE argument registers (all scalar callback arguments travel in registers —
 * the subset has at most 6 scalar parameters), passes the header pointer in
 * rdi, calls bx_ffi_callback_dispatch(), and returns the result in rax / xmm0.
 * The dispatcher checks that the header's owner is the callback registry
 * currently entered on the executing thread, converts saved registers to
 * BloomValues, runs the BloomX function on a private nested VM invocation (so
 * the outer interpreter state is untouched), and converts the return to the
 * declared C type.
 *
 * Error rule: a BloomX error raised inside a callback is caught by a private
 * ErrorGuard (never unwinding through foreign C frames), saved in the owning
 * instance's registry, and the callback returns a zero default to C.
 * ffi_invoke re-raises the saved error as an ordinary catchable BloomX error
 * as soon as the foreign call returns.
 *
 * Per-instance state: the slot table, the error flag/buffer, the count and a
 * per-registry W^X stub page belong to the entered instance (BxVmCtx.ffi_cb,
 * allocated lazily on first callback use, freed with the TRUE slots and
 * wrapper chunks by bx_vm_ctx_free under the instance's memory account).  The
 * CLI (no instance entered) uses a static default registry.  Slots are
 * deduplicated by function chunk/closure and signature WITHIN the instance;
 * each instance has its own limit of 256 distinct callbacks (total across two
 * instances can exceed 256).  No mutex: each registry is only used by the
 * thread that currently has its instance entered, so two instances on two
 * threads run callbacks concurrently.
 *
 * Tombstone rule: the stub page and a small header array (one uintptr_t owner
 * per slot) stay mapped for the process lifetime and are reachable from a
 * global root list.  The slot's retained function value, wrapper chunk and
 * consts are released at destroy; the headers' owner is cleared atomically
 * BEFORE anything is freed.  A stub called after destroy, from a thread that
 * is not executing the owning instance, or from a foreign instance's foreign
 * call, finds owner != current registry and returns the zero defaults without
 * touching script state, freed memory or another instance (detected and
 * harmless, not supported — no script error can be delivered).
 *
 * Concurrency of the shared default registry: the CLI is single-threaded
 * (no instance entered); the default registry is not locked, exactly like the
 * CLI's other process-global tables.
 */
#define FFI_CB_MAX_SLOTS  256
#define FFI_CB_STUB_BYTES 24

typedef struct FfiCbRegistry FfiCbRegistry;

/* Per-slot tombstone header (never freed, never reused): `owner` is the
   registry that owns the slot while it is alive and 0 once that registry is
   destroyed or before the slot is first used. */
typedef struct FfiCbHeader {
    uintptr_t owner;        /* FfiCbRegistry* or 0 (tombstone) */
} FfiCbHeader;

typedef struct FfiCallbackSlot {
    int        used;
    int        argc;
    uint8_t    arg_types[FFI_MAX_ARGS];
    uint8_t    ret_type;
    int        has_ret;
    BloomValue fn;          /* retained function value */
    void      *chunk;       /* fn.func.chunk (identity key) */
    void      *env;         /* fn.func.closure_env (identity key) */
    void      *stub;        /* generated executable stub */
    Chunk     *wrap;        /* cached wrapper chunk (const fn, const args, call) */
    char       name[64];    /* for error messages */
} FfiCallbackSlot;

/* One instance's callback state (or the static CLI default). */
struct FfiCbRegistry {
    FfiCallbackSlot *slots;      /* calloc(256), freed at destroy            */
    FfiCbHeader     *hdrs;       /* calloc(256), tombstone, process lifetime */
    unsigned char   *code;       /* mmap(256*24), stub page, process lifetime */
    size_t           code_len;
    int              count;
    int              has_error;
    int              fatal;      /* F2: error was an uncatchable limit abort   */
    char             error[512];
};

/* CLI / no instance entered (g_bx_cur_ctx == NULL): static default registry,
   reachable from this global root so leak checkers see its contents. */
static FfiCbRegistry g_cb_default;

/* Allocate a registry's own buffers (header tombstones, slot table, stub
   page).  Plain calloc/mmap: registry infrastructure is host memory, like
   the per-instance net socket table.  Callback wrapper chunks/consts built
   later are bx_calloc'd and stay charged to the running instance. */
static int ffi_cb_registry_alloc(FfiCbRegistry *r) {
    memset(r, 0, sizeof(*r));
    r->hdrs = (FfiCbHeader *)calloc(FFI_CB_MAX_SLOTS, sizeof(FfiCbHeader));
    if (!r->hdrs) return -1;
    r->slots = (FfiCallbackSlot *)calloc(FFI_CB_MAX_SLOTS, sizeof(FfiCallbackSlot));
    if (!r->slots) { free(r->hdrs); r->hdrs = NULL; return -1; }
    size_t len = (size_t)FFI_CB_MAX_SLOTS * FFI_CB_STUB_BYTES;
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        free(r->slots); free(r->hdrs);
        r->slots = NULL; r->hdrs = NULL;
        return -1;
    }
    r->code = (unsigned char *)p;
    r->code_len = len;
    return 0;
}

/* Callback registry currently active on THIS thread: the entered instance's
   registry (may be NULL when the instance has not used callbacks yet), or
   the static CLI default when no instance is entered. */
static FfiCbRegistry *ffi_cb_current(void) {
    if (!g_bx_cur_ctx) return &g_cb_default;
    return (FfiCbRegistry *)g_bx_cur_ctx->ffi_cb;
}

/* Registry for the current context, allocated lazily on first callback use.
   Returns NULL if allocation fails. */
static FfiCbRegistry *ffi_cb_ensure(void) {
    if (!g_bx_cur_ctx) {
        if (!g_cb_default.slots && ffi_cb_registry_alloc(&g_cb_default) != 0)
            return NULL;
        return &g_cb_default;
    }
    FfiCbRegistry *r = (FfiCbRegistry *)g_bx_cur_ctx->ffi_cb;
    if (r) return r;
    r = (FfiCbRegistry *)calloc(1, sizeof(*r));   /* plain host memory */
    if (!r) return NULL;
    if (ffi_cb_registry_alloc(r) != 0) { free(r); return NULL; }
    /* Tombstones outlive the instance: keep them reachable from a global
       root list so LeakSanitizer does not report them after destroy. */
    bx_immortal_add(r->hdrs);
    bx_immortal_add(r->code);
    g_bx_cur_ctx->ffi_cb = r;
    return r;
}

static void ffi_callback_clear_error(void) {
    FfiCbRegistry *r = ffi_cb_current();
    if (!r) return;
    r->has_error = 0;
    r->fatal = 0;
    r->error[0] = '\0';
}

/* F2: `fatal` receives the fatal marker (the callback was aborted by an
   uncatchable limit error rather than an ordinary script error).  The caller
   re-raises it as uncatchable after the foreign call returns. */
static int ffi_callback_take_error(char *buf, size_t cap, int *fatal) {
    FfiCbRegistry *r = ffi_cb_current();
    if (fatal) *fatal = 0;
    if (!r || !r->has_error) return 0;
    if (buf && cap) {
        snprintf(buf, cap, "%s", r->error[0] ? r->error : "callback failed");
    }
    if (fatal) *fatal = r->fatal;
    r->has_error = 0;
    r->fatal = 0;
    r->error[0] = '\0';
    return 1;
}

static void ffi_cb_set_error(FfiCbRegistry *r, const char *fmt, ...) {
    if (!r || r->has_error) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->error, sizeof(r->error), fmt, ap);
    va_end(ap);
    r->has_error = 1;
}

#if defined(__x86_64__) && !defined(_WIN32)
__asm__(
    ".text\n"
    ".globl bx_ffi_cb_trampoline\n"
    ".type bx_ffi_cb_trampoline, @function\n"
    "bx_ffi_cb_trampoline:\n"
    "  pushq %rbp\n"
    "  movq %rsp, %rbp\n"
    "  subq $144, %rsp\n"
    "  movq %rdi, 0(%rsp)\n"
    "  movq %rsi, 8(%rsp)\n"
    "  movq %rdx, 16(%rsp)\n"
    "  movq %rcx, 24(%rsp)\n"
    "  movq %r8, 32(%rsp)\n"
    "  movq %r9, 40(%rsp)\n"
    "  movsd %xmm0, 48(%rsp)\n"
    "  movsd %xmm1, 56(%rsp)\n"
    "  movsd %xmm2, 64(%rsp)\n"
    "  movsd %xmm3, 72(%rsp)\n"
    "  movsd %xmm4, 80(%rsp)\n"
    "  movsd %xmm5, 88(%rsp)\n"
    "  movsd %xmm6, 96(%rsp)\n"
    "  movsd %xmm7, 104(%rsp)\n"
    "  movq $0, 112(%rsp)\n"
    "  movq $0, 120(%rsp)\n"
    "  movq %r11, %rdi\n"
    "  leaq 0(%rsp), %rsi\n"
    "  leaq 48(%rsp), %rdx\n"
    "  leaq 112(%rsp), %rcx\n"
    "  leaq 120(%rsp), %r8\n"
    "  call bx_ffi_callback_dispatch\n"
    "  movq 112(%rsp), %rax\n"
    "  movsd 120(%rsp), %xmm0\n"
    "  addq $144, %rsp\n"
    "  popq %rbp\n"
    "  ret\n"
    ".size bx_ffi_cb_trampoline, .-bx_ffi_cb_trampoline\n"
);
void bx_ffi_cb_trampoline(void);
#else
static void bx_ffi_cb_trampoline(void) {}
#endif

/* Generate the executable stub for slot `id` of registry r.  Returns the stub
   address or NULL on failure.  Each registry patches only its own stub page,
   so no lock is needed: only the thread currently executing the owning
   instance resolves slots in it. */
static void *ffi_cb_make_stub(FfiCbRegistry *r, int id) {
    if (mprotect(r->code, r->code_len, PROT_READ | PROT_WRITE) != 0)
        return NULL;
    unsigned char *stub = r->code + (size_t)id * FFI_CB_STUB_BYTES;
    memset(stub, 0x90, FFI_CB_STUB_BYTES);
    uint64_t hdr = (uint64_t)(uintptr_t)&r->hdrs[id];
    uint64_t tramp = (uint64_t)(uintptr_t)&bx_ffi_cb_trampoline;
    unsigned char *w = stub;
    *w++ = 0x49; *w++ = 0xBB;                       /* movabs r11, imm64 */
    memcpy(w, &hdr, 8); w += 8;
    *w++ = 0x49; *w++ = 0xBA;                       /* movabs r10, imm64 */
    memcpy(w, &tramp, 8); w += 8;
    *w++ = 0x41; *w++ = 0xFF; *w++ = 0xE2;          /* jmp *r10 */
    if (mprotect(r->code, r->code_len, PROT_READ | PROT_EXEC) != 0)
        return NULL;
    return stub;
}

static void *ffi_callback_resolve(FfiFunc *f, int cb_type, BloomValue *fn,
                                  VM *vm, int line, int col) {
    (void)f;
    int ci = cb_type - FFI_CALLBACK_BASE;
    if (ci < 0 || ci >= f->ncallbacks) return NULL;
    FfiCallback *cb = &f->callbacks[ci];
    void *chunk = fn->func.chunk;
    void *env = fn->func.closure_env;
    if (cb->last_stub && cb->last_chunk == chunk && cb->last_env == env)
        return cb->last_stub;
    const char *fname = fn->func.name ? fn->func.name : "?";

    FfiCbRegistry *r = ffi_cb_ensure();
    if (!r) {
        error_runtime(vm, line, col,
            "foreign '%s': cannot allocate executable memory for callback trampoline",
            f->name);
    }
    for (int i = 0; i < r->count; i++) {
        FfiCallbackSlot *sl = &r->slots[i];
        if (!sl->used) continue;
        if (sl->chunk != chunk || sl->env != env) continue;
        if (sl->argc != cb->argc || sl->ret_type != cb->ret_type) continue;
        if (strcmp(sl->name, fname) != 0) continue;
        int same = 1;
        for (int k = 0; k < cb->argc; k++)
            if (sl->arg_types[k] != cb->arg_types[k]) { same = 0; break; }
        if (!same) continue;
        cb->last_stub = sl->stub;
        cb->last_chunk = chunk;
        cb->last_env = env;
        return sl->stub;
    }
    if (r->count >= FFI_CB_MAX_SLOTS) {
        error_runtime(vm, line, col,
            "foreign '%s': too many distinct callback functions (limit %d per instance)",
            f->name, FFI_CB_MAX_SLOTS);
    }
    int id = r->count;
    void *stub = ffi_cb_make_stub(r, id);
    if (!stub) {
        error_runtime(vm, line, col,
            "foreign '%s': cannot allocate executable memory for callback trampoline",
            f->name);
    }
    FfiCallbackSlot *sl = &r->slots[id];
    memset(sl, 0, sizeof(*sl));
    sl->used = 1;
    sl->argc = cb->argc;
    sl->ret_type = cb->ret_type;
    sl->has_ret = (cb->ret_type != FFI_NONE);
    for (int k = 0; k < cb->argc; k++) sl->arg_types[k] = cb->arg_types[k];
    sl->chunk = chunk;
    sl->env = env;
    sl->stub = stub;
    snprintf(sl->name, sizeof(sl->name), "%s", fname);
    sl->fn = value_clone(*fn);
    r->count++;
    /* Publish the slot: the header now names this registry (release so a
       dispatcher on any thread sees the fully initialised slot). */
    __atomic_store_n(&r->hdrs[id].owner, (uintptr_t)r, __ATOMIC_RELEASE);
    cb->last_stub = stub;
    cb->last_chunk = chunk;
    cb->last_env = env;
    return stub;
}

/* Free a per-instance callback registry.  bloomx_destroy calls this under
   the instance's memory account BEFORE env_force_free(in->env): the retained
   callback functions and wrapper consts reference the root env, so they must
   be dropped while it is still alive.  (bx_vm_ctx_free calls it as a fallback
   when a context is freed without that path.)  Clears every slot's tombstone
   owner first, then releases the retained callback function values and
   wrapper chunks (their consts, code and env references) under the active
   account and frees the slot array and registry struct.  The header array
   and the stub page stay mapped and rooted, never reused. */
void bx_ffi_cb_registry_free(void *p) {
    FfiCbRegistry *r = (FfiCbRegistry *)p;
    if (!r || r == &g_cb_default) return;
    if (r->hdrs) {
        for (int i = 0; i < FFI_CB_MAX_SLOTS; i++)
            __atomic_store_n(&r->hdrs[i].owner, (uintptr_t)0, __ATOMIC_RELEASE);
    }
    if (r->slots) {
        for (int i = 0; i < r->count; i++) {
            FfiCallbackSlot *sl = &r->slots[i];
            if (!sl->used) continue;
            if (sl->wrap) {
                chunk_free(sl->wrap);   /* drops consts, bx_free's fields */
                free(sl->wrap);         /* Chunk struct itself is plain malloc */
                sl->wrap = NULL;
            }
            value_drop(&sl->fn);
            sl->used = 0;
        }
        free(r->slots);
        r->slots = NULL;
    }
    free(r);
}

/* Build the private wrapper chunk once per slot:
     const fn; const arg0; ...; call argc; halt
   The argument constants are overwritten in place on each dispatch. */
static Chunk *ffi_cb_build_wrap(FfiCallbackSlot *sl) {
    Chunk *wc = (Chunk *)malloc(sizeof(Chunk));
    if (!wc) return NULL;
    chunk_init(wc);
    int nconst = 1 + sl->argc;
    wc->consts = (BloomValue *)bx_calloc((size_t)nconst, sizeof(BloomValue));
    if (!wc->consts) { free(wc); return NULL; }
    wc->const_cap = nconst;
    wc->const_count = nconst;
    wc->consts[0] = value_clone(sl->fn);
    for (int k = 0; k < sl->argc; k++) wc->consts[1 + k] = val_none();
    chunk_emit(wc, OP_CONST, 1);
    chunk_emit(wc, 0, 1);
    for (int k = 0; k < sl->argc; k++) {
        chunk_emit(wc, OP_CONST, 1);
        chunk_emit(wc, (uint8_t)(1 + k), 1);
    }
    chunk_emit(wc, OP_CALL, 1);
    chunk_emit(wc, (uint8_t)sl->argc, 1);
    chunk_emit(wc, OP_HALT, 1);
    return wc;
}

/* Exported entry called by the generated trampoline (and the asm stub
   above) with the slot's tombstone header pointer.  No mutex: the registry
   lookup is the TLS current-context pointer of the executing thread, and
   the call only proceeds when the header's owner is that registry. */
__attribute__((used, noinline))
void bx_ffi_callback_dispatch(void *slot_hdr, const uint64_t *gpr,
                              const double *xmm, uint64_t *out_rax,
                              double *out_xmm0) {
    if (out_rax) *out_rax = 0;
    if (out_xmm0) *out_xmm0 = 0.0;
    if (!slot_hdr) return;
    FfiCbRegistry *r = ffi_cb_current();
    if (!r || !r->slots) return;
    FfiCbHeader *h = (FfiCbHeader *)slot_hdr;
    FfiCbRegistry *owner =
        (FfiCbRegistry *)__atomic_load_n(&h->owner, __ATOMIC_ACQUIRE);
    if (owner != r) return;   /* destroyed, foreign, or not running here */
    uintptr_t diff = (uintptr_t)h - (uintptr_t)r->hdrs;
    if (diff % sizeof(FfiCbHeader)) return;
    size_t id = diff / sizeof(FfiCbHeader);
    if (id >= (size_t)FFI_CB_MAX_SLOTS || (int)id >= r->count) return;
    FfiCallbackSlot *sl = &r->slots[id];
    if (!sl->used) return;
    if (sl->stub != (void *)(r->code + id * FFI_CB_STUB_BYTES)) return;
    /* First error wins; after a fatal (uncatchable limit) abort no further
       callback runs in this foreign call: return zero defaults. */
    if (r->has_error || r->fatal) return;

    BloomValue args[FFI_MAX_ARGS];
    int gi = 0, xi = 0;
    for (int k = 0; k < sl->argc; k++) {
        switch (sl->arg_types[k]) {
            case FFI_INT32:
                args[k] = val_int((long long)(int32_t)(uint32_t)gpr[gi++]);
                break;
            case FFI_INT64:
                args[k] = val_int((long long)gpr[gi++]);
                break;
            case FFI_BOOL:
                args[k] = val_bool((gpr[gi++] & 0xFFu) != 0);
                break;
            case FFI_FLOAT32: {
                float fv = 0.0f;
                uint64_t raw = 0;
                memcpy(&raw, &xmm[xi++], 8);
                uint32_t r32 = (uint32_t)raw;
                memcpy(&fv, &r32, 4);
                args[k] = val_float((double)fv);
                break;
            }
            case FFI_FLOAT64:
                args[k] = val_float(xmm[xi++]);
                break;
            default:
                args[k] = val_none();
                break;
        }
    }

    /* Cached wrapper chunk: const fn; const args...; call argc; halt.
       Only the scalar argument constants change between dispatches; a
       recursive callback has already pushed its arguments before the nested
       dispatch overwrites them, so sharing one chunk per slot is safe. */
    Chunk *wc = sl->wrap;
    if (!wc) {
        wc = ffi_cb_build_wrap(sl);
        if (!wc) {
            ffi_cb_set_error(r, "callback '%s': out of memory", sl->name);
            return;
        }
        sl->wrap = wc;
    }
    for (int k = 0; k < sl->argc; k++) {
        value_drop(&wc->consts[1 + k]);
        wc->consts[1 + k] = args[k];
    }

    BloomValue result = val_none();
    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) == 0) {
        /* The wrapper chunk only does CONST + CALL; the call binds its frame
           to the callback's own captured env.  Passing that env as the
           wrapper's initial env avoids allocating and freeing a throwaway
           root env on every callback (sl->fn keeps it alive). */
        result = vm_run(wc, (Env *)sl->env, NULL, 0);
        error_guard_pop(&guard);
    } else {
        error_guard_pop(&guard);
        /* F2: an uncatchable limit abort (E901) must not become a catchable
           script error.  Mark the registry fatal so later callbacks in this
           foreign call are no-ops; the foreign call site re-raises it as
           uncatchable once C returns.  (C code already running cannot be
           interrupted in-process.) */
        if (error_uncatchable_take()) {
            r->fatal = 1;
            ffi_cb_set_error(r, "%s",
                             g_bx_last_error[0] ? g_bx_last_error
                                                : "callback aborted by a limit error");
        } else {
            ffi_cb_set_error(r, "%s", g_bx_last_error[0] ? g_bx_last_error : "callback raised an error");
        }
        result = val_none();
    }

    if (!r->has_error) {
        switch (sl->ret_type) {
            case FFI_NONE:
                break;
            case FFI_INT32:
                if (result.type != VAL_INT) {
                    ffi_cb_set_error(r, "callback '%s': return value expects int32, got %s",
                                     sl->name, value_type_name(result.type));
                } else if (result.i < INT32_MIN || result.i > INT32_MAX) {
                    ffi_cb_set_error(r, "callback '%s': return value %lld is out of range for int32",
                                     sl->name, result.i);
                } else {
                    *out_rax = (uint64_t)(int64_t)(int32_t)result.i;
                }
                break;
            case FFI_INT64:
                if (result.type != VAL_INT)
                    ffi_cb_set_error(r, "callback '%s': return value expects int64, got %s",
                                     sl->name, value_type_name(result.type));
                else *out_rax = (uint64_t)result.i;
                break;
            case FFI_BOOL:
                if (result.type != VAL_BOOL)
                    ffi_cb_set_error(r, "callback '%s': return value expects bool, got %s",
                                     sl->name, value_type_name(result.type));
                else *out_rax = result.b ? 1u : 0u;
                break;
            case FFI_FLOAT32:
                if (result.type != VAL_FLOAT) {
                    ffi_cb_set_error(r, "callback '%s': return value expects float32, got %s",
                                     sl->name, value_type_name(result.type));
                } else {
                    float fv = (float)result.f;
                    uint32_t bits = 0;
                    uint64_t raw = 0;
                    memcpy(&bits, &fv, 4);
                    raw = bits;
                    memcpy(out_xmm0, &raw, 8);
                }
                break;
            case FFI_FLOAT64:
                if (result.type != VAL_FLOAT)
                    ffi_cb_set_error(r, "callback '%s': return value expects float64, got %s",
                                     sl->name, value_type_name(result.type));
                else *out_xmm0 = result.f;
                break;
            default:
                break;
        }
    }
    value_drop(&result);
}

/* Type-check all arguments up front (no allocation, nothing written, C not
   called), then convert and call.  Gate 3a adds: `out T` parameters (private
   zeroed scratch cells + copy-back after the call), `handle` arguments/returns
   (opaque generation-tagged tokens resolved through the handle table), and
   `handle consumes` parameters (retire the handle after the call returns).
   Validation errors are catchable BloomX runtime errors raised BEFORE C is
   entered.  After the C call returns nothing below can raise. */
/* Resolve `name` like env_get_ptr, also reporting the owning env so the
   out-parameter copy-back can detect whether that env's table was resized
   while C was running (a callback adding bindings to the same env would move
   the values array and invalidate a saved BloomValue*). */
static BloomValue *ffi_env_get_slot(Env *env, const char *name, Env **owner) {
    for (Env *cur = env; cur; cur = cur->parent) {
        BloomValue *p = env_get_ptr_local(cur, name);
        if (p) {
            if (owner) *owner = cur;
            return p;
        }
    }
    return NULL;
}

void ffi_invoke(VM *vm, Env *env, BloomValue *fn, BloomValue *args, int argc,
                int line, int col, BloomValue *out) {
    FfiFunc *f = (FfiFunc *)ffi_foreign_ptr(fn);
    if (!f) error_runtime(vm, line, col, "foreign call: missing function metadata");
    if (argc != f->argc) {
        /* OP_CALL already checks this; defensive. */
        error_runtime(vm, line, col, "wrong number of arguments");
    }

    uint64_t    cell[FFI_MAX_ARGS];         /* out scratch cells (zeroed) */
    BloomValue *out_slot[FFI_MAX_ARGS];     /* variable each out param writes */
    Env        *out_owner[FFI_MAX_ARGS];    /* env owning each out slot */
    BloomValue *out_tbl[FFI_MAX_ARGS];      /* owner->values when resolved */
    int         out_cap[FFI_MAX_ARGS];      /* owner->capacity when resolved */
    void       *hptr[FFI_MAX_ARGS];         /* C pointer of each handle arg */
    char       *copies[FFI_MAX_ARGS];        /* heap copies of long string args */
    char        small_copy[FFI_MAX_ARGS][128];   /* copy-in for short strings */
    unsigned char *in_bufs[FFI_MAX_ARGS];    /* Gate 3a-2 copy-in arrays (>128 B) */
    unsigned char small_in_list[FFI_MAX_ARGS][128]; /* shorter copy-in arrays */
    unsigned char *out_bufs[FFI_MAX_ARGS];   /* Gate 3b out-struct scratch */
    unsigned char struct_buf[FFI_MAX_ARGS][64];     /* validated+packed by-value/in structs */
    unsigned char out_struct_buf[FFI_MAX_ARGS][64]; /* zeroed out-struct scratch */
    void *cb_ptr[FFI_MAX_ARGS];              /* Gate 3c callback code pointers */
    int need_handles = 0;
    int any_copies = 0;
    int any_in = 0;

    for (int i = 0; i < argc; i++) {
        out_slot[i] = NULL;
        out_owner[i] = NULL;
        out_tbl[i] = NULL;
        out_cap[i] = 0;
        hptr[i] = NULL;
        copies[i] = NULL;
        in_bufs[i] = NULL;
        out_bufs[i] = NULL;
        cb_ptr[i] = NULL;
    }

    /* ── Validation ─────────────────────────────────────────────────────── */
    for (int i = 0; i < argc; i++) {
        const char *pname = (fn->func.param_names && fn->func.param_names[i])
                                ? fn->func.param_names[i] : "?";
        int want  = f->arg_types[i];
        int flags = f->arg_flags[i];

        if (ffi_type_is_struct(want)) {
            int si = want - FFI_STRUCT_BASE;
            if (si < 0 || si >= f->nstructs)
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') has an unknown struct type",
                    f->name, i + 1, pname);
            const FfiStruct *st = &f->structs[si];
            if (flags & FFI_ARG_OUT) {
                if (args[i].type != VAL_REF) {
                    error_runtime(vm, line, col,
                        "foreign '%s': argument %d ('%s') is an out parameter and expects '&variable'",
                        f->name, i + 1, pname);
                }
                const char *vname = args[i].ref ? args[i].ref : "?";
                Env *owner = NULL;
                BloomValue *slot = env ? ffi_env_get_slot(env, vname, &owner) : NULL;
                if (!slot)
                    error_runtime(vm, line, col, "undefined variable '%s'", vname);
                ffi_struct_check_map(vm, line, col, f, i + 1, pname, st, slot,
                                     NULL);
                out_slot[i] = slot;
                out_owner[i] = owner;
                out_tbl[i] = owner ? owner->values : NULL;
                out_cap[i] = owner ? owner->capacity : 0;
                continue;
            }
            /* By-value and `in Struct`: a map with exact keys and types;
               validate and pack into a stack buffer in one pass. */
            ffi_struct_check_map(vm, line, col, f, i + 1, pname, st, &args[i],
                                 struct_buf[i]);
            continue;
        }
        if (ffi_type_is_callback(want)) {
            int ci = want - FFI_CALLBACK_BASE;
            if (ci < 0 || ci >= f->ncallbacks)
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') has an unknown callback type",
                    f->name, i + 1, pname);
            const FfiCallback *cb = &f->callbacks[ci];
            if (args[i].type != VAL_FUNC) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') expects callback %s, got %s",
                    f->name, i + 1, pname, cb->name,
                    value_type_name(args[i].type));
            }
            if (ffi_is_foreign(&args[i])) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') expects callback %s, got foreign function",
                    f->name, i + 1, pname, cb->name);
            }
            if (args[i].func.pcount < cb->argc || args[i].func.min_args > cb->argc) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') callback %s expects a function with %d parameter(s)",
                    f->name, i + 1, pname, cb->name, cb->argc);
            }
            continue;
        }

        if (flags & FFI_ARG_OUT) {
            /* `out T` position: the argument must be an `&variable` marker and
               the variable's current type must match T.  Its current value is
               NOT passed to C (the scratch cell is zeroed). */
            if (args[i].type != VAL_REF) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') is an out parameter and expects '&variable'",
                    f->name, i + 1, pname);
            }
            const char *vname = args[i].ref ? args[i].ref : "?";
            Env *owner = NULL;
            BloomValue *slot = env ? ffi_env_get_slot(env, vname, &owner) : NULL;
            if (!slot)
                error_runtime(vm, line, col, "undefined variable '%s'", vname);
            int ok;
            switch (want) {
                case FFI_INT32:
                case FFI_INT64:   ok = (slot->type == VAL_INT);   break;
                case FFI_FLOAT32:
                case FFI_FLOAT64: ok = (slot->type == VAL_FLOAT); break;
                case FFI_BOOL:    ok = (slot->type == VAL_BOOL);  break;
                case FFI_HANDLE:  ok = (slot->type == VAL_HANDLE ||
                                        slot->type == VAL_NONE);  break;
                default:          ok = 0; break;
            }
            if (!ok) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') expects %s, got %s",
                    f->name, i + 1, pname, FFI_TYPE_NAMES[want],
                    value_type_name(slot->type));
            }
            out_slot[i] = slot;
            out_owner[i] = owner;
            out_tbl[i] = owner ? owner->values : NULL;
            out_cap[i] = owner ? owner->capacity : 0;
            cell[i] = 0;            /* C reads *out before writing -> sees 0 */
            if (want == FFI_HANDLE) need_handles++;
            continue;
        }

        if (flags & FFI_ARG_IN) {
            /* Gate 3a-2: `in T` takes a BloomX list of exact scalar values.
               Every element is checked before C is called; the list is never
               passed to C, only a private copy is. */
            if (args[i].type != VAL_LIST) {
                error_runtime(vm, line, col,
                    "foreign '%s': argument %d ('%s') expects list, got %s",
                    f->name, i + 1, pname, value_type_name(args[i].type));
            }
            BloomValue *items = args[i].list.items;
            int n = args[i].list.len;
            for (int k = 0; k < n; k++) {
                BloomValue *e = &items[k];
                int ok = 0;
                switch (want) {
                    case FFI_INT32:
                        if (e->type == VAL_INT) {
                            if (e->i < INT32_MIN || e->i > INT32_MAX) {
                                error_runtime(vm, line, col,
                                    "foreign '%s': argument %d ('%s') element %d value %lld is out of range for int32",
                                    f->name, i + 1, pname, k, e->i);
                            }
                            ok = 1;
                        }
                        break;
                    case FFI_INT64:
                        ok = (e->type == VAL_INT);
                        break;
                    case FFI_FLOAT32:
                    case FFI_FLOAT64:
                        ok = (e->type == VAL_FLOAT);
                        break;
                    default:
                        break;
                }
                if (!ok) {
                    error_runtime(vm, line, col,
                        "foreign '%s': argument %d ('%s') element %d expects %s, got %s",
                        f->name, i + 1, pname, k, FFI_TYPE_NAMES[want],
                        value_type_name(e->type));
                }
            }
            continue;
        }

        if (args[i].type == VAL_REF) {
            error_runtime(vm, line, col,
                "foreign '%s': argument %d ('%s') is not an out parameter",
                f->name, i + 1, pname);
        }

        int ok = 0;
        switch (want) {
            case FFI_INT32:
                if (args[i].type == VAL_INT) {
                    if (args[i].i < INT32_MIN || args[i].i > INT32_MAX) {
                        error_runtime(vm, line, col,
                            "foreign '%s': argument %d ('%s') value %lld is out of range for int32",
                            f->name, i + 1, pname, args[i].i);
                    }
                    ok = 1;
                }
                break;
            case FFI_INT64:
                ok = (args[i].type == VAL_INT);
                break;
            case FFI_FLOAT32:
            case FFI_FLOAT64:
                ok = (args[i].type == VAL_FLOAT);
                break;
            case FFI_BOOL:
                ok = (args[i].type == VAL_BOOL);
                break;
            case FFI_STR:
                ok = (args[i].type == VAL_STR);
                break;
            case FFI_HANDLE:
                if (args[i].type == VAL_NONE) {
                    hptr[i] = NULL;                  /* none -> NULL */
                    ok = 1;
                } else if (args[i].type == VAL_HANDLE) {
                    BxFfiHandleSlot *hs = ffi_handle_slot(args[i].h);
                    if (!hs) {
                        error_runtime(vm, line, col,
                            "foreign '%s': argument %d ('%s') handle is no longer valid (destroyed by '%s')",
                            f->name, i + 1, pname,
                            ffi_handle_destroyer(args[i].h));
                    }
                    hptr[i] = hs->ptr;
                    ok = 1;
                }
                break;
            default:
                break;
        }
        if (!ok) {
            error_runtime(vm, line, col,
                "foreign '%s': argument %d ('%s') expects %s, got %s",
                f->name, i + 1, pname,
                FFI_TYPE_NAMES[want], value_type_name(args[i].type));
        }
    }

    /* Gate 3c: resolve/register every callback slot BEFORE any temporary
       allocation and before C runs, so a slot or stub allocation failure is a
       clean pre-call error. */
    for (int i = 0; i < argc; i++) {
        if (ffi_type_is_callback(f->arg_types[i])) {
            cb_ptr[i] = ffi_callback_resolve(f, f->arg_types[i], &args[i],
                                             vm, line, col);
        }
    }

    /* Reserve handle-table capacity BEFORE C runs, so registering a returned
       handle or an `out handle` after the call cannot fail. */
    if (f->ret_type == FFI_HANDLE) need_handles++;
    if (need_handles > 0 && ffi_handle_reserve((size_t)need_handles) != 0) {
        error_runtime(vm, line, col,
            "foreign '%s': cannot track handle (out of memory or the %u-handle limit)",
            f->name, (unsigned)BX_FFI_MAX_HANDLES);
    }

    /* ── Marshalling (allocations here can still fail cleanly; C not called yet) */
    /* F3: the copy-in buffers are charged to the instance budget (bx_malloc),
       so one of them crossing the budget raises E901 partway through
       marshalling.  This guard releases any copies already made before the
       error unwinds (ffi_free_temps is idempotent).  It is popped before the
       C call: a longjmp must never cross foreign C frames. */
    ErrorGuard marshal_guard;
    error_guard_push(&marshal_guard);
    if (setjmp(marshal_guard.jmp) != 0) {
        error_guard_pop(&marshal_guard);
        ffi_free_temps(copies, in_bufs, argc);
        error_rethrow();
    }
    uint64_t gpr[6] = {0, 0, 0, 0, 0, 0};
    uint64_t xmm[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t single_mask = 0;
    int gi = 0, xi = 0;

    for (int i = 0; i < argc; i++) {
        int want  = f->arg_types[i];
        int flags = f->arg_flags[i];
        if (ffi_type_is_struct(want)) {
            const FfiStruct *st = &f->structs[want - FFI_STRUCT_BASE];
            if (flags & FFI_ARG_OUT) {
                unsigned char *buf = out_struct_buf[i];
                memset(buf, 0, (size_t)st->size);
                out_bufs[i] = buf;
                gpr[gi++] = (uint64_t)(uintptr_t)buf;
            } else if (flags & FFI_ARG_IN) {
                gpr[gi++] = (uint64_t)(uintptr_t)struct_buf[i];
            } else {
                unsigned char *tmp = struct_buf[i];
                for (int e = 0; e < st->neight; e++) {
                    uint64_t bits = 0;
                    int remain = st->size - e * 8;
                    size_t n = remain < 8 ? (size_t)remain : 8u;
                    memcpy(&bits, tmp + e * 8, n);
                    if (st->eight[e] == 0) gpr[gi++] = bits;
                    else xmm[xi++] = bits;
                }
            }
            continue;
        }
        if (ffi_type_is_callback(want)) {
            gpr[gi++] = (uint64_t)(uintptr_t)cb_ptr[i];
            continue;
        }
        if (flags & FFI_ARG_OUT) {
            /* address of this call's private zeroed scratch cell */
            gpr[gi++] = (uint64_t)(uintptr_t)&cell[i];
            continue;
        }
        if (flags & FFI_ARG_IN) {
            /* Gate 3a-2: copy the validated list into a private contiguous
               C array.  Empty lists get the address of a static zeroed dummy
               element (never NULL) so C libraries that reject NULL work. */
            static uint64_t ffi_in_dummy[2] = {0, 0};
            const BloomValue *lst = &args[i];
            int n = lst->list.len;
            void *addr;
            if (n == 0) {
                addr = (void *)ffi_in_dummy;
            } else {
                size_t esz = (want == FFI_INT32 || want == FFI_FLOAT32) ? 4u : 8u;
                size_t bytes = (size_t)n * esz;
                unsigned char *buf;
                if (bytes <= sizeof(small_in_list[0])) {
                    buf = small_in_list[i];
                } else {
                    buf = (unsigned char *)bx_malloc(bytes);
                    if (!buf) {
                        ffi_free_temps(copies, in_bufs, argc);
                        error_runtime(vm, line, col,
                                      "foreign '%s': out of memory copying list argument",
                                      f->name);
                    }
                    in_bufs[i] = buf;
                }
                for (int k = 0; k < n; k++) {
                    BloomValue *e = &lst->list.items[k];
                    unsigned char *dst = buf + (size_t)k * esz;
                    if (want == FFI_INT32) {
                        int32_t v = (int32_t)e->i;
                        memcpy(dst, &v, 4);
                    } else if (want == FFI_INT64) {
                        int64_t v = (int64_t)e->i;
                        memcpy(dst, &v, 8);
                    } else if (want == FFI_FLOAT32) {
                        float v = (float)e->f;
                        memcpy(dst, &v, 4);
                    } else {
                        double v = e->f;
                        memcpy(dst, &v, 8);
                    }
                }
                any_in = 1;
                addr = buf;
            }
            gpr[gi++] = (uint64_t)(uintptr_t)addr;
            continue;
        }
        switch (want) {
            case FFI_INT32:
                gpr[gi++] = (uint64_t)(int64_t)(int32_t)args[i].i;
                break;
            case FFI_INT64:
                gpr[gi++] = (uint64_t)args[i].i;
                break;
            case FFI_FLOAT32: {
                float fv = (float)args[i].f;
                uint32_t bits = 0;
                memcpy(&bits, &fv, sizeof(bits));
                xmm[xi] = (uint64_t)bits;
                single_mask |= (1u << xi);
                xi++;
                break;
            }
            case FFI_FLOAT64: {
                uint64_t bits = 0;
                memcpy(&bits, &args[i].f, sizeof(bits));
                xmm[xi] = bits;
                xi++;
                break;
            }
            case FFI_BOOL:
                gpr[gi++] = args[i].b ? 1u : 0u;
                break;
            case FFI_STR: {
                /* Copy-in: C gets a private buffer, never a BloomX string
                   pointer.  Long strings (>127 B) are charged to the
                   instance budget (bx_malloc, F3). */
                const char *s = args[i].s ? args[i].s : "";
                size_t len = (size_t)bx_str_byte_len(args[i].s);
                char *copy;
                if (len + 1 <= sizeof(small_copy[i])) {
                    copy = small_copy[i];
                } else {
                    copy = (char *)bx_malloc(len + 1);
                    if (!copy) {
                        ffi_free_temps(copies, in_bufs, argc);
                        error_runtime(vm, line, col,
                                      "foreign '%s': out of memory copying string argument",
                                      f->name);
                    }
                    copies[i] = copy;
                    any_copies = 1;
                }
                memcpy(copy, s, len + 1);
                gpr[gi++] = (uint64_t)(uintptr_t)copy;
                break;
            }
            case FFI_HANDLE:
                /* resolved C pointer, or NULL for none */
                gpr[gi++] = (uint64_t)(uintptr_t)hptr[i];
                break;
            default:
                break;
        }
    }
    error_guard_pop(&marshal_guard);

    FfiCallResult cres;
    memset(&cres, 0, sizeof(cres));
    uint64_t rax = 0;
    double xmm0 = 0.0;
#if defined(__x86_64__) && !defined(_WIN32)
    /* Clear errno before the call so ffi.errno() reports only what this C
       function (or the C functions it calls) set, never stale loader state.
       Capture it immediately on return, before BloomX's own bookkeeping can
       touch errno.  Read the library's own errno (see errno_loc in ffi_bind):
       a statically linked bloomx has a different errno than a shared C
       library linked against libc.so. */
    int *errno_cell = f->errno_cell ? f->errno_cell : &errno;
    *errno_cell = 0;
    ffi_callback_clear_error();
    if (xi > 0) single_mask |= 0x80000000u;   /* tell the trampoline XMM is live */
    bx_ffi_call_x64(f->sym, gpr, xmm, single_mask, &cres);
    g_last_ffi_errno = *errno_cell;
#else
    (void)single_mask; (void)gpr; (void)xmm;
    ffi_free_temps(copies, in_bufs, argc);
    error_runtime(vm, line, col, "foreign calls are only supported on x86-64");
#endif
    /* Gate 3c: a callback error was caught and stored while C was running;
       free this call's temporaries and re-raise it now, before converting a
       result or writing back out-parameters, so no partial update leaks. */
    {
        char cberr[512];
        int cb_fatal = 0;
        if (ffi_callback_take_error(cberr, sizeof(cberr), &cb_fatal)) {
            ffi_free_temps(copies, in_bufs, argc);
            /* F2: callback stopped by an uncatchable limit error: re-raise it
               as uncatchable so script try/catch cannot swallow it.  The
               original message and code are still in g_bx_last_error*. */
            if (cb_fatal) error_rethrow_uncatchable();
            error_runtime(vm, line, col, "%s", cberr);
        }
    }
    rax = cres.rax;
    xmm0 = cres.xmm0;
    /* Everything below runs after C returned, but it is NOT error-free:
       converting a `-> str` result calls val_str / bx_str_alloc, which can
       raise the uncatchable memory-limit error (E901). */

    /* F1: steps 1-3 below can still raise — val_str()/ffi_struct_to_map()
       allocate counted memory and can hit the memory limit (E901), and
       out-parameter writeback can raise too.  Without this guard such a
       longjmp skips ffi_free_temps() and leaks every long string copy
       (copies[]) and list copy-in buffer (in_bufs[]) of this call.  Both
       arrays are filled before the guard is pushed, so they are still valid
       after the longjmp. */
    ErrorGuard conv_guard;
    error_guard_push(&conv_guard);
    if (setjmp(conv_guard.jmp) != 0) {
        error_guard_pop(&conv_guard);
        ffi_free_temps(copies, in_bufs, argc);
        error_rethrow();
    }

    /* 1. Convert the result BEFORE freeing the argument copies: a C function
          declared `-> str` may return a pointer into one of its input buffers
          (e.g. strchr), and copy-out must happen while that buffer is alive.
          No C pointer is ever stored in a BloomValue. */
    if (ffi_type_is_struct(f->ret_type)) {
        const FfiStruct *st = &f->structs[f->ret_type - FFI_STRUCT_BASE];
        unsigned char rbuf[16];
        memset(rbuf, 0, sizeof(rbuf));
        int rg = 0, rx = 0;
        for (int e = 0; e < st->neight && e < 2; e++) {
            uint64_t bits = 0;
            if (st->eight[e] == 0) {
                bits = (rg++ == 0) ? cres.rax : cres.rdx;
            } else {
                double dv = (rx++ == 0) ? cres.xmm0 : cres.xmm1;
                memcpy(&bits, &dv, 8);
            }
            int remain = st->size - e * 8;
            size_t n = remain < 8 ? (size_t)remain : 8u;
            memcpy(rbuf + e * 8, &bits, n);
        }
        *out = ffi_struct_to_map(st, rbuf);
    } else
    switch (f->ret_type) {
        case FFI_INT32:
            *out = val_int((long long)(int32_t)(uint32_t)rax);
            break;
        case FFI_INT64:
            *out = val_int((long long)rax);
            break;
        case FFI_FLOAT32: {
            /* The trampoline stores xmm0's low 64 bits; the low 32 are the
               float32 return value. */
            float fv = 0.0f;
            uint32_t raw = 0;
            memcpy(&raw, &xmm0, sizeof(raw));
            memcpy(&fv, &raw, sizeof(fv));
            *out = val_float((double)fv);
            break;
        }
        case FFI_FLOAT64:
            *out = val_float(xmm0);
            break;
        case FFI_BOOL:
            *out = val_bool((rax & 0xFF) != 0);
            break;
        case FFI_STR: {
            /* Copy-out: NULL becomes none; otherwise copy the NUL-terminated
               C string once into a BloomX string (bytes after an embedded
               NUL are not seen, as in C). */
            const char *s = (const char *)(uintptr_t)rax;
            *out = s ? val_str(s) : val_none();
            break;
        }
        case FFI_HANDLE: {
            /* NULL -> none; otherwise the pointer is entered into the handle
               table and the value carries only the opaque token. */
            void *p = (void *)(uintptr_t)rax;
            *out = p ? val_handle(ffi_handle_register(p)) : val_none();
            break;
        }
        case FFI_NONE:
        default:
            *out = val_none();
            break;
    }

    /* Out slots were resolved before C ran.  If a callback somehow resized
       the owning env's table in the meantime, the saved BloomValue* would
       dangle: detect the moved table (two cheap comparisons) and re-resolve
       by name.  No change means the pointer is still the same binding. */
    for (int i = 0; i < argc; i++) {
        if (!out_slot[i]) continue;
        Env *o = out_owner[i];
        if (o && (o->values != out_tbl[i] || o->capacity != out_cap[i]))
            out_slot[i] = env ? env_get_ptr(env, args[i].ref ? args[i].ref : "?") : NULL;
    }

    /* 2. Out-parameter copy-back, left to right (same variable twice: the
          later parameter wins).  `out handle` registers the pointer like a
          handle return (NULL -> none). */
    for (int i = 0; i < argc; i++) {
        if (!(f->arg_flags[i] & FFI_ARG_OUT) || !out_slot[i]) continue;
        BloomValue nv;
        switch (f->arg_types[i]) {
            case FFI_INT32: {
                int32_t v32 = 0;
                uint32_t raw = (uint32_t)(cell[i] & 0xFFFFFFFFu);
                memcpy(&v32, &raw, sizeof(v32));
                nv = val_int((long long)v32);
                break;
            }
            case FFI_INT64: {
                int64_t v64 = 0;
                uint64_t raw = cell[i];
                memcpy(&v64, &raw, sizeof(v64));
                nv = val_int((long long)v64);
                break;
            }
            case FFI_BOOL:
                nv = val_bool((cell[i] & 0xFFu) != 0);
                break;
            case FFI_FLOAT32: {
                float fv = 0.0f;
                uint32_t raw = (uint32_t)(cell[i] & 0xFFFFFFFFu);
                memcpy(&fv, &raw, sizeof(fv));
                nv = val_float((double)fv);
                break;
            }
            case FFI_FLOAT64: {
                double dv = 0.0;
                uint64_t raw = cell[i];
                memcpy(&dv, &raw, sizeof(dv));
                nv = val_float(dv);
                break;
            }
            case FFI_HANDLE: {
                void *p = (void *)(uintptr_t)cell[i];
                nv = p ? val_handle(ffi_handle_register(p)) : val_none();
                break;
            }
            default:
                nv = val_none();
                break;
        }
        value_drop(out_slot[i]);
        *out_slot[i] = nv;
    }

    /* 2b. Gate 3b: out-struct copy-back.  The variable's map is replaced by
           a fresh map built from the private scratch buffer. */
    for (int i = 0; i < argc; i++) {
        if (!out_bufs[i] || !out_slot[i]) continue;
        const FfiStruct *st = &f->structs[f->arg_types[i] - FFI_STRUCT_BASE];
        ffi_struct_store_map(st, out_bufs[i], out_slot[i]);
    }

    /* 3. `consumes`: retire every handle passed in a consuming position.
          Conservative: happens even if C returned an error code, because C
          may have freed the object before failing.  Runs after the return
          value and out cells were converted, so a function that returns or
          outputs the same pointer still yields a fresh, live handle. */
    for (int i = 0; i < argc; i++) {
        if (!(f->arg_flags[i] & FFI_ARG_CONSUMES)) continue;
        if (args[i].type == VAL_HANDLE)
            ffi_handle_retire(args[i].h, f->name);
    }

    ffi_free_temps(copies, in_bufs, argc);
    error_guard_pop(&conv_guard);
    (void)any_in; (void)any_copies;
}

/* ── Phase 2: fast path for plain scalar/handle signatures ────────────────
   The common case: fixed arity, scalar (int32/int64/float32/float64/bool/
   str) and handle parameters, no out/in/consumes flags, no structs or
   callbacks, scalar/handle/none return.  Performs the same validation and
   conversion as ffi_invoke without the general-case scratch arrays.  It is
   a success-path shortcut ONLY: any type mismatch, invalid handle, long
   string copy, allocation failure or unsupported shape returns 0 before C
   is called, and the caller then runs ffi_invoke, which stays the single
   source of truth for error messages and edge cases.  Short string
   arguments (<= 127 bytes) are copied into a stack buffer; longer ones take
   the ffi_invoke path. */
int ffi_try_fast_call(VM *vm, const void *ffi_ptr, BloomValue *args, int argc,
                      int line, int col, BloomValue *out) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    if (!f || !args || !out || argc != f->argc) return 0;
    /* FFI_NONE is 7 (> FFI_HANDLE 6); only struct/callback ids are above it. */
    if (f->ret_type > FFI_NONE) return 0;          /* struct/callback return */
#if !defined(__x86_64__) || defined(_WIN32)
    (void)vm; (void)line; (void)col;
    return 0;
#else
    uint64_t gpr[6] = {0, 0, 0, 0, 0, 0};
    uint64_t xmm[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    char small_copy[FFI_MAX_ARGS][128];
    uint32_t single_mask = 0;
    int gi = 0, xi = 0;

    for (int i = 0; i < argc; i++) {
        int want = f->arg_types[i];
        if (want > FFI_HANDLE || f->arg_flags[i] != 0) return 0;
        BloomValue *a = &args[i];
        switch (want) {
            case FFI_INT32:
                if (a->type != VAL_INT || a->i < INT32_MIN || a->i > INT32_MAX)
                    return 0;
                gpr[gi++] = (uint64_t)(int64_t)(int32_t)a->i;
                break;
            case FFI_INT64:
                if (a->type != VAL_INT) return 0;
                gpr[gi++] = (uint64_t)a->i;
                break;
            case FFI_FLOAT32: {
                if (a->type != VAL_FLOAT) return 0;
                float fv = (float)a->f;
                uint32_t bits = 0;
                memcpy(&bits, &fv, sizeof(bits));
                xmm[xi] = (uint64_t)bits;
                single_mask |= (1u << xi);
                xi++;
                break;
            }
            case FFI_FLOAT64: {
                if (a->type != VAL_FLOAT) return 0;
                uint64_t bits = 0;
                memcpy(&bits, &a->f, sizeof(bits));
                xmm[xi++] = bits;
                break;
            }
            case FFI_BOOL:
                if (a->type != VAL_BOOL) return 0;
                gpr[gi++] = a->b ? 1u : 0u;
                break;
            case FFI_STR: {
                if (a->type != VAL_STR) return 0;
                const char *s = a->s ? a->s : "";
                size_t len = (size_t)bx_str_byte_len(a->s);
                if (len + 1 > sizeof(small_copy[i])) return 0;
                memcpy(small_copy[i], s, len + 1);
                gpr[gi++] = (uint64_t)(uintptr_t)small_copy[i];
                break;
            }
            case FFI_HANDLE: {
                void *p;
                if (a->type == VAL_NONE) {
                    p = NULL;
                } else if (a->type == VAL_HANDLE) {
                    BxFfiHandleSlot *hs = ffi_handle_slot(a->h);
                    if (!hs) return 0;     /* ffi_invoke reports destroyed handle */
                    p = hs->ptr;
                } else {
                    return 0;
                }
                gpr[gi++] = (uint64_t)(uintptr_t)p;
                break;
            }
            default:
                return 0;
        }
    }

    /* Reserve handle-table capacity BEFORE C runs, as ffi_invoke does. */
    if (f->ret_type == FFI_HANDLE && ffi_handle_reserve(1) != 0) return 0;

    int *errno_cell = f->errno_cell ? f->errno_cell : &errno;
    *errno_cell = 0;
    ffi_callback_clear_error();
    if (xi > 0) single_mask |= 0x80000000u;   /* tell the trampoline XMM is live */
    FfiCallResult cres;
    memset(&cres, 0, sizeof(cres));
    bx_ffi_call_x64(f->sym, gpr, xmm, single_mask, &cres);
    g_last_ffi_errno = *errno_cell;

    {
        char cberr[512];
        int cb_fatal = 0;
        /* F2: no callback-typed arguments pass this fast path, but C can
           still invoke a callback registered by an earlier call; a fatal
           (uncatchable limit) abort is re-raised as uncatchable. */
        if (ffi_callback_take_error(cberr, sizeof(cberr), &cb_fatal)) {
            if (cb_fatal) error_rethrow_uncatchable();
            error_runtime(vm, line, col, "%s", cberr);
        }
    }

    uint64_t rax = cres.rax;
    double xmm0 = cres.xmm0;
    switch (f->ret_type) {
        case FFI_INT32:
            *out = val_int((long long)(int32_t)(uint32_t)rax);
            break;
        case FFI_INT64:
            *out = val_int((long long)rax);
            break;
        case FFI_FLOAT32: {
            float fv = 0.0f;
            uint32_t raw = 0;
            memcpy(&raw, &xmm0, sizeof(raw));
            memcpy(&fv, &raw, sizeof(fv));
            *out = val_float((double)fv);
            break;
        }
        case FFI_FLOAT64:
            *out = val_float(xmm0);
            break;
        case FFI_BOOL:
            *out = val_bool((rax & 0xFF) != 0);
            break;
        case FFI_STR: {
            const char *s = (const char *)(uintptr_t)rax;
            *out = s ? val_str(s) : val_none();
            break;
        }
        case FFI_HANDLE: {
            void *p = (void *)(uintptr_t)rax;
            *out = p ? val_handle(ffi_handle_register(p)) : val_none();
            break;
        }
        default:
            *out = val_none();
            break;
    }
    return 1;
#endif
}

/* ── Native JIT support ─────────────────────────────────────────────────── */

/* Gate 4: direct call helper for the native JIT.  Mirrors ffi_invoke's
   conversion, errno capture and result conversion, but takes one 64-bit slot
   per argument (scalars: value/bit pattern; float32/float64: double bit
   pattern; str: const char*, NULL treated as "").  On success returns 0 and
   writes the declared return: scalars (bool 0/1) or the double bit pattern
   into *out_bits, and a new refcounted BloomX string (or NULL for none) into
   *out_str.  Returns 1 when an out-of-line string argument copy could not be
   allocated (nothing is called); callers report the VM's OOM message. */
int ffi_jit_call(const void *ffi_ptr, const uint64_t *argbits,
                 uint64_t *out_bits, char **out_str) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    if (out_bits) *out_bits = 0;
    if (out_str) *out_str = NULL;
    if (!f || !argbits) return 0;

    uint64_t gpr[6] = {0, 0, 0, 0, 0, 0};
    uint64_t xmm[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t single_mask = 0;
    char *copies[FFI_MAX_ARGS] = {0};
    char small_copy[FFI_MAX_ARGS][128];
    int any_copies = 0;
    int gi = 0, xi = 0;

    /* F3: copy-in buffers are charged to the instance budget (bx_malloc), so
       a copy-in that would cross the budget raises E901 here, before C runs.
       This guard releases the copies already made on that unwind; it is
       popped before the C call (longjmp must not cross foreign C frames). */
    ErrorGuard ci_guard;
    error_guard_push(&ci_guard);
    if (setjmp(ci_guard.jmp) != 0) {
        error_guard_pop(&ci_guard);
        ffi_free_jit_copies(copies, (int)f->argc);
        error_rethrow();
    }

    for (int i = 0; i < f->argc; i++) {
        switch (f->arg_types[i]) {
            case FFI_INT32:
                gpr[gi++] = (uint64_t)(int64_t)(int32_t)argbits[i];
                break;
            case FFI_INT64:
                gpr[gi++] = argbits[i];
                break;
            case FFI_FLOAT32: {
                double d = 0.0;
                float fv;
                uint32_t bits = 0;
                memcpy(&d, &argbits[i], sizeof(d));
                fv = (float)d;
                memcpy(&bits, &fv, sizeof(bits));
                xmm[xi] = (uint64_t)bits;
                single_mask |= (1u << xi);
                xi++;
                break;
            }
            case FFI_FLOAT64:
                xmm[xi++] = argbits[i];
                break;
            case FFI_BOOL:
                gpr[gi++] = argbits[i] ? 1u : 0u;
                break;
            case FFI_HANDLE:
                /* Caller already resolved the token to a live C pointer, or
                   NULL for none. */
                gpr[gi++] = argbits[i];
                break;
            case FFI_STR: {
                /* Copy-in, identical to ffi_invoke: C never sees a BloomX
                   string pointer. */
                const char *s = (const char *)(uintptr_t)argbits[i];
                size_t len;
                char *copy;
                len = (size_t)bx_str_byte_len(s);
                if (!s) s = "";
                if (len + 1 <= sizeof(small_copy[i])) {
                    copy = small_copy[i];
                } else {
                    copy = (char *)bx_malloc(len + 1);
                    if (!copy) {
                        ffi_free_jit_copies(copies, (int)f->argc);
                        return 1;
                    }
                    copies[i] = copy;
                    any_copies = 1;
                }
                memcpy(copy, s, len + 1);
                gpr[gi++] = (uint64_t)(uintptr_t)copy;
                break;
            }
            default:
                break;
        }
    }

    error_guard_pop(&ci_guard);

    uint64_t rax = 0;
    double xmm0 = 0.0;
#if defined(__x86_64__) && !defined(_WIN32)
    int *errno_cell = f->errno_cell ? f->errno_cell : &errno;
    *errno_cell = 0;
    ffi_callback_clear_error();
    if (xi > 0) single_mask |= 0x80000000u;
    FfiCallResult jres;
    memset(&jres, 0, sizeof(jres));
    bx_ffi_call_x64(f->sym, gpr, xmm, single_mask, &jres);
    rax = jres.rax;
    xmm0 = jres.xmm0;
    g_last_ffi_errno = *errno_cell;
#else
    (void)single_mask; (void)gpr; (void)xmm;
    if (any_copies)
        ffi_free_jit_copies(copies, (int)f->argc);
    return 2;
#endif
    /* F5: a BloomX callback invoked by C may have raised while the foreign
       call ran.  ffi_invoke and ffi_try_fast_call re-raise it; this helper
       has no source location of its own, so the message is stashed for the
       JIT cold block (kind 5) and status 3 is returned. */
    {
        char cberr[512];
        int cb_fatal = 0;
        if (ffi_callback_take_error(cberr, sizeof(cberr), &cb_fatal)) {
            if (any_copies)
                ffi_free_jit_copies(copies, (int)f->argc);
            /* F2: an uncatchable limit abort inside the callback unwinds out
               of native code like any other E901 raised by a helper (the
               native runner's guard releases owned slots); it is never
               reported as the catchable status 3. */
            if (cb_fatal) error_rethrow_uncatchable();
            snprintf(ffi_jit_cb_err, sizeof(ffi_jit_cb_err), "%s", cberr);
            return 3;
        }
    }
    /* F4: converting a `-> str` result calls bx_str_alloc (counted memory),
       which can raise the memory-limit error (E901).  The guard releases the
       string-argument copies on that path instead of leaking them. */
    ErrorGuard jit_guard;
    error_guard_push(&jit_guard);
    if (setjmp(jit_guard.jmp) != 0) {
        error_guard_pop(&jit_guard);
        if (any_copies)
            ffi_free_jit_copies(copies, (int)f->argc);
        error_rethrow();
    }
    /* Convert before freeing the argument copies: a str return may point
       into one of the C-owned input buffers (e.g. strchr). */
    switch (f->ret_type) {
        case FFI_INT32:
            if (out_bits) *out_bits = (uint64_t)(long long)(int32_t)(uint32_t)rax;
            break;
        case FFI_INT64:
            if (out_bits) *out_bits = rax;
            break;
        case FFI_FLOAT32: {
            float fv = 0.0f;
            uint32_t raw = 0;
            double d;
            memcpy(&raw, &xmm0, sizeof(raw));
            memcpy(&fv, &raw, sizeof(fv));
            d = (double)fv;
            if (out_bits) memcpy(out_bits, &d, sizeof(*out_bits));
            break;
        }
        case FFI_FLOAT64:
            if (out_bits) memcpy(out_bits, &xmm0, sizeof(*out_bits));
            break;
        case FFI_BOOL:
            if (out_bits) *out_bits = (rax & 0xFF) != 0 ? 1u : 0u;
            break;
        case FFI_STR: {
            const char *s = (const char *)(uintptr_t)rax;
            if (s) {
                size_t len = strlen(s);
                char *owned = bx_str_alloc(len);
                memcpy(owned, s, len + 1);
                if (out_str) *out_str = owned;
                else bx_str_release(owned);
            }
            break;
        }
        case FFI_NONE:
        default:
            break;
    }
    if (any_copies)
        ffi_free_jit_copies(copies, (int)f->argc);
    error_guard_pop(&jit_guard);
    return 0;
}

/* F5: message captured by ffi_jit_call for the JIT cold block.  Static
   buffer valid until the next ffi_jit_call, like the other JIT FFI error
   formatters. */
const char *bx_jit_ffi_callback_error(void) { return ffi_jit_cb_err; }

int ffi_native_signature(const void *ffi_ptr, int allow_handles, int *argc,
                         uint8_t *arg_types, uint8_t *ret_type, void **sym) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    if (!f || !argc || !arg_types || !ret_type || !sym) return 0;
    if (f->argc < 0 || f->argc > FFI_MAX_ARGS) return 0;
    /* Gate 3a: pointer/handle/out-parameter calls are VM-only.  Declining
       here keeps every native JIT foreign-call path away from them, so the
       VM (the correctness oracle) is the single marshaler for this gate.
       The handle lift admits plain handle args and a handle return only
       for loop sites (allow_handles), and only when no str crosses the
       boundary (handle+str signatures stay VM-only). */
    if (ffi_type_is_struct(f->ret_type) ||
        ffi_type_is_callback(f->ret_type)) return 0;
    int has_handle = 0;
    if (f->ret_type == FFI_HANDLE) {
        if (!allow_handles) return 0;
        has_handle = 1;
    }
    for (int i = 0; i < f->argc; i++) {
        if (f->arg_flags[i] != 0 ||
            ffi_type_is_struct(f->arg_types[i]) ||
            ffi_type_is_callback(f->arg_types[i])) return 0;
        if (f->arg_types[i] == FFI_HANDLE) {
            if (!allow_handles) return 0;
            has_handle = 1;
        }
    }
    if (has_handle) {
        if (f->ret_type == FFI_STR) return 0;
        for (int i = 0; i < f->argc; i++)
            if (f->arg_types[i] == FFI_STR) return 0;
    }
    *argc = f->argc;
    for (int i = 0; i < f->argc; i++) arg_types[i] = f->arg_types[i];
    *ret_type = f->ret_type;
    *sym = f->sym;
    return 1;
}

const char *ffi_func_name(const void *ffi_ptr) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    return (f && f->name) ? f->name : "?";
}

/* Gate 4: the declared parameter name ffi_invoke uses in its messages.
   ffi_bind names every FFI parameter "argN". */
const char *ffi_func_param_name(const void *ffi_ptr, int idx) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    if (!f || idx < 0 || idx >= f->argc || !f->param_names ||
        !f->param_names[idx]) return "?";
    return f->param_names[idx];
}

int ffi_read_errno(void) {
    /* errno left by the most recent foreign call (cleared to 0 before each
       call, captured right after the C function returns).  Reading this
       snapshot means BloomX bookkeeping between the call and ffi.errno()
       cannot clobber the value the C function set. */
    return g_last_ffi_errno;
}

const char *bx_jit_ffi_int32_range_error(const char *name, int arg_idx,
                                         long long value) {
    static BX_TLS char buf[256];
    snprintf(buf, sizeof(buf),
             "foreign '%s': argument %d ('arg%d') value %lld is out of range for int32",
             name ? name : "?", arg_idx, arg_idx, value);
    return buf;
}

const char *bx_jit_ffi_oom_error(const char *name) {
    static BX_TLS char buf[256];
    snprintf(buf, sizeof(buf),
             "foreign '%s': out of memory copying string argument",
             name ? name : "?");
    return buf;
}

/* Gate 4: exact ffi_invoke message when a native loop passes none (NULL) to
   a declared `str` argument (e.g. a previous `-> str` call returned NULL). */
const char *bx_jit_ffi_str_none_error(const char *name, int arg_idx,
                                      const char *pname) {
    static BX_TLS char buf[256];
    snprintf(buf, sizeof(buf),
             "foreign '%s': argument %d ('%s') expects str, got none",
             name ? name : "?", arg_idx, pname ? pname : "?");
    return buf;
}

/* Gate 3a handle lift (loop sites): exact ffi_invoke semantics for a handle
   argument and a handle return.  The cold blocks call these helpers directly;
   the message pointers target static buffers consumed immediately by the
   emitted error path (BloomX is single-threaded). */
static BX_TLS char g_jit_handle_err[320];

void *bx_jit_ffi_handle_arg(const void *ffi_ptr, int arg_idx,
                            unsigned long long token) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    const char *name = (f && f->name) ? f->name : "?";
    const char *pname = ffi_func_param_name(ffi_ptr, arg_idx - 1);
    BxFfiHandleSlot *hs = token ? ffi_handle_slot(token) : NULL;
    if (!hs) {
        snprintf(g_jit_handle_err, sizeof(g_jit_handle_err),
                 "foreign '%s': argument %d ('%s') handle is no longer valid (destroyed by '%s')",
                 name, arg_idx, pname, ffi_handle_destroyer(token));
        return NULL;
    }
    return hs->ptr;
}

const char *bx_jit_ffi_handle_arg_error(void) {
    return g_jit_handle_err;
}

int bx_jit_ffi_handle_reserve(void) {
    return ffi_handle_reserve(1);
}

unsigned long long bx_jit_ffi_handle_register(void *ptr) {
    return ffi_handle_register(ptr);
}

const char *bx_jit_ffi_handle_oom_error(const char *name) {
    static BX_TLS char buf[256];
    snprintf(buf, sizeof(buf),
             "foreign '%s': cannot track handle (out of memory or the %u-handle limit)",
             name ? name : "?", (unsigned)BX_FFI_MAX_HANDLES);
    return buf;
}

/* Gate 4: errno bookkeeping around the direct scalar JIT call, matching
   ffi_invoke (clear before the C call, snapshot immediately on return). */
void ffi_jit_clear_errno(const void *ffi_ptr) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    int *cell = (f && f->errno_cell) ? f->errno_cell : &errno;
    *cell = 0;
}

void ffi_jit_snapshot_errno(const void *ffi_ptr) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    int *cell = (f && f->errno_cell) ? f->errno_cell : &errno;
    g_last_ffi_errno = *cell;
}

int *ffi_errno_cell(const void *ffi_ptr) {
    const FfiFunc *f = (const FfiFunc *)ffi_ptr;
    if (f && f->errno_cell) return f->errno_cell;
    return &errno;
}

int *ffi_last_errno_cell(void) {
    return &g_last_ffi_errno;
}
