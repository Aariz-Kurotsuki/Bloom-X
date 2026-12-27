/*
 * bloomx/jit/jit_math.h — native code for arithmetic expressions.
 *
 * Compiles an arithmetic expression tree (int and float literals, typed
 * parameters, unary '-', binary + - * / %) straight to x86-64 machine code.
 *
 * Generated function ABI:
 *     int fn(const long long *args, long long *out, const char **err)
 *         returns 0 and writes the result bits to *out (int64, double bits
 *         when the expression is float, or 0/1 when it is a comparison) and
 *         returns 1 with a static error message in *err on failure.
 *
 * `args` holds one 64-bit slot per parameter: the int64 value for an int
 * parameter, the double's bit pattern for a float parameter.  The parameter
 * types are fixed when the expression is compiled (the runner picks a
 * specialization from the runtime argument types).
 */

#ifndef BLOOMX_JIT_MATH_H
#define BLOOMX_JIT_MATH_H

#include "jit.h"
#include "jit_site.h"
#include "../parser.h"

/* Result kind of a compiled expression (values defined in jit_site.h). */
#define JIT_MATH_INT   JIT_TY_INT    /* result bits are a signed 64-bit integer */
#define JIT_MATH_FLOAT JIT_TY_FLOAT  /* result bits are a double */
#define JIT_MATH_BOOL  JIT_TY_BOOL   /* result bits are 0 or 1 (a comparison) */
#define JIT_MATH_NSTR  JIT_TY_NSTR   /* Gate 4: char* (NULL = none) */
#define JIT_MATH_NONE  JIT_TY_NONE   /* Gate 4: none (no payload) */
#define JIT_MATH_ERR   JIT_TY_ERR    /* expression raises a runtime error (cold block) */
#define JIT_MATH_STR   JIT_TY_STR    /* result is a malloc'd C string (str() of a number) */

/* Error slot filled by the native code's cold blocks: both the message and
   the source line of the node that raised it (needed for expressions that
   span more than one line). */
typedef struct JitMathErr {
    const char *msg;
    long long   line;
    long long   col;    /* source column of the failing node (0 = unknown) */
} JitMathErr;

typedef struct JitMath {
    JitBuf  *buf;
    int      result_kind;    /* JIT_MATH_INT / FLOAT / BOOL / STR */
    int      param_count;
    int    (*fn)(const long long *args, long long *out, JitMathErr *err);
    uint16_t *tags;          /* typed tag stream for this specialization */
    int      tag_count;
} JitMath;

/* Compile with no parameters (literal expressions only). */
JitMath *jit_math_compile(const ASTNode *expr);

/* Compile one specialization of a site descriptor (built once by
   jit_site_build).  The site stays owned by the caller; the returned JitMath
   carries the typed tag stream for this parameter-type signature. */
JitMath *jit_math_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count);

/* ── B2: whole-loop native functions ────────────────────────────────────────
   A `cycle while cond: [body]` loop is compiled into one native function:

       int fn(void **slots, JitMathErr *err, long long *status);

   `slots[i]` is a pointer to the env slot (BloomValue *) of variable i in the
   order of `params`.  The function guards every slot's type against the
   specialized signature before touching anything (return 2 = deopt/fallback,
   nothing mutated), copies the payloads into a frame-local value array,
   runs the loop entirely in native code, and writes the array back to the
   env slots on clean exit, on a runtime error (return 1 with *err = the
   VM's message and line) and before reporting a deopt.  Return 3 means the
   loop executed `exit(code)` (item 5): `*status` is the exit code and no
   writeback happens, matching the VM's direct exit().  Assignments to a
   variable whose specialized type differs from the expression's type make
   the loop unsupported for that signature (compile returns NULL). */
typedef struct BxNativeCtx BxNativeCtx;

