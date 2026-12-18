/*
 * bloomx/jit/jit_math.c — native code generation from typed site tags.
 *
 * Supported subset (anything else makes jit_site_build() return NULL so the
 * caller can fall back to the bytecode VM):
 *
 *     <expr>  := int_lit | float_lit | identifier
 *              | '-' <expr>
 *              | <expr> '+' <expr> | <expr> '-' <expr>
 *              | <expr> '*' <expr> | <expr> '/' <expr> | <expr> '%' <expr>
 *              | <expr> (== | != | <| | |> | <= | >=) <expr>
 *              | true | false
 *              | not <expr>
 *              | int(<expr>) | float(<expr>) | str(<expr>)
 *
 * The shape check and the per-signature type pass live in jit_site.c (one
 * shared op table).  Codegen here only reads the typed tag stream produced
 * for the specialization (JitSite + uint16_t tags[]): every operation's
 * result/operand types are already resolved, so no AST or type derivation
 * happens during code generation.
 *
 * A5: `%` on anything but two ints compiles to the VM's own runtime error
 * ("'%' requires integers", or the bool messages above).
 *
 * A4: booleans follow the VM exactly.  `not` coerces int/float/bool by
 * truthiness (non-zero / true); `==`/`!=` on two bools is valid; a bool as
 * an operand of arithmetic or of an ordering comparison compiles to the same
 * runtime error the VM raises ("type mismatch in binary operation" or
 * "operator not supported on bools"), in a cold block on the node's line.
 * `and`/`or` are NOT in the native subset: their result is the deciding
 * operand (possibly an int or float), so the VM bytecode handles them.
 *
 * Type rules mirror the VM: int op int stays int (with checked overflow),
 * any float operand makes the operation a double operation, '/' on two ints
 * is integer division, '%' requires two ints.  A comparison of two numeric
 * operands yields a bool (0/1) and can only be the whole expression, not an
 * operand of arithmetic or of another comparison (those fall back).
 * Comparisons follow the VM exactly, including unordered (NaN) results and
 * the exact mixed int/float comparison (cmp_int_double): the int is never
 * blindly converted to double.
 *
 * BLOOMX_JIT_FLOAT=0 (jit_config.h) removes all float support: float
 * literals/parameters make the expression unsupported so it falls back.
 *
 * Register plan for an int value:   rax.     (scratch: rcx, rdx)
 * Register plan for a float value:  xmm0.    (scratch: xmm1, xmm2, rax)
 * Fixed registers during evaluation:
 *     rdi = pointer to the argument array (8 bytes per parameter)
 *     rsi = pointer to the result slot
 *     rbx = pointer to the error-message slot  (saved/restored by prologue)
 *     rbp = frame base (rsp right after the prologue).  Operands are saved on
 *           the stack while the other side is evaluated, so a failure raised
 *           inside a nested subexpression jumps to its cold error block with
 *           those slots still allocated; the error block resets rsp from rbp
 *           before restoring rbx/rbp and returning.
 */

#include "jit_math.h"
#include "jit_config.h"
#include "../value.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The loop codegen hard-codes the BloomValue layout: 4-byte type tag at
   offset 0 (VAL_INT / VAL_FLOAT) and an 8-byte payload at offset 8. */
typedef char jit_check_payload_off[offsetof(BloomValue, i) == 8 ? 1 : -1];
typedef char jit_check_val_int[VAL_INT == 0 ? 1 : -1];
typedef char jit_check_val_float[VAL_FLOAT == 1 ? 1 : -1];
typedef char jit_check_val_list[VAL_LIST == 5 ? 1 : -1];
typedef char jit_check_type_size[sizeof(ValueType) == 4 ? 1 : -1];
/* Item 3 (list indexing): the codegen reads obj.list.items at offset 8,
   obj.list.len at offset 16, and strides items[] by sizeof(BloomValue). */
typedef char jit_check_list_items_off[offsetof(BloomValue, list.items) == 8 ? 1 : -1];
typedef char jit_check_list_len_off[offsetof(BloomValue, list.len) == 16 ? 1 : -1];
typedef char jit_check_val_size[sizeof(BloomValue) == 72 ? 1 : -1];

#define MAX_FAIL_LABELS 256   /* per distinct (message, line, column) */

typedef struct {
    JitEmitter          e;
    const JitSite      *site;
    const uint16_t     *tags;       /* typed tag stream (per specialization) */
    const JitMathParam *params;
    int                 param_count;
    int                 err_label[MAX_FAIL_LABELS];
    const char         *err_msg[MAX_FAIL_LABELS];
    int                 err_line[MAX_FAIL_LABELS];
    int                 err_col[MAX_FAIL_LABELS];
    int                 err_count;
    int                 failed;
    int                 loop_top;   /* loop sites: condition label  (-1 = none) */
    int                 loop_done;  /* loop sites: exit label       (-1 = none) */
    int                 deopt_label;/* loop sites: deopt (return 2) (-1 = none) */
    int                 exit_label; /* loop sites: exit stub (return 3) (-1 = none) */
} MathGen;

/* Typed-tag accessors. */
static int tag_type_of(const MathGen *g, int i) {
    return jit_tag_type(g->tags[i]);
}
static uint8_t tag_variant_of(const MathGen *g, int i) {
    return jit_tag_variant(g->tags[i]);
}

/* ── Shared failure blocks ─────────────────────────────────────────────────── */

/* Label for the error block that sets err->msg = msg, err->line = line and
   returns 1.  One block per distinct (message, line, column) triple, so an
   expression spanning several lines reports the line of the failing node
   exactly like the VM does (each bytecode op carries its own node's line). */
static int fail_label(MathGen *g, const char *msg, int line, int col) {
    for (int i = 0; i < g->err_count; i++)
        if (strcmp(g->err_msg[i], msg) == 0 && g->err_line[i] == line &&
            g->err_col[i] == col)
            return g->err_label[i];
    if (g->err_count >= MAX_FAIL_LABELS) { g->failed = 1; return 0; }
    int l = jit_label_new(&g->e);
    if (l < 0) { g->failed = 1; return 0; }
    g->err_label[g->err_count] = l;
    g->err_msg[g->err_count]   = msg;
    g->err_line[g->err_count]  = line;
    g->err_col[g->err_count]   = col;
    g->err_count++;
    return l;
}

/* ── Code generation ───────────────────────────────────────────────────────── */

static void gen_expr(MathGen *g, int i, int want_float);
static void gen_int(MathGen *g, int i);
static void gen_float(MathGen *g, int i);
static void gen_bool(MathGen *g, int i);
static void gen_err(MathGen *g, int i);
static void gen_truthy(MathGen *g, int i);

