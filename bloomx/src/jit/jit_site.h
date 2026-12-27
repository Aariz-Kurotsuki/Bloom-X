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
#include "../env.h"

/* Maximum number of distinct variables (parameters + locals) in one JIT site. */
#define JIT_MAX_PARAMS 128
/* Maximum parameter count for the packed 2-bit-per-parameter signature keys
   (function runner and call graph).  Four kinds share 2 bits, so 32 fit in a
   uint64_t; sites themselves may hold more variables (loop locals, etc.). */
#define JIT_SIG_PARAMS 32
/* A1: the VM's try block nesting limit (op_OP_TRY raises "too many nested
   try blocks" beyond it); the builder declines deeper nesting to the VM. */
#define JIT_TRY_MAX 16

typedef struct {
    const char *name;
    int         is_float;    /* 0 = int64 parameter, 1 = double parameter */
    /* Item 9c (M1): function-site bool parameter (0/1 payload).  Loop and
       expression sites leave this 0. */
    int         is_bool;
    /* JIT loop-body batch, item 3 (list indexing): 0 = scalar variable,
       1 = list whose elements are all ints, 2 = list whose elements are
       all floats.  List parameters are read-only in the native loop:
       indexing reads items[]/len straight from the env slot's BloomValue
       and the loop never writes list slots back.  Item 9c (M4): function
       bodies take list parameters too; the argument is a borrowed
       BloomValue* (guarded VAL_LIST, never mutated), its frame slot holds
       that pointer, and the callee only reads items[]/len from it. */
    int         list_elem;
    /* Gate 4: a read-only outer `str` parameter (loop sites only).  The
       frame slot holds the borrowed char* (payload offset 8); entry guards
       VAL_STR, writeback skips it and the exit sweep never releases it. */
    int         is_str;
    /* Gate 3a handle lift: a read-only outer `handle` parameter (loop sites
       only).  The frame slot holds the opaque handle token (payload offset
       8); entry guards VAL_HANDLE, writeback skips it and the token is only
       consumed as a FFI_HANDLE foreign-call argument. */
    int         is_handle;
} JitMathParam;

/* Result type codes.  jit_math.h aliases JIT_MATH_* to these. */
#define JIT_TY_INT   0
#define JIT_TY_FLOAT 1
#define JIT_TY_BOOL  2
#define JIT_TY_ERR   3
#define JIT_TY_STR   4
/* Item 9c (M4): argument type-vector codes for list parameters (uniform
   int or float element type).  They appear only in the resolver's
   arg_types[] and in call-graph node keys, never as a typed-tag type
   (jit_tag_type() returns -1 for the JTV_LIST_* variants). */
#define JIT_TY_LISTI 5
#define JIT_TY_LISTF 6
/* Gate 4: native string/none values (loop sites).  NSTR is a char* pointer
   where NULL also stands for a runtime none (a foreign `-> str` function
   that returned NULL); NONE is a value with no payload. */
#define JIT_TY_NSTR  7
#define JIT_TY_NONE  8
/* Gate 3a handle lift: a VAL_HANDLE token (0 encodes none) used only as a
   loop-site foreign `handle` argument. */
