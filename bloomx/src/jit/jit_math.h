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
typedef struct JitLoop {
    JitBuf  *buf;
    int    (*fn)(void **slots, JitMathErr *err, long long *status);
    uint16_t *tags;          /* typed tag stream for this specialization */
    int      tag_count;
} JitLoop;

/* Compile a NODE_LOOP_WHILE for one type signature.  Returns NULL when the
   loop (or this signature of it) is outside the supported subset. */
JitLoop *jit_loop_compile(const ASTNode *loop, const JitMathParam *params,
                          int param_count);
/* Same, from a loop site descriptor built once by jit_site_build. */
JitLoop *jit_loop_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count);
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