typedef struct JitLoop {
    JitBuf  *buf;
    /* Item 9c (M2): 4th argument ctx (rcx) is the caller context for native
       calls (depth_left, callees); ignored by loops without native calls.
       rdi/rsi/rdx are unchanged: slots, err, status. */
    int    (*fn)(void **slots, JitMathErr *err, long long *status,
                 BxNativeCtx *ctx);
    uint16_t *tags;          /* typed tag stream for this specialization */
    int      tag_count;
    int      native_calls;   /* item 9c (M2): site has JIT_CALL_NATIVE ops */
    /* Native JIT FFI: retained FfiFunc* for every JIT_CALL_FOREIGN record.
       Keeps the dlopen handle, resolved symbol and declared name alive for
       as long as this compiled loop exists (the env binding may be
       reassigned and dropped while the code is cached). */
    void    *ffi_refs[JIT_MAX_CALL_SITES];
    int      ffi_count;
} JitLoop;

/* ── Item 9c (M1): native function bodies ───────────────────────────────────
   Native ABI of a compiled function-body specialization:

       BxNativeResult fn(BxNativeCtx *ctx, const uint64_t *args,
                         const BxFuncCallTable *callees,
                         const uint64_t *captures);

   rdi = ctx (ONE shared context for the whole native call tree: err,
   exit_code and the in-place depth counter), rsi = args (one 64-bit slot
   per parameter: int/bool payload or double bits), rdx = this body's own
   callee edge table, rcx = capture snapshot (NULL when none; function
   bodies now read the snapshot from ctx->captures instead and the root
   runner still passes it in rcx for ABI compatibility).  rbx holds
   ctx and rdi the frame value array for the whole body; rbp is the frame
   base; rbx/rbp are restored on every exit path.  The return value is the
   two-eightbyte struct { status, bits } in rax:rdx (SysV):
     0 = ok      -> rdx = result bits (int/bool payload, or double bits for
                    a float result)
     1 = error   -> ctx->err holds the VM message and the failing node's
                    line/column
     3 = exit    -> ctx->exit_code (M3; M1 never emits it)
   There is no status 2: an unsupported specialization is refused before any
   native code runs, so there is no mid-body deopt. */
typedef struct BxFuncCallTable BxFuncCallTable;
typedef struct BxNativeResult {
    long long status;
    uint64_t  bits;
} BxNativeResult;
typedef BxNativeResult (*BxNativeFn)(BxNativeCtx *ctx, const uint64_t *args,
                                     const BxFuncCallTable *callees,
                                     const uint64_t *captures);

/* ── Item 9c (M2): native call tables ───────────────────────────────────────
   A specialization with call sites (JIT_CALL_NATIVE records) receives its
   per-activation edge table through ctx->callees; edge k belongs to the
   k-th JitCall record of the specialization's site.  `fn` is the callee's
   native entry and `callees` the callee's own edge table (self-referential
   for direct recursion).  The tables are built in C by the runner's call
   graph before the root call starts; native code only loads them. */
typedef struct BxFuncCallEdge {
    BxNativeFn fn;                      /* callee native entry          */
    const BxFuncCallTable *callees;     /* callee's own edge table      */
} BxFuncCallEdge;

struct BxFuncCallTable {
    int                   count;
    const BxFuncCallEdge *edges;
};

typedef struct BxNativeCtx {
    JitMathErr err;          /* offset 0: status 1 message + line + col  */
    long long  exit_code;    /* offset 24: exit code (status 3, M3)      */
    long long  depth_left;   /* offset 32: native frames still allowed;  */
                             /* in-place: dec before a call, inc after   */
    const BxFuncCallTable *callees; /* offset 40: this function's calls */
    /* Item 9c (M4): read-only capture snapshot for the whole native call
       tree (one 64-bit payload/bits slot per captured variable of every
       node in the runner's call graph; a leaf body has its own captures at
       index 0).  The runner fills and type-guards it before native code
       runs; function bodies receive it in rcx, loops read it here. */
    const uint64_t *captures; /* offset 48 */
    /* D5: owned NSTR slots live in native frames.  Generated function
       bodies register each slot address once at entry (the first call
       returns the frame's mark) and the epilogue copies the mark back into
       cleanup_count on every normal return.  If a budget abort longjmps out
       of native code, skipping the frame's own release sweep, the runner
       walks cleanup[0..cleanup_count) and releases every still-owned
       string.  The runner owns the array; it is zeroed per call. */
    char ***cleanup;          /* offset 56: array of char** slot addresses  */
    long long cleanup_count;  /* offset 64: entries currently registered    */
    long long cleanup_cap;    /* offset 72: allocated entries in cleanup    */
} BxNativeCtx;