#define JIT_TY_HANDLE 9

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
    JOP_BUILTIN,    /* item 9a: numeric builtin call in a loop body
                       (subop = JBI_*; a = arg0, b = arg1 for pow) */
    JOP_CALL,       /* item 9b: call to a pure user function in a loop body
                       (a = call record index; arguments in the record's kid
                       range, the inlined body is appended to the op stream
                       at the loop's first native entry) */
    JOP_LOGIC,      /* Polish 2: short-circuit `and`/`or` between two
                       same-typed operands (subop = JLOG_*; result is the
                       deciding operand, evaluated left to right) */
    /* statement families (loop sites only) */
    JOP_ASSIGN,
    JOP_BLOCK,
    JOP_IF,
    JOP_WHILE,
    JOP_TIMES,      /* JIT loop-body item 8a: `cycle N` root (a = counter local,
                       kids[b] = count expr, kids[b+1] = body) */
    JOP_EACH,       /* JIT loop-body item 8b: `cycle each` over a list param
                       (a = list var; kids[b..b+3] = body, hidden index
                       counter local, visible index local or 0xFFFF,
                       element local; op variant = element type) */
    JOP_EXPR,
    JOP_BREAK,
    JOP_CONTINUE,
    JOP_LETX,       /* JIT loop-body item 4: loop-body `letx` (native local) */
    JOP_EXIT,       /* JIT loop-body item 5: exit in the native loop (b = code expr) */
    JOP_RET,        /* item 9b: `<~ expr` inside an inlined function body
                       (a = return expression op; jumps to the call's end) */
    JOP_TRY,        /* A1: try/catch statement inside a loop / function body
                       (kids[a] = try block, kids[a+1] = catch block,
                       b = catch-variable local; errors raised in the try
                       block jump to the catch block's landing pad) */
    JOP_LISTPUSH,   /* Phase 3: loop-body `list.push(list_var, value)`
                       statement (a = list var, b = value expr).  The list is
                       an outer variable classified list_elem 3 (empty at
                       entry, push-only): no read/index/len/value use is
                       compiled for it, so only this op touches the list. */
    JOP_FAMILY_COUNT
};

/* sub-operations (untyped variant byte) */
enum { JLIT_INT = 1, JLIT_FLOAT, JLIT_BOOL, JLIT_STR, JLIT_NONE };
enum { JUN_NEG = 1, JUN_NOT };
/* Polish 2: short-circuit logical operators. */
enum { JLOG_AND = 1, JLOG_OR };
enum { JAR_ADD = 1, JAR_SUB, JAR_MUL, JAR_DIV, JAR_MOD };
/* JCM_CASE (item 6) is the switch `case` equality (the VM's OP_CASE_EQ):
   numeric compares use the same exact int/float rules as ==, bool == bool
   works, and values of different types are "not equal" — a bool vs numeric
   compare declines the loop instead of raising =='s type error. */
enum { JCM_EQ = 1, JCM_NE, JCM_LT, JCM_GT, JCM_LE, JCM_GE, JCM_CASE };
enum { JCV_INT = 1, JCV_FLOAT, JCV_STR, JCV_BOOL };
/* Item 9a: numeric builtin sub-operations.  A7 adds num.log/exp/sigmoid/
   tanh/relu and len() of a list variable or list parameter. */
enum { JBI_ABS = 1, JBI_FLOOR, JBI_CEIL, JBI_SQRT, JBI_POW, JBI_ROUND,
       JBI_LOG, JBI_EXP, JBI_SIGMOID, JBI_TANH, JBI_RELU, JBI_LEN,
       JBI_ERRNO, /* Gate 4: ffi.errno() zero-argument builtin (loop sites) */
       JBI_LIST_AT, /* list.at(list_var, int_idx): loop/block sites only */
       JBI_STR_FROM, /* P3 S4: str.from(int|float|bool) -> owned NSTR */
       JBI_STR_BYTES /* P4: str.bytes(str) -> int byte length */ };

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
    JTV_CMP_BB,   /* bool == bool / bool != bool */
    /* Item 9c (M4): a list parameter used as a value — only as a native
       call argument (the callee receives the list read-only).  The
       variants carry the element type; jit_tag_type() is -1 for them. */
    JTV_LIST_I,
    JTV_LIST_F,
    /* Gate 4: string-or-none pointer (char*, NULL = none), value none, and
       == / != between NSTR/NONE operands (result bool). */
    JTV_NSTR,
    JTV_NONE,
    JTV_CMP_NN,
    JTV_CMP_NONE_CONST, /* int/float ==/!= none: constant (NE true, EQ false) */
    JTV_HANDLE     /* Gate 3a handle lift: opaque handle token (0 = none) */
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
    uint32_t name_hash; /* FNV-1a 32-bit of the variable name */
    const char *iname;  /* interned name (pointer-equal to env keys) */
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
/* Item 9c (M4): a free name in a function body (a module-level or captured
   scalar).  It has no env slot in the native frame: the runner resolves the
   name in the function's lookup env at every call, guards its type (int,
   float or bool; anything else declines to the VM) and passes the value as
   a hidden argument slot; the body only reads it (an assignment declines).
   The value is re-read on every call, so a changed global is seen. */
