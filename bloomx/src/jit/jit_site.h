/*
 * bloomx/jit/jit_site.h — compact compiled descriptor for a JIT site.
 *
 * One shared op table and one compact descriptor replace the hand-synced
 * AST whitelists and the per-site AST clone:
 *
 *   - `JitSite` is built once at compile time from an expression tree or a
 *     whole `cycle while` loop.  It stores a postfix array of 2-byte tags
 *     [family][subop] (the operation family and which operator it is),
 *     operands (child/kid/var indices), source line+column per operation,
 *     literal constants as raw 64-bit bits, and the variables with the
 *     compiler's (depth, ordinal) slot hint plus their packed names.
 *   - For every specialization compiled from the site, a typed tag stream
 *     is produced: the same [family][variant] 2-byte layout with the variant
 *     byte replaced by the compiled type code (I64, F64, BOOL, ERR, STR, or a
 *     comparison operand pair).  Shape checking is entirely in the builder;
 *     type checking is entirely in jit_site_typecheck(); codegen only reads
 *     the typed stream.
 *
 * Anything outside the supported subset fails to build (returns NULL), which
 * means "run the ordinary bytecode" — never an error.
 */

#ifndef BLOOMX_JIT_SITE_H
#define BLOOMX_JIT_SITE_H

#include "jit.h"
#include "../parser.h"

/* Maximum number of distinct variables (parameters) in one JIT site. */
#define JIT_MAX_PARAMS 32

typedef struct {
    const char *name;
    int         is_float;    /* 0 = int64 parameter, 1 = double parameter */
    /* JIT loop-body batch, item 3 (list indexing): 0 = scalar variable,
       1 = list whose elements are all ints, 2 = list whose elements are
       all floats.  List parameters are read-only in the native loop:
       indexing reads items[]/len straight from the env slot's BloomValue
       and the loop never writes list slots back. */
    int         list_elem;
} JitMathParam;

/* Result type codes.  jit_math.h aliases JIT_MATH_* to these. */
#define JIT_TY_INT   0
#define JIT_TY_FLOAT 1
#define JIT_TY_BOOL  2
#define JIT_TY_ERR   3
#define JIT_TY_STR   4

/* ── Tag encoding ───────────────────────────────────────────────────────────
   byte 0: operation family.  byte 1: untyped = sub-operation (operator /
   literal kind / conversion), typed = compiled type variant. */

enum {
    JOP_NONE = 0,
    JOP_LIT,
    JOP_VAR,
    JOP_UNARY,
    JOP_ARITH,
    JOP_CMP,
    JOP_CONV,
    JOP_INDEX,      /* JIT loop-body item 3: list_var[idx] (read-only) */
    /* statement families (loop sites only) */
    JOP_ASSIGN,
    JOP_BLOCK,
    JOP_IF,
    JOP_WHILE,
    JOP_EXPR,
    JOP_BREAK,
    JOP_CONTINUE,
    JOP_LETX,       /* JIT loop-body item 4: loop-body `letx` (native local) */
    JOP_EXIT,       /* JIT loop-body item 5: exit in the native loop (b = code expr) */
    JOP_FAMILY_COUNT
};

/* sub-operations (untyped variant byte) */
enum { JLIT_INT = 1, JLIT_FLOAT, JLIT_BOOL };
enum { JUN_NEG = 1, JUN_NOT };
enum { JAR_ADD = 1, JAR_SUB, JAR_MUL, JAR_DIV, JAR_MOD };
enum { JCM_EQ = 1, JCM_NE, JCM_LT, JCM_GT, JCM_LE, JCM_GE };
enum { JCV_INT = 1, JCV_FLOAT, JCV_STR };

/* compiled type variants (typed variant byte) */
enum {
    JTV_I64 = 1,
    JTV_F64,
    JTV_BOOL,
    JTV_ERR,
    JTV_STR,
    JTV_CMP_II,   /* comparison: int vs int   (result bool) */
    JTV_CMP_FF,   /* comparison: float vs float (result bool) */
    JTV_CMP_IF,   /* comparison: int vs float (result bool) */
    JTV_CMP_FI,   /* comparison: float vs int (result bool) */
    JTV_CMP_BB    /* bool == bool / bool != bool */
};