/* Frame slot (also the parameter index in the generated code) of site
   variable `vi`.  Loop sites (item 3/4): the slot IS the variable index —
   the runner passes one JitMathParam per site variable, so parameters and
   loop-body locals keep their own slots even when a local shadows a
   parameter's name.  Expression sites keep the historical by-name
   parameter lookup their callers rely on. */
static int var_slot(MathGen *g, int vi) {
    if (g->site->kind == JIT_SITE_LOOP) return (vi < g->param_count) ? vi : -1;
    return jit_site_param_index(g->params, g->param_count,
                                jit_site_var_name(g->site, vi));
}

/* ── JIT loop-body batch, item 3: list element load ──────────────────────────
   Evaluate a JOP_INDEX node (`list_var[idx]`) whose typed variant says the
   element is an int (is_float = 0 → result in rax) or a float (is_float = 1
   → result in xmm0).  The list slot is read through rsi (the slot pointer
   array) every time: items at slot+8, len at slot+16.  Index handling is the
   VM's OP_GET_INDEX_VAR rule: a negative index adds len, then an unsigned
   compare against len catches both still-negative and too-large indices and
   jumps to the cold block for "list index out of range" at this node's
   [ bracket line/column.  The element type tag at items[i] is guarded; a
   mismatch jumps to the deopt label (return 2, nothing written back).
   Scratch: rax, rcx, rdx. */
static void gen_index_load(MathGen *g, int i, int is_float) {
    const JitOp *op = &g->site->ops[i];
    /* Item 4: only a real list parameter is indexable; a loop-body local
       that shadows its name is not (the type pass declines such loops). */
    int pi = op->a;
    if (g->site->kind != JIT_SITE_LOOP || pi < 0 || pi >= g->param_count ||
        jit_site_var_is_local(g->site, pi) ||
        g->params[pi].list_elem == 0 || g->deopt_label < 0) {
        g->failed = 1;
        return;
    }

    gen_int(g, op->b);                            /* rax = index */
    if (g->failed || g->e.overflow) return;

    int nonneg = jit_label_new(&g->e);
    if (nonneg < 0) { g->failed = 1; return; }
    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RSI, 8 * pi);   /* slot ptr     */
    jit_emit_load_r32_off(&g->e, JIT_RDX, JIT_RCX, 16);     /* len (u32)    */
    jit_emit_test_rr(&g->e, JIT_RAX);
    jit_emit_jcc_label(&g->e, JIT_CC_GE, nonneg);
    jit_emit_add_rr(&g->e, JIT_RAX, JIT_RDX);     /* i < 0: i += len */
    jit_label_bind(&g->e, nonneg);

    int oob = fail_label(g, "list index out of range", op->line, op->col);
    if (g->failed) return;
    jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RDX);
    jit_emit_jcc_label(&g->e, JIT_CC_AE, oob);    /* unsigned: <0 or >=len */

    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RCX, 8);        /* items ptr    */
    jit_emit_mov_imm64(&g->e, JIT_RDX, sizeof(BloomValue));
    jit_emit_imul_rr(&g->e, JIT_RAX, JIT_RDX);
    jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);     /* rax = &items[i] */

    jit_emit_load_r32_off(&g->e, JIT_RDX, JIT_RAX, 0);      /* element type */
    jit_emit_cmp_imm8(&g->e, JIT_RDX, is_float ? VAL_FLOAT : VAL_INT);
    jit_emit_jcc_label(&g->e, JIT_CC_NE, g->deopt_label);

    if (is_float)
        jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RAX, 8);
    else
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX, 8);
}

/* Evaluate an int-typed node, result in rax. */
static void gen_int(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (tag_type_of(g, i) == JIT_MATH_ERR) { gen_err(g, i); return; }

    switch (op->family) {
        case JOP_LIT:
            jit_emit_mov_imm64(&g->e, JIT_RAX, g->site->consts[op->a]);
            return;

        case JOP_VAR: {
            int pi = var_slot(g, op->a);
            if (pi < 0) { g->failed = 1; return; }
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * pi);
            return;
        }

        case JOP_CONV: {
            /* int(x).  int(int) is the identity; int(float) truncates toward
               zero exactly like the VM's (long long) cast (cvttsd2si). */
            int arg = op->a;
            if (tag_type_of(g, arg) == JIT_MATH_FLOAT) {
                gen_float(g, arg);
                jit_emit_cvttsd2si(&g->e, JIT_RAX, JIT_XMM0);
            } else {
                gen_int(g, arg);
            }
            return;
        }

        case JOP_INDEX:             /* item 3: int element in rax */
            gen_index_load(g, i, 0);
            return;

        case JOP_UNARY: {
            gen_int(g, op->a);
            jit_emit_neg_r(&g->e, JIT_RAX);
            int fail = fail_label(g, "integer overflow in unary '-'",
                                  op->line, op->col);
            jit_emit_jcc_label(&g->e, JIT_CC_O, fail);
            return;
        }

        case JOP_ARITH: {
            gen_int(g, op->a);                          /* rax = L */
            jit_emit_push_r(&g->e, JIT_RAX);
            gen_int(g, op->b);                          /* rax = R */
            jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);   /* rcx = R */
            jit_emit_pop_r(&g->e, JIT_RAX);             /* rax = L */
            uint8_t sub = op->subop;
            if (sub == JAR_ADD) {
                jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, "integer overflow in addition", op->line, op->col));
            } else if (sub == JAR_SUB) {
                jit_emit_sub_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, "integer overflow in subtraction", op->line, op->col));
            } else if (sub == JAR_MUL) {
                jit_emit_imul_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, "integer overflow in multiplication", op->line, op->col));
            } else {  /* "/" or "%" */
                int is_mod = (sub == JAR_MOD);
                int zero = fail_label(g, is_mod ? "modulo by zero" : "division by zero",
                                      op->line, op->col);
                int ovf  = fail_label(g, is_mod ? "integer overflow in modulo"
                                                : "integer overflow in division",
                                      op->line, op->col);
                int ok   = jit_label_new(&g->e);

                jit_emit_test_rr(&g->e, JIT_RCX);       /* R == 0 ? */
                jit_emit_jcc_label(&g->e, JIT_CC_E, zero);

                /* LLONG_MIN / -1 overflows (also raises #DE in hardware). */
                jit_emit_mov_imm64(&g->e, JIT_RDX, 0x8000000000000000ULL);
                jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RDX);
                jit_emit_jcc_label(&g->e, JIT_CC_NE, ok);
                jit_emit_cmp_imm8(&g->e, JIT_RCX, -1);
                jit_emit_jcc_label(&g->e, JIT_CC_E, ovf);

                jit_label_bind(&g->e, ok);
                jit_emit_cqo(&g->e);
                jit_emit_idiv_r(&g->e, JIT_RCX);
                if (is_mod)
                    jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RDX);   /* remainder */
            }
            return;
        }

        default:
            g->failed = 1;
            return;
    }
}