#define JIT_VAR_CAPTURED 0x02
/* A1: a `letx` local declared inside a try or catch block.  Its binding
   would leak into the enclosing scope at compile time (the VM's try/catch
   does not push a scope), but at run time it only exists when its
   initializer actually ran - after a caught error it stays undefined and a
   later read raises "undefined variable".  A native local cannot express
   that, so any reference to a poisoned local from outside the block that
   declared it declines the whole site to the VM. */
#define JIT_VAR_POISONED 0x04

#define JIT_SITE_EXPR 0
#define JIT_SITE_LOOP 1
#define JIT_SITE_FUNC 2   /* item 9c: closed function body (M1 leaf, M2 calls, M3 loops) */
/* A2 (B3): a top-level `if`/`elif`/`else` block.  The site is one JOP_IF
   statement (with branch blocks and `letx` branch locals); the runner uses
   the same frame layout as a loop site (variable index == frame slot) and
   writes every variable back before returning.  Loops, calls, try/catch and
   exit still decline to the VM. */
#define JIT_SITE_BLOCK 3

/* Item 9c (M2): call records that are emitted as native calls. */
#define JIT_CALL_UNRESOLVED 0
#define JIT_CALL_INLINED    1
#define JIT_CALL_DECLINED   2
#define JIT_CALL_NATIVE     3
#define JIT_CALL_FOREIGN    4   /* direct C call through the SysV ABI       */

/* Item 9b: maximum arguments of an inlined user function call. */
#define JIT_MAX_CALL_ARGS 8

/* A6: maximum number of appended ops of a leaf callee inlined into a
   function-body site.  Bigger callees stay native calls (the call graph
   compiles them once); small ones are expanded to avoid the call. */
#define JIT_FUNC_INLINE_MAX_OPS 32

/* Item 9c (M2): maximum user-function call records in one site that are
   emitted as native calls (callee table slots).  A site with more calls
   than this declines to the VM. */
#define JIT_MAX_CALL_SITES 32

/* Item 9b: one call to a pure user function in a loop site.  The call is
   recorded at compile time with only its name (in the site's names pool)
   and its argument roots (in the site's kid array).  Because functions can
   come from modules imported at run time (e.g. `min`/`max` from
   stdlib/math.bx), the callee body is not known until the loop's first
   native entry: `jit_site_inline_calls()` then looks the function up in the
   live env, checks that its body is closed and translatable, and appends
   the body's ops to the site with fresh native locals for the parameters.
   `param_vars` / `exp_start..exp_end` / `body_root` are filled at that
   point; `fn_body`/`fn_chunk` identify the resolved function value so every
   later entry can re-verify the same function is still bound. */
typedef struct {
    uint16_t name_off;      /* callee name offset in JitSite.names          */
    uint16_t args_off;      /* kid offset: one argument root op per arg     */
    uint16_t exp_start;     /* first appended inline-body op                */
    uint16_t exp_end;       /* one past the last appended inline-body op    */
    uint16_t body_root;     /* op index of the inline body's JOP_BLOCK      */
    uint8_t  argc;          /* number of arguments (all params are supplied) */
    /* 0 = unresolved, 1 = expanded (9b, inlined into the loop ops),
       2 = declined, 3 = native call (item 9c M2: the op calls the callee's
       compiled native entry through the site's callee table; the callee's
       specialization, its return type and its own callees are resolved by
       the runner's call graph, the body is not appended to this site). */
    uint8_t  state;
    uint16_t param_vars[JIT_MAX_CALL_ARGS]; /* native locals for the params */
    const void *fn_body;    /* resolved VAL_FUNC.body (identity re-check)   */
    const void *fn_chunk;   /* resolved VAL_FUNC.chunk (identity re-check)  */
    /* JIT_CALL_FOREIGN: a native-capable foreign function called directly
       through the SysV ABI (copy-in / copy-out scalars only; no `str`).
       ffi_ptr is the FfiFunc* identity used to re-verify the env binding on
       every entry.  The site retains the FfiFunc while a record points at
       it (released in jit_site_free) and compiled code (JitLoop / JitFunc)
       retains it independently, so the symbol, name and dlopen handle stay
       alive for as long as either the site or native code exists.
       fn_body/fn_chunk are NULL for foreign calls (foreign functions have
       no chunk). */
    void   *ffi_ptr;
    void   *ffi_sym;
    const char *ffi_name;   /* declared name (owned by the retained FfiFunc) */
    uint8_t ffi_argc;
    uint8_t ffi_ret_type;
    uint8_t ffi_arg_types[JIT_MAX_CALL_ARGS];
} JitCall;