typedef struct {
    uint8_t  family;
    uint8_t  subop;
    uint16_t a;        /* first operand (child / kid offset / var / const) */
    uint16_t b;        /* second operand (child / kid count / rhs / ...) */
    uint16_t line;
    uint16_t col;
} JitOp;

typedef struct {
    uint16_t name_off; /* offset into JitSite.names */
    uint8_t  depth;    /* compiler slot hint; JIT_VAR_NO_HINT = unknown */
    uint8_t  ordinal;
    /* JIT loop-body batch, item 4: JIT_VAR_LOCAL = a variable declared by
       `letx` inside the loop body.  It has no env slot: the runner does not
       resolve it, the entry guard does not read it and writeback skips it;
       its value lives only in the native frame.  Locals are appended after
       (and may share a name with) the parameter variables. */
    uint8_t  flags;
} JitVar;

#define JIT_VAR_NO_HINT 0xFF
#define JIT_VAR_LOCAL   0x01

#define JIT_SITE_EXPR 0
#define JIT_SITE_LOOP 1

typedef struct JitSite {
    JitOp    *ops;
    int       op_count, op_cap;
    uint16_t *kids;        /* child roots for BLOCK / IF */
    int       kid_count, kid_cap;
    uint64_t *consts;      /* literal bits (int64 / double bit pattern) */
    int       const_count, const_cap;
    JitVar   *vars;
    int       var_count, var_cap;
    char     *names;       /* packed NUL-terminated variable names */
    int       names_len, names_cap;
    uint16_t  root;
    uint8_t   kind;        /* JIT_SITE_EXPR / JIT_SITE_LOOP */
} JitSite;

/* Optional compiler hook: returns 1 and fills the slot hint when `name` has
   a compiler-known (depth, ordinal), 0 when it does not. */
typedef int (*JitResolveFn)(void *ctx, const char *name,
                            uint8_t *depth, uint8_t *ordinal);

/* Build a site from an expression (`kind` = JIT_SITE_EXPR) or a
   NODE_LOOP_WHILE (`kind` = JIT_SITE_LOOP).  Returns NULL when the tree is
   outside the native subset (or allocation fails).  The site owns no AST
   pointers, so the caller may free the AST afterwards. */
JitSite *jit_site_build(const ASTNode *node, int kind,
                        JitResolveFn resolve, void *ctx);
void     jit_site_free(JitSite *s);

const char *jit_site_var_name(const JitSite *s, int i);
int         jit_site_var_is_local(const JitSite *s, int i);

static inline uint16_t jit_tag(uint8_t family, uint8_t variant) {
    return (uint16_t)(((uint16_t)family << 8) | variant);
}
static inline uint8_t jit_tag_family(uint16_t tag)  { return (uint8_t)(tag >> 8); }
static inline uint8_t jit_tag_variant(uint16_t tag) { return (uint8_t)(tag & 0xFF); }

/* Resolved type (JIT_TY_*) of a typed tag; -1 when the tag carries no value
   type (structural/control ops or an untyped tag). */
int jit_tag_type(uint16_t tag);

/* Compile-time type pass: fills `tags` (site->op_count entries) from the
   untyped descriptor and a parameter type signature.  Returns 1 when the
   site is supported for that signature, 0 otherwise (the caller caches the
   fallback; nothing is ever mutated). */
int jit_site_typecheck(const JitSite *s, const JitMathParam *params,
                       int param_count, uint16_t *tags);

/* Name → parameter index (matches the historical lookup used by every
   compiler entry point: parameters are matched by name, not position). */
int jit_site_param_index(const JitMathParam *params, int param_count,
                         const char *name);

#endif /* BLOOMX_JIT_SITE_H */