/* Evaluate a float-typed node, result in xmm0. */
static void gen_float(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (tag_type_of(g, i) == JIT_MATH_ERR) { gen_err(g, i); return; }

    switch (op->family) {
        case JOP_LIT: {
            uint64_t bits = g->site->consts[op->a];
            jit_emit_mov_imm64(&g->e, JIT_RAX, bits);
            jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RAX);
            return;
        }

        case JOP_VAR: {
            int pi = var_slot(g, op->a);
            if (pi < 0) { g->failed = 1; return; }
            jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RDI, 8 * pi);
            return;
        }

        case JOP_CONV: {
            /* float(x).  float(float) is the identity; float(int) converts with
               cvtsi2sd, the same instruction a C (double) cast uses. */
            int arg = op->a;
            if (tag_type_of(g, arg) == JIT_MATH_INT) {
                gen_int(g, arg);
                jit_emit_cvtsi2sd(&g->e, JIT_XMM0, JIT_RAX);
            } else {
                gen_float(g, arg);
            }
            return;
        }

        case JOP_INDEX:             /* item 3: float element in xmm0 */
            gen_index_load(g, i, 1);
            return;

        case JOP_UNARY: {
            gen_float(g, op->a);
            /* Flip the sign bit. */
            jit_emit_mov_imm64(&g->e, JIT_RAX, 0x8000000000000000ULL);
            jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RAX);
            jit_emit_xorpd(&g->e, JIT_XMM0, JIT_XMM1);
            return;
        }

        case JOP_ARITH: {
            /* Both operands are evaluated as doubles. */
            gen_expr(g, op->a, 1);                      /* xmm0 = L */
            jit_emit_sub_rsp(&g->e, 16);
            jit_emit_movsd_store_rsp(&g->e, JIT_XMM0);  /* [rsp] = L */
            gen_expr(g, op->b, 1);                      /* xmm0 = R */
            jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM1, JIT_XMM0);  /* xmm1 = R */
            jit_emit_movsd_load_rsp(&g->e, JIT_XMM0);   /* xmm0 = L */
            jit_emit_add_rsp(&g->e, 16);

            if (op->subop == JAR_ADD) {
                jit_emit_addsd(&g->e, JIT_XMM0, JIT_XMM1);
            } else if (op->subop == JAR_SUB) {
                jit_emit_subsd(&g->e, JIT_XMM0, JIT_XMM1);
            } else if (op->subop == JAR_MUL) {
                jit_emit_mulsd(&g->e, JIT_XMM0, JIT_XMM1);
            } else {  /* "/" */
                /* Compare R (xmm1) against +0.0 (xmm2): equal for 0.0 and -0.0.
                   ucomisd also sets ZF for an unordered (NaN) operand, so skip
                   the zero check when the parity flag is set: the VM only
                   rejects a divisor that compares equal to 0.0, and NaN / NaN
                   is not that (VM: NaN / x = NaN, x / NaN = NaN). */
                int do_div = jit_label_new(&g->e);
                if (do_div < 0) { g->failed = 1; return; }
                jit_emit_xorpd(&g->e, JIT_XMM2, JIT_XMM2);
                jit_emit_ucomisd(&g->e, JIT_XMM1, JIT_XMM2);
                jit_emit_jcc_label(&g->e, JIT_CC_P, do_div);
                jit_emit_jcc_label(&g->e, JIT_CC_E,
                    fail_label(g, "division by zero", op->line, op->col));
                jit_label_bind(&g->e, do_div);
                jit_emit_divsd(&g->e, JIT_XMM0, JIT_XMM1);
            }
            return;
        }

        default:
            g->failed = 1;
            return;
    }
}

/* ── Comparisons ───────────────────────────────────────────────────────────── */

/* al = al & cl (or | cl), then rax = movzx al (0 or 1).  setcc never touches
   the flags, so several setcc can read the same cmp / ucomisd result. */
static void emit_bool_and(MathGen *g) {
    jit_emit_and8_rr(&g->e, JIT_RAX, JIT_RCX);
    jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
}
static void emit_bool_or(MathGen *g) {
    jit_emit_or8_rr(&g->e, JIT_RAX, JIT_RCX);
    jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
}

static int int_cmp_cond(uint8_t cmp) {
    switch (cmp) {
        case JCM_EQ: return JIT_CC_E;
        case JCM_NE: return JIT_CC_NE;
        case JCM_LT: return JIT_CC_L;
        case JCM_GT: return JIT_CC_G;
        case JCM_LE: return JIT_CC_LE;
        default:     return JIT_CC_GE;
    }
}

/* Compare int in rax with double in xmm0 the way the VM's cmp_int_double()
   does, leaving the category in edx:
   -1 = i < d, 0 = i == d, 1 = i > d, 2 = unordered (d is NaN).
   The int is never converted to double for the ordering decision: doubles
   outside [-2^63, 2^63) are handled by comparison, the rest is compared by
   integer part first and fractional part second.  Scratch: rcx, xmm1. */