typedef struct JitSite {
    JitOp    *ops;
    int       op_count, op_cap;
    uint16_t *kids;        /* child roots for BLOCK / IF */
    int       kid_count, kid_cap;
    uint64_t *consts;      /* literal bits (int64 / double bit pattern) */
    int       const_count, const_cap;
    /* Gate 4: interned string literals referenced by JLIT_STR (immortal,
       so releasing a slot that holds one is a safe no-op). */
    char    **strs;
    int       str_count, str_cap;
    JitVar   *vars;
    int       var_count, var_cap;
    char     *names;       /* packed NUL-terminated variable names */
    int       names_len, names_cap;
    JitCall  *calls;       /* item 9b: user-function calls in this site    */
    int       call_count, call_cap;
    uint16_t  root;
    uint8_t   kind;        /* JIT_SITE_EXPR / LOOP / FUNC / BLOCK */
    /* Item 9b: number of ops built from the AST.  Inline bodies are appended
       after this point at run time; the type pass walks the base ops in
       order and types each call's expansion range from its JOP_CALL op. */
    int       base_op_count;
} JitSite;

/* Optional compiler hook: returns 1 and fills the slot hint when `name` has
   a compiler-known (depth, ordinal), 0 when it does not. */
typedef int (*JitResolveFn)(void *ctx, const char *name,
                            uint8_t *depth, uint8_t *ordinal);

/* Build a site from an expression (`kind` = JIT_SITE_EXPR), a loop
   (`kind` = JIT_SITE_LOOP) or a top-level NODE_IF (`kind` =
   JIT_SITE_BLOCK).  Returns NULL when the tree is outside the native subset
   (or allocation fails).  The site owns no AST pointers, so the caller may
   free the AST afterwards. */
JitSite *jit_site_build(const ASTNode *node, int kind,
                        JitResolveFn resolve, void *ctx);

/* Item 9c: build a function site from a NODE_FUNC AST (the chunk's cloned
   definition).  Parameters are the first variables (frame slots, not env
   slots); body `letx` declarations are JIT_VAR_LOCAL.  Item 9c (M4): a
   free value name (a module-level or captured scalar read) becomes a
   JIT_VAR_CAPTURED variable — hidden guarded slots appended after the
   parameters and resolved at every call (assigning one declines); a `letx`
   local of the same name shadows it.  A nested definition returns NULL:
   the function simply stays on the VM.
   Item 9c (M3): loops (`cycle while` / `cycle N` / `cycle each`), `switch`,
   `break`, `continue` and `exit(code)` are built into the body.  Item 9c
   (M2): calls to user functions are recorded as
   JitCall records (JIT_CALL_NATIVE, resolved by name in the env at run
   time; a call whose name is a body local declines); up to
   JIT_MAX_CALL_SITES records per site.
   Item 9c (M4): list indexing (`list[i]`) and `cycle each` are accepted
   for a list parameter (the type pass requires params[i].list_elem; a
   list-typed parameter used as a call argument becomes JTV_LIST_I/F). */
JitSite *jit_site_build_func(const ASTNode *fn, JitResolveFn resolve,
                             void *ctx);
void     jit_site_free(JitSite *s);