typedef struct JitFunc {
    JitBuf  *buf;
    BxNativeFn fn;
    uint16_t *tags;          /* typed tag stream for this specialization */
    int      tag_count;
    int      ret_type;       /* JIT_MATH_INT / FLOAT / BOOL              */
    int      refs;           /* item 9c (M2): cache + call-graph refs    */
    /* Native JIT FFI: retained FfiFunc* for every JIT_CALL_FOREIGN record
       (see JitLoop.ffi_refs). */
    void    *ffi_refs[JIT_MAX_CALL_SITES];
    int      ffi_count;
} JitFunc;

/* Compile one specialization of a JIT_SITE_FUNC site for a parameter type
   signature (params[0..param_count-1], one per function parameter; item 9c
   M4: params[] also carries an entry at each captured variable's own index).
   Returns NULL when the body (or this signature) is outside the subset, the
   frame would exceed BLOOMX_JIT_FUNC_MAX_FRAME, or returns disagree. */
JitFunc *jit_func_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count);
/* Item 9c (M2): same, with the call-return resolver of the caller's call
   graph.  The type pass asks `resolve(rctx, call_index, arg_types, argc)`
   for the return type of every JIT_CALL_NATIVE record (entries of inlined
   calls are ignored).  A site with JIT_CALL_NATIVE records needs this;
   jit_func_compile_site passes NULL and only compiles leaf bodies.
   Item 9c (M4): `cap_base` is this body's slice offset in the capture
   snapshot (ctx->captures); the root node and leaf bodies use 0. */
JitFunc *jit_func_compile_site_calls(const JitSite *site,
                                     const JitMathParam *params,
                                     int param_count,
                                     JitCallResolveFn resolve, void *rctx,
                                     int cap_base);
/* Item 9c (M2): reference counting (the runner's spec cache and every
   call-graph node hold a reference; the code is freed with the last one). */
void jit_func_ref(JitFunc *f);
void jit_func_unref(JitFunc *f);
void jit_func_free(JitFunc *f);

/* Compile a NODE_LOOP_WHILE for one type signature.  Returns NULL when the
   loop (or this signature of it) is outside the supported subset. */
JitLoop *jit_loop_compile(const ASTNode *loop, const JitMathParam *params,
                          int param_count);
/* Same, from a loop site descriptor built once by jit_site_build. */
JitLoop *jit_loop_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count);
/* Item 9c (M2): same, with the call-return resolver of the loop's call
   graph (needed when the site has JIT_CALL_NATIVE records;
   jit_loop_compile_site passes NULL for the 9b inline-only subset). */
JitLoop *jit_loop_compile_site_calls(const JitSite *site,
                                     const JitMathParam *params,
                                     int param_count,
                                     JitCallResolveFn resolve, void *rctx);
void jit_loop_free(JitLoop *l);
/* Compile with typed parameters; identifiers not present in `params` are
   unsupported.  Returns NULL for anything outside the math subset. */
JitMath *jit_math_compile_params(const ASTNode *expr,
                                 const JitMathParam *params, int param_count);

/* Run with argument bits.  Returns 0 on success, 1 on a BloomX runtime error
   (static message in *err). */
int jit_math_run_args(JitMath *m, const long long *argbits,
                      long long *outbits, const char **err);

/* Same, and also reports the source line of the node that failed (0 when
   the compiled code did not record one). */
int jit_math_run_args_line(JitMath *m, const long long *argbits,
                           long long *outbits, const char **err, int *line);
/* Same, and also reports the column of the failing node. */
int jit_math_run_args_line_col(JitMath *m, const long long *argbits,
                               long long *outbits, const char **err,
                               int *line, int *col);

/* Convenience wrappers for parameterless expressions. */
int jit_math_run_i(JitMath *m, long long *iout, const char **err);
int jit_math_run_f(JitMath *m, double *fout, const char **err);

int  jit_math_is_float(const JitMath *m);
int  jit_math_is_bool(const JitMath *m);
int  jit_math_is_str(const JitMath *m);
int  jit_math_result_kind(const JitMath *m);
void jit_math_free(JitMath *m);

#endif /* BLOOMX_JIT_MATH_H */