static void gen_cmp_int_double(MathGen *g) {
    const int l_unord = jit_label_new(&g->e);
    const int l_max   = jit_label_new(&g->e);
    const int l_min   = jit_label_new(&g->e);
    const int l_lt    = jit_label_new(&g->e);
    const int l_gt    = jit_label_new(&g->e);
    const int l_gtf   = jit_label_new(&g->e);
    const int l_ltf   = jit_label_new(&g->e);
    const int l_done  = jit_label_new(&g->e);
    if (l_unord < 0 || l_max < 0 || l_min < 0 || l_lt < 0 || l_gt < 0 ||
        l_gtf < 0 || l_ltf < 0 || l_done < 0) { g->failed = 1; return; }

    double two63_d = 9223372036854775808.0;      /* 2^63, exactly representable */
    uint64_t two63;
    memcpy(&two63, &two63_d, 8);

    /* NaN operand → unordered (category 2). */
    jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM0);
    jit_emit_jcc_label(&g->e, JIT_CC_P, l_unord);

    /* d >= 2^63 → d is larger than every int64 (category -1). */
    jit_emit_mov_imm64(&g->e, JIT_RCX, two63);
    jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RCX);
    jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
    jit_emit_jcc_label(&g->e, JIT_CC_AE, l_max);

    /* d < -2^63 → d is smaller than every int64 (category 1). */
    jit_emit_mov_imm64(&g->e, JIT_RCX, two63 | 0x8000000000000000ULL);
    jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RCX);
    jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
    jit_emit_jcc_label(&g->e, JIT_CC_B, l_min);

    /* ti = (long long)d  (truncates toward zero; d is in range here). */
    jit_emit_cvttsd2si(&g->e, JIT_RCX, JIT_XMM0);
    jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
    jit_emit_jcc_label(&g->e, JIT_CC_L, l_lt);
    jit_emit_jcc_label(&g->e, JIT_CC_G, l_gt);

    /* Same integer part: compare d against t = (double)ti. */
    jit_emit_cvtsi2sd(&g->e, JIT_XMM1, JIT_RCX);
    jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
    jit_emit_jcc_label(&g->e, JIT_CC_A, l_gtf);   /* d > t → i < d → -1 */
    jit_emit_jcc_label(&g->e, JIT_CC_B, l_ltf);   /* d < t → i > d → +1 */
    jit_emit_xor_rr(&g->e, JIT_RDX, JIT_RDX);     /* equal → 0 */
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_unord);
    jit_emit_mov_imm64(&g->e, JIT_RDX, 2);
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_max);
    jit_emit_mov_imm64(&g->e, JIT_RDX, (uint64_t)(long long)-1);
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_min);
    jit_emit_mov_imm64(&g->e, JIT_RDX, 1);
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_lt);
    jit_emit_mov_imm64(&g->e, JIT_RDX, (uint64_t)(long long)-1);
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_gt);
    jit_emit_mov_imm64(&g->e, JIT_RDX, 1);
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_gtf);
    jit_emit_mov_imm64(&g->e, JIT_RDX, (uint64_t)(long long)-1);
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_ltf);
    jit_emit_mov_imm64(&g->e, JIT_RDX, 1);

    jit_label_bind(&g->e, l_done);
}

/* Turn the category in edx into a 0/1 bool in rax for comparison `cmp`.
   swapped = 0: category compares the left operand (int) with the right
   (float).  swapped = 1: the operands were fed to cmp_int_double in reverse
   (right int vs left float), so the ordering flips while unordered (2) does
   not — and must stay false for the ordered operators. */