/* Item 9b: expand every JOP_CALL in a loop site against the live env (looks
   each callee up by name, requires a VAL_FUNC with an attached AST whose
   body is closed and translatable to the native subset, and appends the
   body ops with fresh param locals).  Returns 1 when every call expanded;
   0 when any call cannot be inlined (the site is unusable for native code
   and the loop stays in the VM).  Idempotent per call record (state). */
int      jit_site_inline_calls(JitSite *s, Env *env);

/* Item 9c (M2): first-entry preparation for a loop site with calls.  Each
   unresolved call is inlined when its body is translatable (JIT_CALL_INLINED,
   exactly jit_site_inline_calls); otherwise, when the name resolves to a
   VAL_FUNC with a bytecode chunk and exact arity, the record becomes
   JIT_CALL_NATIVE (a native call through the loop's callee table, typed and
   compiled by the runner's call graph).  Returns 0 when some call can be
   neither inlined nor called natively (wrong arity, non-function, missing
   chunk, ...): the loop then stays on the VM and the VM produces the exact
   result or error. */
int      jit_site_prepare_calls(JitSite *s, Env *env);

/* A6: leaf-callee inlining for a function-body site.  Every call record of a
   function site starts as JIT_CALL_NATIVE; this first-build pass resolves
   each name in the live env and, when the callee is a translatable leaf
   body (same rules as jit_site_inline_calls: closed body, exact arity, ends
   with `<~ expr`, no nested calls/loops/lists/break/continue/exit) whose
   expanded ops stay within JIT_FUNC_INLINE_MAX_OPS, switches the record to
   JIT_CALL_INLINED and appends the body ops.  Every other record stays
   JIT_CALL_NATIVE (compiled through the call graph as before).  The caller
   keeps the original site as a fallback: if the inline expansion makes the
   body untypable for this argument signature, the node is rebuilt from a
   fresh site with all calls native.  Returns 1 when the pass ran. */
int      jit_site_prepare_func_calls(JitSite *s, Env *env);

/* Native JIT FFI: convert function-body call records that are still
   JIT_CALL_NATIVE into JIT_CALL_FOREIGN when the env binding is a foreign
   function with a native-capable signature and exact arity.  A foreign
   function with a `str` argument/return or a wrong arity is left
   JIT_CALL_NATIVE, so the call-graph resolver declines the body and the VM
   produces the exact result or error.  Never fails the site (returns 1 when
   the pass ran).  Loop sites do this inside jit_site_prepare_calls. */
int      jit_site_prepare_foreign_calls(JitSite *s, Env *env);

/* Item 9b: on every native loop entry, check that each call name still
   resolves to exactly the function value (same body AST and chunk) that was
   expanded; a reassigned/shadowed callee makes the loop fall back to the VM
   so the runtime call semantics are never bypassed. */
int      jit_site_calls_valid(const JitSite *s, Env *env);

const char *jit_site_var_name(const JitSite *s, int i);
int         jit_site_var_is_local(const JitSite *s, int i);
int         jit_site_var_is_captured(const JitSite *s, int i);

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

/* ── Item 9c (M2): native call typing ───────────────────────────────────────
   A call record in the JIT_CALL_NATIVE state keeps its callee out of the op
   stream: the callee is a separate specialization with its own type vector.
   The type pass therefore asks a resolver for the call's return type once
   the argument types are known (the arguments' tags are already typed, the
   ops are in postfix order).  `resolve(rctx, call_index, arg_types, argc)`
   returns JIT_TY_INT / FLOAT / BOOL, or -1 when the call cannot be native
   (the whole specialization then declines).  The resolver is a cheap
   pass/fail lookup — it is provided by the runner's call-graph builder. */
typedef int (*JitCallResolveFn)(void *rctx, int call_index,
                                const uint8_t *arg_types, int argc);

int jit_site_typecheck_ex(const JitSite *s, const JitMathParam *params,
                          int param_count, uint16_t *tags,
                          JitCallResolveFn resolve, void *rctx);

/* Name → parameter index (matches the historical lookup used by every
   compiler entry point: parameters are matched by name, not position). */
int jit_site_param_index(const JitMathParam *params, int param_count,
                         const char *name);

#endif /* BLOOMX_JIT_SITE_H */
