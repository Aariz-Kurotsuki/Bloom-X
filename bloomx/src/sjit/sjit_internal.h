/* sjit/sjit_internal.h — shared between sjit.c and sjit_compile.c. */
#ifndef BLOOMX_SJIT_INTERNAL_H
#define BLOOMX_SJIT_INTERNAL_H

#include "../parser.h"
#include "../value.h"
#include "../env.h"
#include "../jit/jit.h"
#include "sjit.h"

#define SJIT_MAX_PARAMS  8
#define SJIT_MAX_SPECS   8
#define SJIT_MAX_BAD     8
#define SJIT_MAX_REQS    8
#define SJIT_MAX_ALIASES 8
#define SJIT_MAX_CAPENVS 8
#define SJIT_MAX_CAPS    16
#define SJIT_MAX_KEYS    32   /* per-map definite-key tracking cap (Stage 4/6b) */
#define ELEM_UNSET       0xFF /* list/map element type not yet known */

/* Stage 5c: where a captured variable's environment comes from.
   SELF  = the called function's lookup env (legacy arg)
   PARAM = closure_env of function-valued parameter `index` (guard_ok
           already compared it pointer-wise)
   REQ   = closure_env of the function bound to requirement `index`
           (reqs_ok compares it pointer-wise) */
enum { SJIT_CAPENV_SELF = 0, SJIT_CAPENV_PARAM = 1, SJIT_CAPENV_REQ = 2 };

typedef struct SjitCapEnv {
    uint8_t kind;      /* SJIT_CAPENV_* */
    uint8_t index;     /* parameter or requirement index */
} SjitCapEnv;

typedef struct SjitCap {
    uint8_t     env;      /* index into capenvs[] */
    uint8_t     type;     /* expected ValueType of the binding on entry */
    uint8_t     written;  /* compiled body may assign/mutate it -> export */
    const char *name;     /* interned binding name */
    /* Stage 6b loop container guards.  elem is ELEM_UNSET when no element /
       value type guard is needed (function sites and untyped loop captures);
       map_guard_keys means every one of the map_nkeys keys in map_keys[] must
       be present in the captured map on entry (Polish 4: a required subset,
       since a loop body may add keys).  guards_container marks a loop capture
       whose elem came from the live container at compile time. */
    uint8_t     guards_container;
    uint8_t     elem;
    uint8_t     map_guard_keys;
    uint8_t     map_nkeys;
    const char *map_keys[SJIT_MAX_KEYS];
} SjitCap;

/* Stage 5a: an inlined direct call's entry requirement.  The compiled
   caller is only run natively when every recorded name still resolves in
   the call's lookup env to the same function value (body/chunk identities
   and exact arity).  Pointers are identity keys only and are never
   dereferenced after compilation; name is interned (immortal). */
typedef struct SjitReq {
    const char *name;
    const void *body;
    const void *chunk;
    const void *fenv;   /* Stage 5c: expected closure_env (identity key) */
    int         pcount;
} SjitReq;

/* U1b: one owned cell of a native frame that the run_spec abort handler
   settles when a helper longjmp discards the frame (the native epilogue
   never runs).  kind tells how to read the cell; cap >= 0 marks a capture
   cell (exported to its env slot when written, released otherwise) while
   cap < 0 marks an owned local/temporary that is simply released.
   Owned string locals/temps and every capture cell are forced to frame
   slots by alloc_registers so their address is stable and readable from
   the handler (callee-saved registers are restored by longjmp). */
enum { SJIT_SLOT_STR = 1, SJIT_SLOT_BOX = 2, SJIT_SLOT_SCALAR = 3 };
#define SJIT_MAX_ABORT_SLOTS 96   /* owned frame cells per spec; larger bodies decline */
typedef union SjitSnap {
    BloomValue box;               /* SJIT_SLOT_BOX */
    char *str;                    /* SJIT_SLOT_STR */
    unsigned long long bits;      /* SJIT_SLOT_SCALAR */
} SjitSnap;
typedef struct SjitSlot {
    int32_t off;      /* rbp-relative offset of the slot / 72-byte box */
    int16_t cap;      /* capture index, or -1 for a non-capture owned cell */
    uint8_t kind;     /* SJIT_SLOT_* */
    uint8_t type;     /* ValueType of a scalar capture */
} SjitSlot;

typedef struct SjitSpec {
    uint64_t sig;                 /* 4 bits per parameter: ValueType */
    uint8_t  atypes[SJIT_MAX_PARAMS];
    int      pcount;
    void    *code;                /* int (*)(SjitExec *) */
    JitBuf  *buf;                 /* W^X code pages, owned */
    BloomValue *templates;        /* compile-time map-literal templates, owned */
    int template_count;
    SjitReq  reqs[SJIT_MAX_REQS]; /* inline-call entry requirements */
    int      req_count;
    /* Stage 5b: expected identity of every function-valued parameter
       (fpcount[i] < 0 = parameter i is not VAL_FUNC).  Compared against the
       live argument value on every entry; a different function value is a
       cache miss (compile another spec) not a deopt.  Pointers are identity
       keys only and are never dereferenced after compilation. */
    const void *fbody[SJIT_MAX_PARAMS];
    const void *fchunk[SJIT_MAX_PARAMS];
    const void *fenv[SJIT_MAX_PARAMS];
    int         fpcount[SJIT_MAX_PARAMS];
    /* Stage 5c: captured variables resolved through closure environments.
       capenvs[] names where each env pointer comes from; caps[] lists each
       captured binding (name, expected type, whether the compiled body
       writes it).  Validated and snapshotted on every native entry. */
    SjitCapEnv  capenvs[SJIT_MAX_CAPENVS];
    int         capenv_count;
    SjitCap     caps[SJIT_MAX_CAPS];
    int         cap_count;
    SjitSlot   *slots;            /* U1b: owned frame cells for abort cleanup */
    int         slot_count;
    uint64_t stamp;               /* LRU clock */
} SjitSpec;

struct SjitSite {
    int      kind;
    ASTNode *ast;                 /* borrowed from the chunk's func_ast */
    int      pcount;
    int      line, col;
    SjitSpec specs[SJIT_MAX_SPECS];
    int      spec_count;
    uint64_t lru;
    uint64_t bad_sigs[SJIT_MAX_BAD];
    int      bad_count;
    int      uses_lists;          /* body contains Stage 3 list constructs */
    int      uses_maps;           /* body contains Stage 4 map constructs */
    int      owned;               /* Stage 6a: compile-time SJIT-owned (JIT shape cannot take it) */
    int      owns_ast;            /* Stage 6b: loop site owns a cloned AST */
};

/* sjit_compile.c */
uint64_t sjit_sig_of(const uint8_t *atypes, int pcount);
int  sjit_compile_spec(struct SjitSite *site, const uint8_t *atypes, int pcount,
                       const BloomValue *obs_args, Env *lookup_env,
                       SjitSpec *out);
int  sjit_compile_loop_spec(struct SjitSite *site, Env *lookup_env,
                            SjitSpec *out);
int  sjit_compile_block_spec(struct SjitSite *site, Env *lookup_env,
                             SjitSpec *out);
uint64_t sjit_value_type_bits(ValueType t);

#endif /* BLOOMX_SJIT_INTERNAL_H */