static void emit_cat_bool(MathGen *g, uint8_t cmp, int swapped) {
    if (cmp == JCM_EQ || cmp == JCM_NE) {
        jit_emit_cmp_imm8(&g->e, JIT_RDX, 0);
        jit_emit_setcc(&g->e, cmp == JCM_EQ ? JIT_CC_E : JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
    if (!swapped) {
        if (cmp == JCM_LT) {                   /* category == -1 */
            jit_emit_cmp_imm8(&g->e, JIT_RDX, -1);
            jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
            jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        } else if (cmp == JCM_GT) {            /* category == 1 */
            jit_emit_cmp_imm8(&g->e, JIT_RDX, 1);
            jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
            jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        } else if (cmp == JCM_LE) {            /* category <= 0 (-1 or 0) */
            jit_emit_cmp_imm8(&g->e, JIT_RDX, 0);
            jit_emit_setcc(&g->e, JIT_CC_LE, JIT_RAX);
            jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        } else {                               /* >= : category is 0 or 1 (not -1, not 2) */
            jit_emit_cmp_imm8(&g->e, JIT_RDX, 0);
            jit_emit_setcc(&g->e, JIT_CC_GE, JIT_RAX);
            jit_emit_cmp_imm8(&g->e, JIT_RDX, 2);
            jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RCX);
            emit_bool_and(g);
        }
        return;
    }
    /* swapped: category == cmp(right_int, left_float) */
    if (cmp == JCM_LT) {                       /* left < right ⇔ category == 1 */
        jit_emit_cmp_imm8(&g->e, JIT_RDX, 1);
        jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
    } else if (cmp == JCM_GT) {                /* left > right ⇔ category == -1 */
        jit_emit_cmp_imm8(&g->e, JIT_RDX, -1);
        jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
    } else if (cmp == JCM_LE) {                /* category == 0 or 1 */
        jit_emit_cmp_imm8(&g->e, JIT_RDX, 0);
        jit_emit_setcc(&g->e, JIT_CC_GE, JIT_RAX);
        jit_emit_cmp_imm8(&g->e, JIT_RDX, 1);
        jit_emit_setcc(&g->e, JIT_CC_LE, JIT_RCX);
        emit_bool_and(g);
    } else {                                   /* >= : category <= 0 (-1 or 0) */
        jit_emit_cmp_imm8(&g->e, JIT_RDX, 0);
        jit_emit_setcc(&g->e, JIT_CC_LE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
    }
}

/* Evaluate a comparison node; result 0 or 1 in rax.  The operand types come
   straight from the typed tag variant (no re-derivation). */
static void gen_cmp(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    uint8_t cmp = op->subop;
    uint8_t variant = tag_variant_of(g, i);
    int L = op->a;
    int R = op->b;

    if (variant == JTV_CMP_II) {
        gen_int(g, L);
        jit_emit_push_r(&g->e, JIT_RAX);
        gen_int(g, R);
        jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
        jit_emit_pop_r(&g->e, JIT_RAX);
        jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
        jit_emit_setcc(&g->e, (JitCond)int_cmp_cond(cmp), JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }

    if (variant == JTV_CMP_FF) {
        gen_float(g, L);                          /* xmm0 = L */
        jit_emit_sub_rsp(&g->e, 16);
        jit_emit_movsd_store_rsp(&g->e, JIT_XMM0);
        gen_float(g, R);                          /* xmm0 = R */
        jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM1, JIT_XMM0);
        jit_emit_movsd_load_rsp(&g->e, JIT_XMM0);
        jit_emit_add_rsp(&g->e, 16);
        jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
        /* ucomisd sets PF for unordered (NaN): == must be false, != true,
           and every ordering comparison false.  Unsigned conditions B / A /
           BE / AE already exclude unordered (CF=1 there); AND with NP keeps
           the rule explicit and uniform. */
        if (cmp == JCM_EQ) {
            jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
            jit_emit_setcc(&g->e, JIT_CC_NP, JIT_RCX);
            emit_bool_and(g);
        } else if (cmp == JCM_NE) {
            jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
            jit_emit_setcc(&g->e, JIT_CC_P, JIT_RCX);
            emit_bool_or(g);
        } else {
            int cc = cmp == JCM_LT ? JIT_CC_B
                   : cmp == JCM_GT ? JIT_CC_A
                   : cmp == JCM_LE ? JIT_CC_BE : JIT_CC_AE;
            jit_emit_setcc(&g->e, (JitCond)cc, JIT_RAX);
            jit_emit_setcc(&g->e, JIT_CC_NP, JIT_RCX);
            emit_bool_and(g);
        }
        return;
    }

    if (variant == JTV_CMP_IF) {                  /* int vs float: rax, xmm0 */
        gen_int(g, L);
        jit_emit_push_r(&g->e, JIT_RAX);
        gen_float(g, R);
        jit_emit_pop_r(&g->e, JIT_RAX);
        gen_cmp_int_double(g);
        emit_cat_bool(g, cmp, 0);
        return;
    }

    /* float vs int: evaluate the float, stash it, evaluate the int into rax
       and reload the float into xmm0. */
    gen_float(g, L);
    jit_emit_sub_rsp(&g->e, 16);
    jit_emit_movsd_store_rsp(&g->e, JIT_XMM0);
    gen_int(g, R);
    jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
    jit_emit_movsd_load_rsp(&g->e, JIT_XMM0);
    jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RCX);
    jit_emit_add_rsp(&g->e, 16);
    gen_cmp_int_double(g);
    emit_cat_bool(g, cmp, 1);
}

/* JIT_MATH_ERR node: evaluate the children in VM order (a child that fails
   at runtime raises its own error first), then jump to the cold block for
   this node's own error — the same text and line the VM raises there. */
static void gen_err(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    const char *msg;
    if (op->family == JOP_INDEX) {
        /* Item 3: the index is not an int (float or bool).  Evaluate it
           first (an error inside it fires first), then raise the VM's
           message at the `[` position. */
        gen_expr(g, op->b, 0);
        msg = "list index must be an integer";
    } else if (op->family == JOP_UNARY) {
        gen_expr(g, op->a, 0);
        msg = "unary '-' requires a number";
    } else if (op->family == JOP_ARITH || op->family == JOP_CMP) {
        gen_expr(g, op->a, 0);
        gen_expr(g, op->b, 0);
        int lt = tag_type_of(g, op->a);
        int rt = tag_type_of(g, op->b);
        if (lt == JIT_MATH_BOOL && rt == JIT_MATH_BOOL)
            msg = "operator not supported on bools";
        else if (lt == JIT_MATH_BOOL || rt == JIT_MATH_BOOL)
            msg = "type mismatch in binary operation";
        else if (op->family == JOP_ARITH && op->subop == JAR_MOD)
            msg = "'%' requires integers";
        else
            msg = "type mismatch in binary operation";
    } else if (op->family == JOP_CONV) {
        gen_expr(g, op->a, 0);
        msg = "type mismatch in binary operation";
    } else {
        msg = "type mismatch in binary operation";
    }
    jit_emit_jmp_label(&g->e, fail_label(g, msg, op->line, op->col));
}

/* Leave 0 or 1 in rax: truthiness of `n` (int/float/bool), like value_truthy. */
static void gen_truthy(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    int nt = tag_type_of(g, i);
    if (nt == JIT_MATH_STR) { g->failed = 1; return; }
    if (nt == JIT_MATH_BOOL) { gen_bool(g, i); return; }
    if (nt == JIT_MATH_INT) {
        gen_int(g, i);
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
    /* float: truthy unless it is +0.0 or -0.0.  NaN is truthy in the VM
       (NaN != 0.0); ucomisd reports unordered with ZF=1 and PF=1, so the
       result is (not equal) OR (unordered).  An ERR-typed node is handled by
       gen_float → gen_err. */
    gen_float(g, i);
    jit_emit_xorpd(&g->e, JIT_XMM1, JIT_XMM1);
    jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
    jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
    jit_emit_setcc(&g->e, JIT_CC_P, JIT_RCX);
    emit_bool_or(g);
}

/* Evaluate a bool-typed node; result 0 or 1 in rax. */
static void gen_bool(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    if (tag_type_of(g, i) == JIT_MATH_ERR) { gen_err(g, i); return; }
    const JitOp *op = &g->site->ops[i];

    if (op->family == JOP_LIT) {             /* true / false */
        jit_emit_mov_imm64(&g->e, JIT_RAX, op->a ? 1 : 0);
        return;
    }
    /* Item 4: a bool loop-body local (`letx flag: i <| 5`); loop sites only
       ever have bool-typed variables this way. */
    if (op->family == JOP_VAR) {
        int pi = var_slot(g, op->a);
        if (pi < 0) { g->failed = 1; return; }
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * pi);
        return;
    }
    if (op->family == JOP_UNARY) {           /* not */
        gen_truthy(g, op->a);
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
    if (op->family == JOP_CMP && tag_variant_of(g, i) == JTV_CMP_BB) {
        /* bool == bool / bool != bool */
        gen_bool(g, op->a);
        jit_emit_push_r(&g->e, JIT_RAX);
        gen_bool(g, op->b);
        jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
        jit_emit_pop_r(&g->e, JIT_RAX);
        jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
        jit_emit_setcc(&g->e, op->subop == JCM_EQ ? JIT_CC_E : JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
    if (op->family == JOP_CMP) { gen_cmp(g, i); return; }
    g->failed = 1;
}

/* str(x) of a number: formats with value_to_str(), the exact function the
   VM's OP_STR_CONV uses, and returns a malloc'd C string (freed by the
   caller after val_str() copies it). */
char *bx_jit_num_to_str(long long bits, long long is_float) {
    if (is_float) {
        double d;
        memcpy(&d, &bits, sizeof(d));
        return value_to_str(val_float(d));
    }
    return value_to_str(val_int(bits));
}

/* Evaluate a str-typed node; result is the string pointer in rax. */
static void gen_str(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    int arg = op->a;
    if (tag_type_of(g, arg) == JIT_MATH_FLOAT) {
        gen_float(g, arg);
        jit_emit_movq_gpr_xmm(&g->e, JIT_RDI, JIT_XMM0);
        jit_emit_mov_imm64(&g->e, JIT_RSI, 1);
    } else {
        gen_int(g, arg);
        jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
        jit_emit_mov_imm64(&g->e, JIT_RSI, 0);
    }
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_num_to_str);
}

/* Evaluate node `i`: int → rax, float → xmm0, bool → rax (0/1).  When
   want_float is set an int value is converted to xmm0. */
static void gen_expr(MathGen *g, int i, int want_float) {
    int nt = tag_type_of(g, i);
    if (nt == JIT_MATH_ERR) { gen_err(g, i); return; }
    if (nt == JIT_MATH_INT) {
        gen_int(g, i);
        if (want_float) jit_emit_cvtsi2sd(&g->e, JIT_XMM0, JIT_RAX);
    } else if (nt == JIT_MATH_FLOAT) {
        gen_float(g, i);
    } else if (nt == JIT_MATH_BOOL) {
        gen_bool(g, i);
    } else if (nt == JIT_MATH_STR) {
        gen_str(g, i);
    } else {
        g->failed = 1;                         /* unsupported: should not happen */
    }
}

/* ── Public API ────────────────────────────────────────────────────────────── */

JitMath *jit_math_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count) {
    if (!site || site->kind != JIT_SITE_EXPR) return NULL;
    if (param_count < 0 || param_count > JIT_MAX_PARAMS) return NULL;
    if (site->root >= site->op_count) return NULL;

    uint16_t *tags = (uint16_t *)malloc((size_t)site->op_count * sizeof(uint16_t));
    if (!tags) return NULL;
    if (!jit_site_typecheck(site, params, param_count, tags)) {
        free(tags);
        return NULL;
    }
    int rt = jit_tag_type(tags[site->root]);

    JitBuf *buf = jitbuf_new(4096);
    if (!buf) { free(tags); return NULL; }

    MathGen g;
    memset(&g, 0, sizeof(g));
    g.site = site;
    g.tags = tags;
    g.params = params;
    g.param_count = param_count;
    g.loop_top = -1;
    g.loop_done = -1;
    g.deopt_label = -1;
    jit_emit_init(&g.e, buf);

    /* Prologue: save rbx/rbp (callee-saved); rbx keeps the error slot, rbp the
       frame base for the error blocks. */
    jit_emit_push_r(&g.e, JIT_RBX);
    jit_emit_push_r(&g.e, JIT_RBP);
    jit_emit_mov_rr(&g.e, JIT_RBX, JIT_RDX);
    jit_emit_mov_rr(&g.e, JIT_RBP, JIT_RSP);
    /* Save the out pointer: a str() conversion calls a C helper, which
       clobbers rsi (as well as rdi/rdx/rax and the flag registers).  The
       pushed slot also keeps rsp 16-byte aligned for that call. */
    jit_emit_push_r(&g.e, JIT_RSI);

    gen_expr(&g, site->root, rt == JIT_MATH_FLOAT);

    if (!g.failed && !g.e.overflow) {
        /* Success path: *out = result, return 0. */
        if (rt == JIT_MATH_FLOAT) {
            jit_emit_movq_gpr_xmm(&g.e, JIT_RAX, JIT_XMM0);
        }
        jit_emit_pop_r(&g.e, JIT_RCX);          /* saved out pointer */
        jit_emit_store_r(&g.e, JIT_RCX, JIT_RAX);
        jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);
        jit_emit_pop_r(&g.e, JIT_RBP);
        jit_emit_pop_r(&g.e, JIT_RBX);
        jit_emit_ret(&g.e);

        /* Failure blocks: *err = message; return 1.  rsp is reset from rbp
           because operands of enclosing subexpressions may still be on the
           stack when the failure jumps here. */
        for (int i = 0; i < g.err_count; i++) {
            jit_label_bind(&g.e, g.err_label[i]);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(uintptr_t)g.err_msg[i]);
            jit_emit_store_r(&g.e, JIT_RBX, JIT_RAX);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.err_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 8);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.err_col[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 16);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);
            jit_emit_mov_rr(&g.e, JIT_RSP, JIT_RBP);
            jit_emit_pop_r(&g.e, JIT_RBP);
            jit_emit_pop_r(&g.e, JIT_RBX);
            jit_emit_ret(&g.e);
        }
    }

    void *code = NULL;
    if (!g.failed && !g.e.overflow) code = jitbuf_finalize(buf);

    jit_emit_free(&g.e);
    if (!code) {
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }

    JitMath *m = (JitMath *)calloc(1, sizeof(JitMath));
    if (!m) {
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }
    m->buf = buf;
    m->result_kind = rt;
    m->param_count = param_count;
    m->fn = (int (*)(const long long *, long long *, JitMathErr *))code;
    m->tags = tags;
    m->tag_count = site->op_count;
    return m;
}

JitMath *jit_math_compile_params(const ASTNode *expr,
                                 const JitMathParam *params, int param_count) {
    if (param_count < 0 || param_count > JIT_MAX_PARAMS) return NULL;
    JitSite *site = jit_site_build(expr, JIT_SITE_EXPR, NULL, NULL);
    if (!site) return NULL;
    JitMath *m = jit_math_compile_site(site, params, param_count);
    jit_site_free(site);
    return m;
}

JitMath *jit_math_compile(const ASTNode *expr) {
    return jit_math_compile_params(expr, NULL, 0);
}

int jit_math_is_float(const JitMath *m) {
    return m ? m->result_kind == JIT_MATH_FLOAT : 0;
}

int jit_math_is_bool(const JitMath *m) {
    return m ? m->result_kind == JIT_MATH_BOOL : 0;
}

int jit_math_is_str(const JitMath *m) {
    return m ? m->result_kind == JIT_MATH_STR : 0;
}

int jit_math_result_kind(const JitMath *m) {
    return m ? m->result_kind : -1;
}

int jit_math_run_args_line_col(JitMath *m, const long long *argbits,
                               long long *outbits, const char **err,
                               int *line, int *col) {
    if (!m || !m->fn) return 1;
    long long bits = 0;
    JitMathErr e = { NULL, 0, 0 };
    int rc = m->fn(argbits, &bits, &e);
    if (rc == 0) {
        if (outbits) *outbits = bits;
        return 0;
    }
    if (err) *err = e.msg;
    if (line) *line = (int)e.line;
    if (col) *col = (int)e.col;
    return 1;
}

int jit_math_run_args_line(JitMath *m, const long long *argbits,
                           long long *outbits, const char **err, int *line) {
    return jit_math_run_args_line_col(m, argbits, outbits, err, line, NULL);
}

int jit_math_run_args(JitMath *m, const long long *argbits,
                      long long *outbits, const char **err) {
    return jit_math_run_args_line(m, argbits, outbits, err, NULL);
}

int jit_math_run_i(JitMath *m, long long *iout, const char **err) {
    if (!m || m->result_kind != JIT_MATH_INT) return 1;
    return jit_math_run_args(m, NULL, iout, err);
}

int jit_math_run_f(JitMath *m, double *fout, const char **err) {
    if (!m || m->result_kind != JIT_MATH_FLOAT) return 1;
    long long bits = 0;
    int rc = jit_math_run_args(m, NULL, &bits, err);
    if (rc == 0 && fout) memcpy(fout, &bits, sizeof(bits));
    return rc;
}

void jit_math_free(JitMath *m) {
    if (!m) return;
    jitbuf_free(m->buf);
    free(m->tags);
    free(m);
}

/* ── B2: whole-loop native functions ───────────────────────────────────────── */

/* Emit a statement of a JIT-able loop body.  Anything outside the subset
   sets g->failed so the whole loop specialization is rejected. */
static void loop_gen_stmt(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    if (i < 0 || i >= g->site->op_count) { g->failed = 1; return; }
    const JitOp *op = &g->site->ops[i];

    if (op->family == JOP_BLOCK) {
        for (int k = 0; k < op->b && !g->failed && !g->e.overflow; k++)
            loop_gen_stmt(g, g->site->kids[op->a + k]);
        return;
    }

    if (op->family == JOP_ASSIGN) {
        /* x = expr, where x is a loop parameter or a loop-body local (item
           4) and the expression has exactly that variable's type (a
           type-changing assignment is not compiled: the VM runs the loop
           instead).  The op's own typed variant is the variable's type. */
        int pi = op->a;
        int vt = tag_type_of(g, i);
        if (pi < 0 || pi >= g->param_count ||
            (vt != JIT_MATH_INT && vt != JIT_MATH_FLOAT && vt != JIT_MATH_BOOL)) {
            g->failed = 1;
            return;
        }
        int rhs = op->b;
        if (tag_type_of(g, rhs) != vt) { g->failed = 1; return; }
        gen_expr(g, rhs, 0);
        if (g->failed || g->e.overflow) return;
        if (vt == JIT_MATH_FLOAT)
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * pi);
        return;
    }

    /* ── JIT loop-body batch, item 4: loop-body `letx` ──
       `letx x: expr` in the native loop: evaluate the initializer and store
       it into the local's frame slot.  x is a native-only local (no env
       slot), so this is exactly an assignment to a fresh slot; each
       iteration simply overwrites it, and leaving the loop discards it.
       The initializer runs before the store, so a failing/erroring
       initializer raises before anything is written.  The op's variant is
       the local's type (int / float / bool), constant for the whole
       specialization (type-changing use declines in the type pass). */
    if (op->family == JOP_LETX) {
        int vi = op->a, rhs = op->b;
        int vt = tag_type_of(g, i);
        if (vi < 0 || vi >= g->param_count || !jit_site_var_is_local(g->site, vi) ||
            (vt != JIT_MATH_INT && vt != JIT_MATH_FLOAT && vt != JIT_MATH_BOOL)) {
            g->failed = 1;
            return;
        }
        if (tag_type_of(g, rhs) != vt) { g->failed = 1; return; }
        gen_expr(g, rhs, 0);
        if (g->failed || g->e.overflow) return;
        if (vt == JIT_MATH_FLOAT)
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * vi);
        return;
    }

    if (op->family == JOP_IF) {
        int koff = op->a, count = op->b;
        if (count < 2) { g->failed = 1; return; }
        int end_lbl = jit_label_new(&g->e);
        if (end_lbl < 0) { g->failed = 1; return; }
        int k = 0, open_next = -1;
        for (; k + 1 < count; k += 2) {
            if (open_next >= 0) { jit_label_bind(&g->e, open_next); open_next = -1; }
            gen_truthy(g, g->site->kids[koff + k]);
            if (g->failed || g->e.overflow) return;
            int next = jit_label_new(&g->e);
            if (next < 0) { g->failed = 1; return; }
            jit_emit_test_rr(&g->e, JIT_RAX);
            jit_emit_jcc_label(&g->e, JIT_CC_E, next);
            loop_gen_stmt(g, g->site->kids[koff + k + 1]);
            if (g->failed || g->e.overflow) return;
            jit_emit_jmp_label(&g->e, end_lbl);
            open_next = next;
        }
        if (open_next >= 0) jit_label_bind(&g->e, open_next);
        if (k < count) loop_gen_stmt(g, g->site->kids[koff + k]);   /* else block */
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, end_lbl);
        return;
    }

    if (op->family == JOP_EXPR) {
        /* Expression statement: evaluated (so its errors still fire), result
           discarded, exactly like the VM's POP after each statement.  A
           string result would need an owned heap value in a numeric-only
           frame, so str() is not accepted in a loop body. */
        int expr = op->a;
        int et = tag_type_of(g, expr);
        if (et < 0 || et == JIT_MATH_STR) { g->failed = 1; return; }
        gen_expr(g, expr, 0);
        return;
    }

    /* ── JIT loop-body batch, item 2: break / continue ──
       The loop frame keeps all values in registers/locals, so leaving the
       loop is just a jump: `break` jumps to the done label (writeback +
       return 0, exactly where the VM's OP_BREAK lands after the loop) and
       `continue` jumps to the top label (the condition is tested again,
       like the VM's OP_CONTINUE).  No scope cleanup is needed because the
       native loop owns no Env (its variables are the entry slots). */
    if (op->family == JOP_BREAK) {
        if (g->loop_done < 0) { g->failed = 1; return; }
        jit_emit_jmp_label(&g->e, g->loop_done);
        return;
    }

    if (op->family == JOP_CONTINUE) {
        if (g->loop_top < 0) { g->failed = 1; return; }
        jit_emit_jmp_label(&g->e, g->loop_top);
        return;
    }

    /* ── JIT loop-body batch, item 5: exit in the native loop ──
       Evaluate the (int) code expression; the value lands in rax.  Then
       jump to the cold exit stub, which stores it through the status
       out-parameter and returns 3 to the runner (the runner calls
       exit(status), matching the VM's OP_EXIT — no writeback, no env
       touching, not catchable by try/catch).  A code expression that
       raises its own runtime error (e.g. `10 / z`) takes its normal cold
       error path first, exactly like the VM. */
    if (op->family == JOP_EXIT) {
        int code = op->b;
        if (tag_type_of(g, i) != JIT_MATH_INT ||
            tag_type_of(g, code) != JIT_MATH_INT) {
            g->failed = 1;
            return;
        }
        gen_expr(g, code, 0);
        if (g->failed || g->e.overflow) return;
        if (g->exit_label < 0) {
            g->exit_label = jit_label_new(&g->e);
            if (g->exit_label < 0) { g->failed = 1; return; }
        }
        jit_emit_jmp_label(&g->e, g->exit_label);
        return;
    }

    g->failed = 1;
}

/* Copy the frame-local value array back to the env slots.  Scratch: rax, rcx.
   Item 3: list parameters are read-only in the native loop (there is no
   assignment to a list variable in the subset) and their env slot holds the
   BloomValue with the items pointer and length — writing the frame's 8-byte
   payload over it would corrupt the list, so list slots are skipped. */
static void loop_emit_writeback(MathGen *g, int nvars) {
    for (int i = 0; i < nvars; i++) {
        /* Item 4: loop-body locals have no env slot (nothing to write back). */
        if (jit_site_var_is_local(g->site, i)) continue;
        if (g->params && i < g->param_count && g->params[i].list_elem) continue;
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RSI, 8 * i);   /* slot ptr */
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * i);   /* value    */
        jit_emit_store_r_off(&g->e, JIT_RAX, JIT_RCX, 8);      /* payload  */
    }
}

static void loop_emit_epilogue(MathGen *g) {
    jit_emit_mov_rr(&g->e, JIT_RSP, JIT_RBP);
    jit_emit_pop_r(&g->e, JIT_RBP);
    jit_emit_pop_r(&g->e, JIT_RBX);
    jit_emit_ret(&g->e);
}

JitLoop *jit_loop_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count) {
    if (!site || site->kind != JIT_SITE_LOOP) return NULL;
    if (param_count < 0 || param_count > JIT_MAX_PARAMS) return NULL;
    if (site->op_count == 0 || site->root >= site->op_count) return NULL;
    const JitOp *root = &site->ops[site->root];
    if (root->family != JOP_WHILE) return NULL;

    uint16_t *tags = (uint16_t *)malloc((size_t)site->op_count * sizeof(uint16_t));
    if (!tags) return NULL;
    if (!jit_site_typecheck(site, params, param_count, tags)) {
        free(tags);
        return NULL;
    }
    int cond = root->a;
    int body = root->b;

    JitBuf *buf = jitbuf_new(8192);
    if (!buf) { free(tags); return NULL; }
    MathGen g;
    memset(&g, 0, sizeof(g));
    g.site = site;
    g.tags = tags;
    g.params = params;
    g.param_count = param_count;
    g.loop_top = -1;
    g.loop_done = -1;
    g.deopt_label = -1;
    g.exit_label = -1;
    jit_emit_init(&g.e, buf);

    int fb   = jit_label_new(&g.e);
    int top  = jit_label_new(&g.e);
    int done = jit_label_new(&g.e);
    if (fb < 0 || top < 0 || done < 0) {
        jit_emit_free(&g.e);
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }
    g.loop_top = top;
    g.loop_done = done;
    /* Item 3: a list element type guard can deopt to this label (return 2). */
    g.deopt_label = fb;

    /* rbx = err slot, rsi = env slot pointers, rdi = local value array.
       Item 5: the third argument (rdx) is the status out-parameter for
       `exit`; it is kept in the frame slot right after the value array. */
    jit_emit_push_r(&g.e, JIT_RBX);
    jit_emit_push_r(&g.e, JIT_RBP);
    jit_emit_mov_rr(&g.e, JIT_RBP, JIT_RSP);
    int frame = 8 * param_count + 8;
    if (frame > 0) {
        if (frame <= 127) jit_emit_sub_rsp(&g.e, frame);
        else              jit_emit_sub_rsp32(&g.e, frame);
    }
    jit_emit_mov_rr(&g.e, JIT_RBX, JIT_RSI);
    jit_emit_mov_rr(&g.e, JIT_RSI, JIT_RDI);
    jit_emit_mov_rr(&g.e, JIT_RDI, JIT_RSP);
    jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RDX, 8 * param_count);

    /* Entry guards (before any mutation): slot type must equal the
       specialized type, then copy the payload into the local array.  An
       item-3 list parameter is guarded as VAL_LIST and its frame slot holds
       the items pointer (gen_index_load re-reads items/len from the slot). */
    for (int i = 0; i < param_count; i++) {
        /* Item 4: loop-body locals have no env slot and no entry value. */
        if (jit_site_var_is_local(site, i)) continue;
        int want = params[i].list_elem ? VAL_LIST
                 : (params[i].is_float ? VAL_FLOAT : VAL_INT);
        jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RSI, 8 * i);
        jit_emit_load_r32_off(&g.e, JIT_RCX, JIT_RAX, 0);
        jit_emit_cmp_imm8(&g.e, JIT_RCX, want);
        jit_emit_jcc_label(&g.e, JIT_CC_NE, fb);
        jit_emit_load_r_off(&g.e, JIT_RDX, JIT_RAX, 8);
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RDX, 8 * i);
    }

    jit_label_bind(&g.e, top);
    gen_truthy(&g, cond);
    if (!g.failed && !g.e.overflow) {
        jit_emit_test_rr(&g.e, JIT_RAX);
        jit_emit_jcc_label(&g.e, JIT_CC_E, done);
        loop_gen_stmt(&g, body);
    }
    if (!g.failed && !g.e.overflow) {
        jit_emit_jmp_label(&g.e, top);
        jit_label_bind(&g.e, done);
        loop_emit_writeback(&g, param_count);
        jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);       /* return 0: done */
        loop_emit_epilogue(&g);
        jit_label_bind(&g.e, fb);
        jit_emit_mov_imm64(&g.e, JIT_RAX, 2);          /* return 2: deopt */
        loop_emit_epilogue(&g);
        for (int i = 0; i < g.err_count; i++) {
            jit_label_bind(&g.e, g.err_label[i]);
            loop_emit_writeback(&g, param_count);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(uintptr_t)g.err_msg[i]);
            jit_emit_store_r(&g.e, JIT_RBX, JIT_RAX);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.err_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 8);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.err_col[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 16);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);      /* return 1: error */
            loop_emit_epilogue(&g);
        }
        /* Item 5: cold exit stub.  rax holds the exit code; the status
           out-parameter lives at [rdi + 8*param_count].  No writeback:
           the runner calls exit(status) immediately, like the VM's
           OP_EXIT, so nothing can observe the loop variables again. */
        if (g.exit_label >= 0) {
            jit_label_bind(&g.e, g.exit_label);
            jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RDI, 8 * param_count);
            jit_emit_store_r_off(&g.e, JIT_RCX, JIT_RAX, 0);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 3);      /* return 3: exit */
            loop_emit_epilogue(&g);
        }
    }

    void *code = NULL;
    if (!g.failed && !g.e.overflow) code = jitbuf_finalize(buf);
    jit_emit_free(&g.e);
    if (!code) {
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }
    JitLoop *l = (JitLoop *)calloc(1, sizeof(JitLoop));
    if (!l) { jitbuf_free(buf); free(tags); return NULL; }
    l->buf = buf;
    l->fn  = (int (*)(void **, JitMathErr *, long long *))code;
    l->tags = tags;
    l->tag_count = site->op_count;
    return l;
}

JitLoop *jit_loop_compile(const ASTNode *loop, const JitMathParam *params,
                          int param_count) {
    if (param_count < 0 || param_count > JIT_MAX_PARAMS) return NULL;
    JitSite *site = jit_site_build(loop, JIT_SITE_LOOP, NULL, NULL);
    if (!site) return NULL;
    JitLoop *l = jit_loop_compile_site(site, params, param_count);
    jit_site_free(site);
    return l;
}

void jit_loop_free(JitLoop *l) {
    if (!l) return;
    jitbuf_free(l->buf);
    free(l->tags);
    free(l);
}
